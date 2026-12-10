#pragma once

#include "ctc_kws.hpp"
#include "bounded_kws_refined.hpp"

namespace ctc_kws {

inline constexpr std::size_t fusion_phrases = 128;

struct ForwardEvidence {
    float log_mass = missing;
    float phone_cost = std::numeric_limits<float>::infinity();
    float relative_cost = std::numeric_limits<float>::infinity();
    float unfinished_bound = std::numeric_limits<float>::infinity();
    std::uint8_t remaining = 0;
};

template<std::size_t Nodes>
struct ForwardWorkspace {
    struct Row {
        std::array<float, Nodes> blank;
        std::array<float, Nodes> phone;
    };
    std::array<Row,2> rows;
    std::uint64_t origin = 0;
    std::size_t consumed = 0;
    std::size_t current = 0;
    float background = 0.f;
};

// Full forward probability over the received window. A single trie shares
// prefix computation across all vocabulary entries without a beam cutoff.
// A nonzero origin identifies an immutable window start within one stream.
// Subsequent calls with that origin process just the newly received frames.
template<std::size_t Nodes>
std::array<ForwardEvidence,fusion_phrases> forward_phrases(const Trie<Nodes>& trie,
    const std::array<float,symbols>* frames, std::size_t n, ForwardWorkspace<Nodes>& work,
    float cost_per_remaining_phone = 1.4f, std::uint64_t origin = 0) noexcept {
    std::array<ForwardEvidence,fusion_phrases> result;
    if (!frames || !n || n > 400 || trie.phrases() > result.size()) return result;
    if (!origin || origin != work.origin || n < work.consumed) {
        work.origin = origin;
        work.consumed = 0;
        work.current = 0;
        work.background = 0.f;
        auto& initial = work.rows[0];
        std::fill_n(initial.blank.begin(),trie.nodes(),missing);
        std::fill_n(initial.phone.begin(),trie.nodes(),missing);
        initial.blank[0] = 0;
    }
    auto* previous = &work.rows[work.current];
    auto* current = &work.rows[1-work.current];
    for (std::size_t t = work.consumed; t < n; ++t) {
        const auto& logp = frames[t];
        work.background += *std::max_element(logp.begin(),logp.end());
        current->blank[0] = previous->blank[0] + logp[0];
        current->phone[0] = missing;
        for (std::size_t i = 1; i < trie.nodes(); ++i) {
            const auto& node = trie.node(static_cast<std::uint16_t>(i));
            const auto parent = node.parent;
            const auto token = node.token;
            current->blank[i] = detail::log_add(previous->blank[i],previous->phone[i]) + logp[0];
            auto forward = detail::log_add(previous->phone[i],previous->blank[parent]);
            if (trie.node(parent).token != token) {
                forward = detail::log_add(forward,previous->phone[parent]);
            }
            current->phone[i] = forward + logp[token];
        }
        std::swap(previous,current);
    }
    work.consumed = n;
    work.current = static_cast<std::size_t>(previous-work.rows.data());
    for (std::size_t id = 0; id < trie.phrases(); ++id) {
        const auto node = trie.phrase(static_cast<std::uint16_t>(id)).node;
        const auto phones = trie.node(node).depth;
        auto& evidence = result[id];
        evidence.log_mass = detail::log_add(previous->blank[node],previous->phone[node]);
        evidence.phone_cost = -evidence.log_mass / phones;
        evidence.relative_cost = (work.background-evidence.log_mass) / phones;
        evidence.unfinished_bound = evidence.phone_cost;
        auto prefix = trie.node(node).parent;
        for (std::uint8_t remaining = 1; remaining <= 5 && prefix != 0; ++remaining) {
            const float consumed = detail::log_add(previous->blank[prefix],previous->phone[prefix]);
            const float bound = (-consumed + cost_per_remaining_phone * remaining) / phones;
            if (bound < evidence.unfinished_bound) {
                evidence.unfinished_bound = bound;
                evidence.remaining = remaining;
            }
            prefix = trie.node(prefix).parent;
        }
    }
    return result;
}

struct TemplateEvidence {
    std::array<float,fusion_phrases> positive;
    float negative;
};

struct FusionProfile {
    bool relative = false;
    double weight = 1.;
    double max_ratio = .85;
    double min_margin = .12;
    bool defer_debt = true;
};

struct FusionDecision {
    std::uint16_t phrase = none;
    double score = std::numeric_limits<double>::infinity();
    double margin = 0;
    double temporal_ratio = std::numeric_limits<double>::infinity();
    bool deferred = false;
    bool accepted = false;
};

namespace fusion_detail {
struct Normalized {
    std::array<double,fusion_phrases> values{};
    double scale = 1;
    double center = 0;
};

inline Normalized normalize(const std::array<float,fusion_phrases>& values,
                            std::size_t count,double floor) noexcept {
    Normalized result;
    std::array<double,fusion_phrases> order;
    std::size_t used = 0;
    for (std::size_t j=0;j<count;++j) if (std::isfinite(values[j])) order[used++]=values[j];
    if (!used) {
        result.values.fill(5.);
        return result;
    }
    std::sort(order.begin(),order.begin()+used);
    result.center=used%2 ? order[used/2] : (order[used/2-1]+order[used/2])*.5;
    result.scale=std::max(floor,order[(3*used)/4]-order[used/4]);
    const double high=std::max(5.,(order[used-1]-result.center)/result.scale);
    for (std::size_t j=0;j<count;++j) {
        result.values[j]=std::isfinite(values[j])?(values[j]-result.center)/result.scale:high+1.;
    }
    return result;
}
} // namespace fusion_detail

inline FusionDecision choose_fusion(const TemplateEvidence& temporal,
    const std::array<ForwardEvidence,fusion_phrases>& acoustic,std::size_t phrases,
    unsigned quiet,const FusionProfile& profile) noexcept {
    if (phrases < 2 || phrases > fusion_phrases) return {};
    std::array<float,fusion_phrases> phone{};
    for (std::size_t j=0;j<phrases;++j) {
        phone[j]=profile.relative?acoustic[j].relative_cost:acoustic[j].phone_cost;
    }
    const auto dtw=fusion_detail::normalize(temporal.positive,phrases,.025);
    const auto ctc=fusion_detail::normalize(phone,phrases,.12);
    FusionDecision best;
    double second=best.score;
    for (std::size_t j=0;j<phrases;++j) {
        const auto value=(1.-profile.weight)*dtw.values[j]+profile.weight*ctc.values[j];
        if (value<best.score) {
            second=best.score;
            best.score=value;
            best.phrase=static_cast<std::uint16_t>(j);
        } else {
            second=std::min(second,value);
        }
    }
    if (best.phrase==none) return best;
    best.margin=second-best.score;
    best.temporal_ratio=temporal.positive[best.phrase]/std::max(1.e-7, double(temporal.negative));
    if (profile.defer_debt && quiet==3 && profile.weight>0) {
        for (std::size_t j=0;j<phrases;++j) {
            if (j==best.phrase || !acoustic[j].remaining) continue;
            double pending=acoustic[j].unfinished_bound;
            if (profile.relative) pending-=double(acoustic[j].phone_cost)-acoustic[j].relative_cost;
            const auto rival=(1.-profile.weight)*dtw.values[j]+
                profile.weight*(pending-ctc.center)/ctc.scale;
            if (rival<best.score+.12) {
                best.deferred=true;
                break;
            }
        }
    }
    best.accepted=!best.deferred && best.margin>=profile.min_margin &&
                  best.temporal_ratio<=profile.max_ratio;
    return best;
}

// Reserve the top two coarse exemplars per construction. Every positive
// phrase is represented in the DTW reranking even if CTC missed its prefix.
inline TemplateEvidence temporal_phrases(const tele::kws::RefinedTemplate* bank,
    std::size_t count, const std::uint16_t* phrase_ids, const tele::Feature* features,
    std::size_t n) noexcept {
    namespace ref = tele::kws::refinement;
    TemplateEvidence result;
    result.positive.fill(tele::kws::unreachable);
    result.negative = tele::kws::unreachable;
    if (!bank || !phrase_ids || !tele::kws::detail::valid_span(features,n)) return result;
    std::array<ref::Shortlist<2>,fusion_phrases> shortlist;
    ref::Shortlist<8> negatives;
    const auto coarse = tele::kws::detail::clip_shape(features,n);
    const auto fine = ref::resample(features,n);
    for (std::size_t j = 0; j < count; ++j) {
        const auto& entry = bank[j].coarse;
        if (!entry.length) continue;
        if (entry.negative) {
            ref::maybe_add(negatives,entry,j,coarse,n);
        } else if (phrase_ids[j] < fusion_phrases) {
            ref::maybe_add(shortlist[phrase_ids[j]],entry,j,coarse,n);
        }
    }
    for (std::size_t j = 0; j < result.positive.size(); ++j) {
        result.positive[j] = ref::rerank(shortlist[j],bank,fine,n).score;
    }
    result.negative = ref::rerank(negatives,bank,fine,n).score;
    return result;
}

} // namespace ctc_kws
