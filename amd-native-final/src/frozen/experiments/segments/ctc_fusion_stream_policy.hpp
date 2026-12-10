#pragma once

#include "ctc_fusion_stream.hpp"

namespace ctc_kws {

struct FusionLogpView {
    const std::array<float,symbols>* ring = nullptr;
    std::size_t capacity = 0;
    std::size_t offset = 0;
    std::size_t size = 0;

    const std::array<float,symbols>& operator[](std::size_t index) const noexcept {
        return ring[(offset+index)%capacity];
    }
};

struct FusionTemporalInput {
    const tele::kws::RefinedTemplate* templates;
    std::size_t count;
    const std::uint16_t* phrase_ids;
    const tele::Feature* frames;
    std::size_t size;
    FusionLogpView logp;
    std::uint64_t origin = 0;
};

struct FullFusionScore {
    FusionDecision operator()(const FusionTemporalInput& input,
        const std::array<ForwardEvidence,fusion_phrases>& acoustic,
        std::size_t phrases,unsigned quiet,const FusionProfile& profile) const noexcept {
        const auto temporal=temporal_phrases(input.templates,input.count,input.phrase_ids,
                                             input.frames,input.size);
        return choose_fusion(temporal,acoustic,phrases,quiet,profile);
    }
};

template<std::size_t Nodes>
class LogForwardPolicy {
public:
    void reset() noexcept {
        work_.origin=0;
        work_.consumed=0;
    }

    std::size_t consumed(std::uint64_t origin,std::size_t n) const noexcept {
        return work_.origin==origin && work_.consumed<=n ? work_.consumed:0;
    }

    std::array<ForwardEvidence,fusion_phrases> forward(const Trie<Nodes>& trie,
        const std::array<float,symbols>* logp,std::size_t received,std::uint64_t origin) noexcept {
        return forward_phrases(trie,logp,received,work_,1.4f,origin);
    }

private:
    ForwardWorkspace<Nodes> work_{};
};

namespace policy_detail {
template<class Score>
auto reset(Score& score,int) noexcept -> decltype(score.reset(),void()) {
    score.reset();
}
template<class Score>
void reset(Score&,long) noexcept {}
} // namespace policy_detail

// This alternate entry point leaves the frozen FusionStream and its call
// order intact. Policies receive the complete acoustic score vector first.
template<std::size_t Nodes=1536,class ScorePolicy=FullFusionScore,
         class ForwardPolicy=LogForwardPolicy<Nodes>>
class PolicyFusionStream {
public:
    explicit PolicyFusionStream(FusionBankView<Nodes> bank,FusionProfile profile,
                                ScorePolicy scorer={}) noexcept
        : bank_(bank),profile_(profile),scorer_(std::move(scorer)),forward_{} {}

    PolicyFusionStream(FusionBankView<Nodes> bank,FusionProfile profile,
                       ScorePolicy scorer,ForwardPolicy forward) noexcept
        : bank_(bank),profile_(profile),scorer_(std::move(scorer)),forward_(std::move(forward)) {}

    void reset() noexcept {
        activity_={};
        forward_.reset();
        policy_detail::reset(scorer_,0);
        packet_=first_audio_=section_=last_audio_=0;
        voiced_=0;
        first_={};
        latest_={};
    }

    FusionHit push(const offline::Block& block,const tele::Feature& feature,
                   const std::array<float,symbols>& emissions) noexcept {
        const auto slot=packet_%capacity;
        features_[slot]=feature;
        emissions_[slot]=emissions;
        ++packet_;
        if (activity_.active(block)) {
            if (!first_audio_ || (last_audio_ && packet_-last_audio_>30)) first_audio_=packet_;
            if (!section_) section_=packet_;
            last_audio_=packet_;
            ++voiced_;
        }
        const auto quiet=packet_-last_audio_;
        FusionHit hit;
        if (section_ && voiced_>=6 && (quiet==3 || quiet==5)) {
            hit=score(static_cast<unsigned>(quiet));
        }
        if (section_ && quiet>=5) {section_=0;voiced_=0;}
        if (hit) {
            if (!first_) first_=hit;
            latest_=hit;
        }
        return hit;
    }

    const FusionHit& first() const noexcept {return first_;}
    const FusionHit& latest() const noexcept {return latest_;}
    std::uint64_t frames() const noexcept {return packet_;}

private:
    static constexpr std::size_t capacity=400;
    const FusionBankView<Nodes> bank_;
    const FusionProfile profile_;
    ScorePolicy scorer_;
    offline::NoiseGate activity_;
    ForwardPolicy forward_;
    std::array<tele::Feature,capacity> features_;
    std::array<std::array<float,symbols>,capacity> emissions_;
    std::uint64_t packet_=0,first_audio_=0,section_=0,last_audio_=0;
    unsigned voiced_=0;
    FusionHit first_,latest_;

    FusionHit score(unsigned quiet) noexcept {
        const auto limit=std::min(capacity,bank_.longest_frames*5/4);
        const auto start=last_audio_-first_audio_+1<=limit?first_audio_:section_;
        const auto observed=last_audio_-start+1;
        const auto received=packet_-start+1;
        if (observed<12 || observed>limit || received>capacity) return {};

        std::array<tele::Feature,capacity> speech;
        std::array<std::array<float,symbols>,capacity> logp;
        for (std::size_t j=0;j<observed;++j) speech[j]=features_[(start+j-1)%capacity];
        const auto begin=forward_.consumed(start,received);
        for (std::size_t j=begin;j<received;++j) logp[j]=emissions_[(start+j-1)%capacity];

        bool noisy=false;
#ifdef AMD_HYBRID
        noisy=activity_.noisy() && bank_.noisy_count;
#endif
        const FusionTemporalInput input{
            noisy?bank_.noisy_templates:bank_.clean_templates,
            noisy?bank_.noisy_count:bank_.clean_count,
            noisy?bank_.noisy_phrase_ids:bank_.clean_phrase_ids,
            speech.data(),observed,
            {emissions_.data(),capacity,std::size_t((start-1)%capacity),std::size_t(received)},
            start};
        const auto acoustic=forward_.forward(bank_.trie,logp.data(),received,start);
        const auto chosen=scorer_(input,acoustic,bank_.trie.phrases(),quiet,profile_);
        if (!chosen.accepted || chosen.phrase>=bank_.trie.phrases()) return {};
        return {chosen.phrase,bank_.trie.phrase(chosen.phrase).text,chosen.score,chosen.margin,
                chosen.temporal_ratio,start-1,last_audio_,packet_};
    }
};

} // namespace ctc_kws
