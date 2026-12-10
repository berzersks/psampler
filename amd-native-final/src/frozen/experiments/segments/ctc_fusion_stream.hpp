#pragma once

#include "../normalization/bounded_front.hpp"
#include "../../research/offline/noise_gate.hpp"
#include "ctc_fusion.hpp"

namespace ctc_kws {

template<std::size_t Nodes = 1536>
struct FusionBankView {
    const Trie<Nodes>& trie;
    const tele::kws::RefinedTemplate* clean_templates = nullptr;
    std::size_t clean_count = 0;
    const std::uint16_t* clean_phrase_ids = nullptr;
    const tele::kws::RefinedTemplate* noisy_templates = nullptr;
    std::size_t noisy_count = 0;
    const std::uint16_t* noisy_phrase_ids = nullptr;
    std::size_t longest_frames = 0;
};

struct FusionHit {
    std::uint16_t phrase = none;
    std::string_view text;
    double score = 0;
    double margin = 0;
    double temporal_ratio = 0;
    std::uint64_t begin = 0;  // Zero-based beginning of the observed window.
    std::uint64_t end = 0;    // Exclusive end on the last active frame.
    std::uint64_t ready = 0;  // Total count of audio frames received.

    explicit operator bool() const noexcept { return phrase != none; }
};

template<std::size_t Nodes = 1536>
class FusionStream {
public:
    explicit FusionStream(FusionBankView<Nodes> bank,FusionProfile profile) noexcept
        : bank_(bank),profile_(profile) {}

    void reset() noexcept {
        activity_={};
        forward_.origin=0;
        forward_.consumed=0;
        packet_=first_audio_=section_=last_audio_=0;
        voiced_=0;
        first_={};
        latest_={};
    }

    FusionHit push(const offline::Block& block, const tele::Feature& feature,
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

    const FusionHit& first() const noexcept { return first_; }
    const FusionHit& latest() const noexcept { return latest_; }
    std::uint64_t frames() const noexcept { return packet_; }

private:
    static constexpr std::size_t capacity=400;
    const FusionBankView<Nodes> bank_;
    const FusionProfile profile_;
    offline::NoiseGate activity_;
    ForwardWorkspace<Nodes> forward_;
    std::array<tele::Feature,capacity> features_;
    std::array<std::array<float,symbols>,capacity> emissions_;
    std::uint64_t packet_=0,first_audio_=0,section_=0,last_audio_=0;
    unsigned voiced_=0;
    FusionHit first_,latest_;

    FusionHit score(unsigned quiet) noexcept {
        const auto limit=std::min(capacity,bank_.longest_frames*5/4);
        const auto start=last_audio_-first_audio_+1<=limit ? first_audio_ : section_;
        const auto observed=last_audio_-start+1;
        const auto received=packet_-start+1;
        if (observed<12 || observed>limit || received>capacity) return {};

        std::array<tele::Feature,capacity> speech;
        std::array<std::array<float,symbols>,capacity> logp;
        for (std::size_t j=0;j<observed;++j) speech[j]=features_[(start+j-1)%capacity];
        const auto begin=forward_.origin==start && forward_.consumed<=received
                         ? forward_.consumed:0;
        for (std::size_t j=begin;j<received;++j) logp[j]=emissions_[(start+j-1)%capacity];

        bool noisy=false;
#ifdef AMD_HYBRID
        noisy=activity_.noisy() && bank_.noisy_count;
#endif
        const auto* templates=noisy?bank_.noisy_templates:bank_.clean_templates;
        const auto count=noisy?bank_.noisy_count:bank_.clean_count;
        const auto* ids=noisy?bank_.noisy_phrase_ids:bank_.clean_phrase_ids;
        const auto temporal=temporal_phrases(templates,count,ids,speech.data(),observed);
        const auto acoustic=forward_phrases(bank_.trie,logp.data(),received,forward_,1.4f,start);
        const auto chosen=choose_fusion(temporal,acoustic,bank_.trie.phrases(),quiet,profile_);
        if (!chosen.accepted) return {};
        return {chosen.phrase,bank_.trie.phrase(chosen.phrase).text,chosen.score,chosen.margin,
                chosen.temporal_ratio,start-1,last_audio_,packet_};
    }
};

} // namespace ctc_kws
