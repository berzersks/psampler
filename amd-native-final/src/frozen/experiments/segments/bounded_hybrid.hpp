#pragma once

#include "bounded_kws_refined.hpp"

// Include after phone_acoustic.hpp, which also declares tele::Feature.
#include <string_view>

namespace tele::kws {

inline constexpr std::size_t hybrid_positive_phrases = 12;
inline constexpr std::size_t hybrid_negative_phrases = 6;
inline constexpr std::size_t hybrid_phrases = hybrid_positive_phrases + hybrid_negative_phrases;
inline constexpr std::size_t hybrid_phone_states = 224;
inline constexpr float calibrated_neural_phone_weight = .5f;

struct PhoneGraph {
    struct Node {
        std::uint8_t state = 0;
        std::uint8_t incoming = 0;
        std::array<std::uint8_t, 4> skipped{};
    };

    std::array<Node, hybrid_phone_states> nodes{};
    std::uint16_t size = 0;
    std::uint16_t lexical = 0;
    std::uint8_t final_count = 0;
    std::array<std::uint8_t, 4> final_skipped{};
};

inline PhoneGraph make_phone_graph(std::string_view text) {
    static_assert(state_count <= std::numeric_limits<std::uint8_t>::max());
    const auto phones = pronunciation(text, true);
    PhoneGraph graph;
    for (int phone : phones) {
        if (graph.size + phone_states(phone) > hybrid_phone_states) {
            return {};
        }
        graph.lexical += phone != silence_phone;
        for (int phase = 0; phase < phone_states(phone); ++phase) {
            graph.nodes[graph.size++].state = static_cast<std::uint8_t>(state_id(phone, phase));
        }
    }
    if (!graph.lexical) {
        return {};
    }
    const auto start_of_phone = [](int state) {
        return state != 0 && (state - 1) % 3 == 0;
    };
    for (std::size_t i = 0; i < graph.size; ++i) {
        auto& node = graph.nodes[i];
        std::uint8_t skipped = 0;
        for (auto from = i; from > 0;) {
            const auto state = graph.nodes[--from].state;
            if (node.incoming == node.skipped.size()) {
                return {};
            }
            node.skipped[node.incoming++] = skipped;
            if (start_of_phone(state)) {
                break;
            }
            skipped += state != 0;
        }
    }
    std::uint8_t skipped = 0;
    for (std::size_t i = graph.size; i > 0;) {
        const auto state = graph.nodes[--i].state;
        if (graph.final_count == graph.final_skipped.size()) {
            return {};
        }
        graph.final_skipped[graph.final_count++] = skipped;
        if (start_of_phone(state)) {
            break;
        }
        skipped += state != 0;
    }
    return graph;
}

struct HybridCandidate {
    Hit temporal;
    float phone = unreachable;
};

struct HybridRanking {
    std::array<HybridCandidate, hybrid_positive_phrases> positives;
    std::array<HybridCandidate, hybrid_negative_phrases> negatives;
};

struct HybridWorkspace {
    std::array<std::array<std::array<float, hybrid_phone_states>, hybrid_phrases>, 2> rows;
};

namespace hybrid_detail {

template<std::size_t Capacity>
class DistinctTexts {
public:
    void add(const RefinedTemplate& entry, std::size_t index,
             const RefinedShape& shape, std::size_t n) noexcept {
        auto chosen = pick(entry.coarse.phrase);
        const auto penalty = refinement::duration_cost(n, entry.coarse.length);
        if (penalty > hits_[chosen].temporal.score) {
            return;
        }
        const auto score = refinement::banded_distance(entry.fine, shape,
            hits_[chosen].temporal.score - penalty) + penalty;
        auto& slot = hits_[chosen].temporal;
        if (score < slot.score || (slot && score == slot.score && index < slot.template_index)) {
            slot = {index, entry.coarse.phrase, score, 0, n, entry.coarse.negative};
        }
    }

    std::array<HybridCandidate, Capacity> take() const noexcept { return hits_; }

private:
    std::size_t pick(std::uint16_t phrase) const noexcept {
        std::size_t worst = 0;
        for (std::size_t j = 0; j < hits_.size(); ++j) {
            const auto& hit = hits_[j].temporal;
            const auto& weakest = hits_[worst].temporal;
            if (hit && hit.phrase == phrase) {
                return j;
            }
            if (hit.score > weakest.score ||
                (hit.score == weakest.score && hit.template_index > weakest.template_index)) {
                worst = j;
            }
        }
        return worst;
    }

    std::array<HybridCandidate, Capacity> hits_{};
};

template<std::size_t PhraseCapacity, std::size_t RefCapacity>
inline std::array<HybridCandidate, PhraseCapacity> rank(
    refinement::Shortlist<RefCapacity>& refs, const RefinedTemplate* bank,
    const RefinedShape& shape, std::size_t n) noexcept {
    DistinctTexts<PhraseCapacity> result;
    std::sort_heap(refs.members.begin(), refs.members.begin() + refs.count);
    for (std::size_t j = 0; j < refs.count; ++j) {
        const auto id = refs.members[j].index;
        result.add(bank[id], id, shape, n);
    }
    return result.take();
}

inline float final_score(const PhoneGraph& graph, const float* row,
                         std::size_t n) noexcept {
    float best = unreachable;
    for (std::size_t k = 0; k < graph.final_count; ++k) {
        best = std::min(best, row[graph.size - 1 - k] + .12f * graph.final_skipped[k]);
    }
    return best / n;
}

template<class Costs>
inline void score_all(HybridRanking& ranking, const PhoneGraph* graphs,
                      std::size_t graph_count, Costs&& costs,
                      const Feature* frames, std::size_t n, HybridWorkspace& work) noexcept {
    std::array<const PhoneGraph*, hybrid_phrases> filters;
    std::array<HybridCandidate*, hybrid_phrases> candidates;
    std::size_t active = 0;
    const auto collect = [&](auto& words) {
        for (auto& word : words) {
            if (!word.temporal || word.temporal.phrase >= graph_count) {
                continue;
            }
            const auto& graph = graphs[word.temporal.phrase];
            if (graph.size && graph.lexical <= n) {
                filters[active] = &graph;
                candidates[active++] = &word;
            }
        }
    };
    collect(ranking.positives);
    collect(ranking.negatives);
    if (active == 0) {
        return;
    }
    const auto first = costs(frames[0]);
    auto* previous = &work.rows[0];
    auto* current = &work.rows[1];
    for (std::size_t word = 0; word < active; ++word) {
        const auto& graph = *filters[word];
        auto& row = (*previous)[word];
        std::fill_n(row.begin(), graph.size, unreachable);
        row[0] = first[graph.nodes[0].state];
        if (graph.nodes[0].state == 0 && graph.size > 1) {
            row[1] = first[graph.nodes[1].state];
        }
    }
    for (std::size_t t = 1; t < n; ++t) {
        const auto emission = costs(frames[t]);
        for (std::size_t word = 0; word < active; ++word) {
            const auto& graph = *filters[word];
            const auto& prior = (*previous)[word];
            auto& row = (*current)[word];
            for (std::size_t i = 0; i < graph.size; ++i) {
                const auto& node = graph.nodes[i];
                float best = prior[i];
                for (std::size_t k = 0; k < node.incoming; ++k) {
                    best = std::min(best, prior[i - k - 1] + .025f + .12f * node.skipped[k]);
                }
                row[i] = best + emission[node.state];
            }
        }
        std::swap(previous, current);
    }
    for (std::size_t word = 0; word < active; ++word) {
        candidates[word]->phone = final_score(*filters[word], (*previous)[word].data(), n);
    }
}

template<std::size_t Capacity>
inline Hit winner(const std::array<HybridCandidate, Capacity>& words, float weight,
                  float phone_offset) noexcept {
    Hit best;
    for (const auto& word : words) {
        const auto& hit = word.temporal;
        const auto adjustment = weight > 0.f && std::isfinite(phone_offset)
            ? weight * (std::isfinite(word.phone) ? word.phone - phone_offset : 1.f)
            : 0.f;
        const auto score = hit.score + adjustment;
        if (score < best.score ||
            (best && score == best.score && hit.template_index < best.template_index)) {
            best = hit;
            best.score = score;
        }
    }
    return best;
}

} // namespace hybrid_detail

template<class Costs>
inline HybridRanking rank_hybrid_clip_with(const RefinedTemplate* bank, std::size_t count,
                                      const PhoneGraph* graphs, std::size_t graph_count,
                                      Costs&& costs, const Feature* frames,
                                      std::size_t n, HybridWorkspace& work) noexcept {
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
    HybridRanking ranking{hybrid_detail::rank<hybrid_positive_phrases>(positives, bank, fine, n),
                          hybrid_detail::rank<hybrid_negative_phrases>(negatives, bank, fine, n)};
    if (graphs && graph_count) {
        hybrid_detail::score_all(ranking, graphs, graph_count, costs, frames, n, work);
    }
    return ranking;
}

inline HybridRanking rank_hybrid_clip(const RefinedTemplate* bank, std::size_t count,
                                      const PhoneGraph* graphs, std::size_t graph_count,
                                      const PhoneAcoustic& model, const Feature* frames,
                                      std::size_t n, HybridWorkspace& work) noexcept {
    return rank_hybrid_clip_with(bank, count, graphs, graph_count,
        [&model](const Feature& frame) { return model.costs(frame); }, frames, n, work);
}

inline Result choose_hybrid(const HybridRanking& ranking, float phone_weight) noexcept {
    float offset = unreachable;
    for (const auto& candidate : ranking.positives) {
        offset = std::min(offset, candidate.phone);
    }
    for (const auto& candidate : ranking.negatives) {
        offset = std::min(offset, candidate.phone);
    }
    return {hybrid_detail::winner(ranking.positives, phone_weight, offset),
            hybrid_detail::winner(ranking.negatives, phone_weight, offset)};
}

inline Result match_hybrid_clip(const RefinedTemplate* bank, std::size_t count,
                                 const PhoneGraph* graphs, std::size_t graph_count,
                                 const PhoneAcoustic& model, const Feature* frames,
                                 std::size_t n, HybridWorkspace& work,
                                 float phone_weight) noexcept {
    if (!(phone_weight > 0.f) || !std::isfinite(phone_weight)) {
        return match_refined_clip(bank, count, frames, n);
    }
    return choose_hybrid(rank_hybrid_clip(bank, count, graphs, graph_count, model, frames,
                                         n, work), phone_weight);
}

} // namespace tele::kws
