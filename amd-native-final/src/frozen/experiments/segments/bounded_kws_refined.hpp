#pragma once

#include "bounded_kws.hpp"

namespace tele::kws {

inline constexpr std::size_t refine_bins = 32;
inline constexpr std::size_t refine_band = 6;
inline constexpr std::size_t positive_shortlist = 48;
inline constexpr std::size_t negative_shortlist = 16;
using RefinedShape = std::array<Feature, refine_bins>;

struct RefinedTemplate {
    Template coarse;
    RefinedShape fine{};
};

namespace refinement {

inline RefinedShape resample(const Feature* frames, std::size_t n) noexcept {
    RefinedShape result;
    Feature mean{};
    for (std::size_t j = 0; j < n; ++j) {
        for (std::size_t k = 0; k < dims; ++k) {
            mean[k] += frames[j][k];
        }
    }
    for (float& value : mean) {
        value *= detail::centering / n;
    }
    // Integrate each temporal bin with fractional endpoints. This avoids
    // repeated empty bins for short expressions and aliasing for long ones.
    for (std::size_t j = 0; j < refine_bins; ++j) {
        const auto start = n * j;
        const auto end = n * (j + 1);
        result[j].fill(0);
        for (auto frame = start / refine_bins; frame * refine_bins < end; ++frame) {
            const auto overlap = std::min(end, (frame + 1) * refine_bins) -
                                 std::max(start, frame * refine_bins);
            const float weight = float(overlap) / n;
            for (std::size_t k = 0; k < dims; ++k) {
                result[j][k] += weight * (frames[frame][k] - mean[k]);
            }
        }
    }
    return result;
}

inline float frame_distance(const Feature& a, const Feature& b) noexcept {
    std::array<float, 4> lane{};
    for (std::size_t k = 0; k < dims; k += lane.size()) {
        // The last four features are deltas. Averaging reduces their scale,
        // while cepstral shape still provides most of the discrimination.
        const float weight = k < 12 ? 1.f : .7f;
        for (std::size_t l = 0; l < lane.size(); ++l) {
            const float delta = a[k + l] - b[k + l];
            lane[l] += weight * delta * delta;
        }
    }
    return ((lane[0] + lane[1]) + (lane[2] + lane[3])) / dims;
}

inline float banded_distance(const RefinedShape& ref, const RefinedShape& query,
                              float cutoff) noexcept {
    constexpr float stretch = .018f;
    std::array<float, refine_bins + 1> row_a, row_b;
    row_a.fill(unreachable);
    row_b.fill(unreachable);
    auto* previous = row_a.data();
    auto* current = row_b.data();
    previous[0] = 0;
    const float cutoff_sum = cutoff * refine_bins;
    for (std::size_t j = 1; j <= refine_bins; ++j) {
        const auto lo = j > refine_band ? j - refine_band : 1;
        const auto hi = std::min(refine_bins, j + refine_band);
        current[lo - 1] = unreachable;
        if (hi < refine_bins) {
            current[hi + 1] = unreachable;
        }
        float best = unreachable;
        for (std::size_t k = lo; k <= hi; ++k) {
            const float from_diagonal = previous[k - 1];
            const float from_axis = std::min(previous[k], current[k - 1]) + stretch;
            const float value = std::min(from_diagonal, from_axis) +
                                frame_distance(ref[j - 1], query[k - 1]);
            current[k] = value;
            best = std::min(best, value);
        }
        if (best > cutoff_sum) {
            return unreachable;
        }
        std::swap(previous, current);
    }
    return previous[refine_bins] / refine_bins;
}

struct Candidate {
    float score;
    std::size_t index;

    bool operator<(const Candidate& other) const noexcept {
        return score == other.score ? index < other.index : score < other.score;
    }
};

template<std::size_t Capacity>
struct Shortlist {
    std::array<Candidate, Capacity> members;
    std::size_t count = 0;

    float cutoff() const noexcept {
        return count == Capacity ? members.front().score : unreachable;
    }

    void add(Candidate candidate) noexcept {
        if (count < Capacity) {
            members[count++] = candidate;
            std::push_heap(members.begin(), members.begin() + count);
        } else if (candidate < members.front()) {
            std::pop_heap(members.begin(), members.end());
            members.back() = candidate;
            std::push_heap(members.begin(), members.end());
        }
    }
};

inline float duration_cost(std::size_t n, std::size_t reference_length) noexcept {
    return .12f * std::fabs(float(n) - reference_length) /
           std::max(n, reference_length);
}

template<std::size_t Capacity>
inline void maybe_add(Shortlist<Capacity>& list, const Template& entry, std::size_t id,
                      const Shape& query, std::size_t n) noexcept {
    const auto penalty = duration_cost(n, entry.length);
    if (penalty > list.cutoff()) {
        return;
    }
    const auto score = detail::shape_distance(entry.shape, query, list.cutoff() - penalty);
    list.add({score + penalty, id});
}

template<std::size_t Capacity>
inline Hit rerank(Shortlist<Capacity>& list, const RefinedTemplate* bank,
                  const RefinedShape& query, std::size_t n) noexcept {
    Hit best;
    std::sort_heap(list.members.begin(), list.members.begin() + list.count);
    for (std::size_t j = 0; j < list.count; ++j) {
        const auto candidate = list.members[j];
        const auto& entry = bank[candidate.index];
        const auto penalty = duration_cost(n, entry.coarse.length);
        if (penalty > best.score) {
            continue;
        }
        const auto score = banded_distance(entry.fine, query, best.score - penalty) + penalty;
        if (score < best.score ||
            (best && score == best.score && candidate.index < best.template_index)) {
            best = {candidate.index, entry.coarse.phrase, score, 0, n, entry.coarse.negative};
        }
    }
    return best;
}

} // namespace refinement

inline RefinedTemplate make_refined_template(const Feature* frames, std::size_t n,
                                               std::uint16_t phrase,
                                               bool negative = false) noexcept {
    const auto coarse = make_template(frames, n, phrase, negative);
    if (!coarse.length) {
        return {};
    }
    return {coarse, refinement::resample(frames, n)};
}

inline Result match_refined_clip(const RefinedTemplate* bank, std::size_t count,
                                 const Feature* frames, std::size_t n) noexcept {
    if (!bank || !count || !detail::valid_span(frames, n)) {
        return {};
    }
    const auto coarse = detail::clip_shape(frames, n);
    refinement::Shortlist<positive_shortlist> positives;
    refinement::Shortlist<negative_shortlist> negatives;
    for (std::size_t j = 0; j < count; ++j) {
        const auto& entry = bank[j].coarse;
        if (entry.length < min_frames || entry.length > max_frames) {
            continue;
        }
        if (entry.negative) {
            refinement::maybe_add(negatives, entry, j, coarse, n);
        } else {
            refinement::maybe_add(positives, entry, j, coarse, n);
        }
    }
    const auto fine = refinement::resample(frames, n);
    return {refinement::rerank(positives, bank, fine, n),
            refinement::rerank(negatives, bank, fine, n)};
}

} // namespace tele::kws
