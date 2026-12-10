#pragma once

#include "silero.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace reliability {

// The VAD still bridges short dips for endpointing and phonetic scheduling.
// For a duration-only publication, require a continuous run of that evidence.
class ContinuousSpeech {
    const double start_probability_;
    const double stop_probability_;
    const std::uint64_t machine_samples_;
    const std::uint64_t padding_;
#ifdef HYBRID_EXPERIMENT_UNCONFIRMED_ONSET
    const std::uint64_t min_speech_;
    std::optional<std::uint64_t> candidate_start_;
    bool contradicted_onset_ = false;
    std::optional<bool> guard_duration_;
#endif
    std::optional<std::uint64_t> start_;
    bool reached_ = false;

public:
    explicit ContinuousSpeech(const silero::Config& settings) noexcept
        : start_probability_(settings.classify_threshold),
          stop_probability_(std::max(settings.classify_threshold - .15, .01)),
          machine_samples_(std::ceil(settings.max_speech_ms * 8)),
          padding_(std::nearbyint(settings.pad_ms * 8))
#ifdef HYBRID_EXPERIMENT_UNCONFIRMED_ONSET
          , min_speech_(std::nearbyint(settings.min_speech_ms * 8))
#endif
          {}

    void observe(const silero::Frame& frame) noexcept {
#ifdef HYBRID_EXPERIMENT_UNCONFIRMED_ONSET
        // Endpointing can bridge a dip from an onset before minimum speech.
        // Treat that raw duration as tentative until an uninterrupted run.
        if (!guard_duration_) {
            if (frame.active_candidate && candidate_start_ != frame.active_candidate->start) {
                candidate_start_ = frame.active_candidate->start;
                contradicted_onset_ = false;
            }
            if (frame.active_candidate && frame.probability < stop_probability_ &&
                frame.start - frame.active_candidate->start < min_speech_) {
                contradicted_onset_ = true;
            }
            if (frame.first_machine) guard_duration_ = contradicted_onset_;
        }
#endif
        if (reached_ || frame.zero_padded) return;
        if (frame.probability < stop_probability_) {
            start_.reset();
            return;
        }
        if (!start_ && frame.probability >= start_probability_) start_ = frame.start;
        if (start_) {
            const auto begin = *start_ - std::min(*start_, padding_);
            reached_ = frame.end - begin >= machine_samples_;
        }
    }

    bool reached() const noexcept {
#ifdef HYBRID_EXPERIMENT_UNCONFIRMED_ONSET
        if (!guard_duration_.value_or(false)) return true;
#endif
        return reached_;
    }

#ifdef AMD_EXPERIMENT_REUSE_SESSION
    void reset() noexcept {
        start_.reset();
        reached_ = false;
#ifdef HYBRID_EXPERIMENT_UNCONFIRMED_ONSET
        candidate_start_.reset();
        contradicted_onset_ = false;
        guard_duration_.reset();
#endif
    }
#endif
};

} // namespace reliability
