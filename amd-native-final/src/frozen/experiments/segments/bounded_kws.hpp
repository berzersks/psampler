#pragma once

// Include after bounded_front.hpp, which defines tele::Feature and tele::dims.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace tele::kws {

inline constexpr std::size_t max_frames = 400;
inline constexpr std::size_t min_frames = 12;
inline constexpr std::size_t segments = 6;
inline constexpr std::size_t no_template = std::numeric_limits<std::size_t>::max();
inline constexpr float unreachable = std::numeric_limits<float>::infinity();
inline constexpr std::size_t max_search_templates = 640;

using Shape = std::array<Feature, segments>;

struct Template {
    Shape shape{};
    std::uint16_t phrase = 0;
    std::uint16_t length = 0;
    bool negative = false;
};

struct Hit {
    std::size_t template_index = no_template;
    std::uint16_t phrase = 0;
    float score = unreachable;
    std::size_t begin = 0;
    std::size_t end = 0;
    bool negative = false;

    explicit operator bool() const noexcept { return template_index != no_template; }
};

struct Result {
    Hit positive;
    Hit negative;

    Hit best() const noexcept {
        return negative.score < positive.score ? negative : positive;
    }
};

struct Workspace {
    std::array<Feature, max_frames + 1> sums;
};

struct SearchBounds {
    std::size_t first_begin = 0;
    std::size_t last_begin = max_frames;
    std::size_t first_end = min_frames;
    std::size_t last_end = max_frames;
    std::size_t end_step = 2;
};

namespace detail {

inline constexpr float centering = .70f;
inline constexpr float segment_penalty = .25f;
inline constexpr float length_penalty = .10f;
inline constexpr std::size_t duration_step = 4;
inline constexpr std::size_t duration_buckets = max_frames / duration_step + 1;
inline constexpr std::uint16_t no_entry = std::numeric_limits<std::uint16_t>::max();

inline bool valid_span(const Feature* frames, std::size_t n) noexcept {
    return frames && n >= min_frames && n <= max_frames;
}

inline void center(Shape& shape, const Feature& mean) noexcept {
    for (auto& segment : shape) {
        for (std::size_t k = 0; k < dims; ++k) {
            segment[k] -= centering * mean[k];
        }
    }
}

inline Shape clip_shape(const Feature* frames, std::size_t n) noexcept {
    Shape shape{};
    Feature sum{};
    for (std::size_t j = 0; j < segments; ++j) {
        const auto begin = n * j / segments;
        const auto end = n * (j + 1) / segments;
        const float scale = 1.f / (end - begin);
        for (std::size_t frame = begin; frame < end; ++frame) {
            for (std::size_t k = 0; k < dims; ++k) {
                shape[j][k] += frames[frame][k];
            }
        }
        for (std::size_t k = 0; k < dims; ++k) {
            sum[k] += shape[j][k];
            shape[j][k] *= scale;
        }
    }
    const float scale = 1.f / n;
    for (auto& value : sum) {
        value *= scale;
    }
    center(shape, sum);
    return shape;
}

inline void make_sums(Workspace& work, const Feature* frames, std::size_t n) noexcept {
    work.sums[0].fill(0);
    for (std::size_t j = 0; j < n; ++j) {
        for (std::size_t k = 0; k < dims; ++k) {
            work.sums[j + 1][k] = work.sums[j][k] + frames[j][k];
        }
    }
}

inline Shape window_shape(const Workspace& work, std::size_t begin, std::size_t n) noexcept {
    Shape shape;
    Feature mean;
    const float scale = 1.f / n;
    for (std::size_t k = 0; k < dims; ++k) {
        mean[k] = (work.sums[begin + n][k] - work.sums[begin][k]) * scale;
    }
    for (std::size_t j = 0; j < segments; ++j) {
        const auto lo = begin + n * j / segments;
        const auto hi = begin + n * (j + 1) / segments;
        const float fraction = 1.f / (hi - lo);
        for (std::size_t k = 0; k < dims; ++k) {
            shape[j][k] = (work.sums[hi][k] - work.sums[lo][k]) * fraction;
        }
    }
    center(shape, mean);
    return shape;
}

inline float shape_distance(const Shape& a, const Shape& b, float cutoff) noexcept {
    static_assert(dims % 4 == 0);
    constexpr float bin_scale = 1.f / dims;
    constexpr float total_scale = bin_scale / segments;
    float total = 0;
    float worst = 0;
    for (std::size_t j = 0; j < segments; ++j) {
        std::array<float, 4> lane{};
        for (std::size_t k = 0; k < dims; k += lane.size()) {
            for (std::size_t l = 0; l < lane.size(); ++l) {
                const float delta = a[j][k + l] - b[j][k + l];
                lane[l] += delta * delta;
            }
        }
        const float error = (lane[0] + lane[1]) + (lane[2] + lane[3]);
        total += error;
        worst = std::max(worst, error);
        // The remaining segments and the worst-segment penalty only add cost.
        if (total * total_scale > cutoff) {
            return unreachable;
        }
    }
    const float mean = total * total_scale;
    return mean + segment_penalty * std::max(0.f, worst * bin_scale - mean);
}

inline void update(Result& best, const Template& entry, std::size_t index,
                   const Shape& query, std::size_t begin, std::size_t end) noexcept {
    auto& hit = entry.negative ? best.negative : best.positive;
    const auto length = end - begin;
    const float difference = std::fabs(float(length) - entry.length);
    const float penalty = length_penalty * difference /
                          std::max<std::size_t>(length, entry.length);
    if (penalty > hit.score) {
        return;
    }
    const float shape = shape_distance(entry.shape, query, hit.score - penalty);
    const float score = shape + penalty;
    if (score < hit.score || (hit && score == hit.score && index < hit.template_index)) {
        hit = {index, entry.phrase, score, begin, end, entry.negative};
    }
}

inline std::size_t duration_bucket(std::size_t frames) noexcept {
    const auto bucket = (frames + duration_step / 2) / duration_step;
    return std::clamp(bucket, min_frames / duration_step, duration_buckets - 1);
}

} // namespace detail

inline Template make_template(const Feature* frames, std::size_t n, std::uint16_t phrase,
                              bool negative = false) noexcept {
    if (!detail::valid_span(frames, n)) {
        return {};
    }
    return {detail::clip_shape(frames, n), phrase, static_cast<std::uint16_t>(n), negative};
}

inline Result match_clip(const Template* bank, std::size_t count,
                         const Feature* frames, std::size_t n) noexcept {
    Result hits;
    if (!bank || !count || !detail::valid_span(frames, n)) {
        return hits;
    }
    const auto shape = detail::clip_shape(frames, n);
    for (std::size_t index = 0; index < count; ++index) {
        if (bank[index].length >= min_frames && bank[index].length <= max_frames) {
            detail::update(hits, bank[index], index, shape, 0, n);
        }
    }
    return hits;
}

// A read-only view of the caller's immutable template bank after indexing.
// The underlying array must stay alive and at the same address.
struct SearchIndex {
    struct Entry {
        std::uint16_t id;
        std::uint16_t next;
    };

    const Template* bank = nullptr;
    std::array<std::uint16_t, detail::duration_buckets> buckets;
    std::array<Entry, max_search_templates * 3> entries;
};

inline bool index_templates(SearchIndex& index, const Template* bank,
                            std::size_t count) noexcept {
    index.bank = nullptr;
    if (!bank || !count || count > max_search_templates) {
        return false;
    }
    index.buckets.fill(detail::no_entry);
    std::uint16_t used = 0;
    for (std::size_t id = 0; id < count; ++id) {
        const auto frames = bank[id].length;
        if (frames < min_frames || frames > max_frames) {
            continue;
        }
        const std::array<std::size_t, 3> scales = {
            detail::duration_bucket((4u * frames + 2) / 5),
            detail::duration_bucket(frames),
            detail::duration_bucket((5u * frames + 2) / 4)
        };
        for (std::size_t k = 0; k < scales.size(); ++k) {
            if (k == 0 || scales[k] != scales[k - 1]) {
                auto& first = index.buckets[scales[k]];
                index.entries[used] = {static_cast<std::uint16_t>(id), first};
                first = used++;
            }
        }
    }
    if (used == 0) {
        return false;
    }
    index.bank = bank;
    return true;
}

// Search only spans fully observed in the supplied window. Bounds are inclusive
// for both coordinates, and each returned end denotes the first excluded frame.
inline Result match_search(const SearchIndex& index, const Feature* frames,
                           std::size_t n, Workspace& work,
                           SearchBounds bounds = {}) noexcept {
    Result hits;
    if (!index.bank || !detail::valid_span(frames, n) || bounds.end_step == 0 ||
        bounds.first_begin > bounds.last_begin) {
        return hits;
    }
    auto end = std::max(bounds.first_end, min_frames);
    const auto last_end = std::min(bounds.last_end, n);
    if (end > last_end) {
        return hits;
    }
    detail::make_sums(work, frames, n);
    for (;;) {
        for (std::size_t bucket = min_frames / detail::duration_step;
             bucket <= end / detail::duration_step; ++bucket) {
            const auto length = bucket * detail::duration_step;
            const auto begin = end - length;
            auto entry = index.buckets[bucket];
            if (entry == detail::no_entry || begin < bounds.first_begin ||
                begin > bounds.last_begin) {
                continue;
            }
            const auto shape = detail::window_shape(work, begin, length);
            for (; entry != detail::no_entry; entry = index.entries[entry].next) {
                const auto id = index.entries[entry].id;
                detail::update(hits, index.bank[id], id, shape, begin, end);
            }
        }
        if (bounds.end_step > last_end - end) {
            break;
        }
        end += bounds.end_step;
    }
    return hits;
}

} // namespace tele::kws
