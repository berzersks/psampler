#pragma once

#include "silero.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

// Experimental segmentation only. Silero's scores, candidates for the
// phonetic mode, and the reference VAD implementation remain frozen.
namespace reliability {
using Sample = std::uint64_t;

class HighPassLevel {
    static constexpr double b0 = 0x1.b1631b7b9688bp-1;
    static constexpr double b1 = -0x1.b1631b7b9688bp+0;
    static constexpr double a1 = -0x1.ab50e5ad45175p+0;
    static constexpr double a2 = 0x1.6eeaa293cff3ep-1;
    double z0_ = 0, z1_ = 0, power_ = 0, frame_power_ = 0;
    unsigned count_ = 0;
    bool started_ = false;

public:
    void push(const std::int16_t* pcm, unsigned n) {
        if (!started_ && n) {
            const double x = pcm[0] / 32768.;
            z0_ = -b0*x;
            z1_ = b0*x;
            started_ = true;
        }
        for (unsigned i = 0; i < n; ++i) {
            const double x = pcm[i] / 32768.;
            const double y = b0*x + z0_;
            z0_ = z1_ + b1*x - a1*y;
            z1_ = b0*x - a2*y;
            power_ += y*y;
            if (++count_ == silero::window_samples) {
                frame_power_ = power_ / silero::window_samples;
                count_ = 0;
                power_ = 0;
            }
        }
    }

    double level(bool padded) const {
        const double power = padded && count_ ? power_/count_ : frame_power_;
        return 10.*std::log10(std::max(1e-12, power));
    }
};

class PauseVote {
    std::array<double, 100> history_{};
    unsigned count_ = 0, next_ = 0;
    struct Low { Sample start; float probability; };
    std::optional<Low> low_;
    std::optional<Sample> start_, gap_;
    std::optional<silero::Candidate> last_;
    std::optional<silero::Frame> final_;

    void candidate(Sample begin, Sample end, Sample now, Sample received, bool closed) {
        if (end-begin < 2000) return; // existing 250-ms speech minimum
        auto lo = begin > 240 ? begin-240 : 0;
        auto hi = std::min(now, end + (closed ? 240 : 0));
        if (last_ && lo <= last_->end) {
            lo = last_->start;
            hi = std::max(hi, last_->end);
        }
        longest = std::max(longest, hi-lo);
        if (closed) last_ = silero::Candidate{lo, hi};
        if (!machine && longest >= 16000) machine = received;
    }

public:
    std::optional<Sample> machine, first_break;
    Sample longest = 0;
    unsigned breaks = 0;

    void push(const silero::Frame& frame, double level) {
        bool trough = false;
        if (!frame.zero_padded && count_ >= 25) {
            auto sorted = history_;
            const auto lo = sorted.begin() + (count_-1)/5;
            const auto hi = sorted.begin() + 4*(count_-1)/5;
            const auto end = sorted.begin() + count_;
            std::nth_element(sorted.begin(), lo, end);
            const double low = *lo;
            std::nth_element(lo, hi, end);
            trough = level <= std::min(low+3., *hi-20.);
        }
        if (start_ && trough && low_ && low_->start >= *start_ + 9600 &&
            (frame.probability < .35f || low_->probability < .35f)) {
            candidate(*start_, std::min(low_->start, gap_.value_or(low_->start)),
                      frame.end, frame.received, true);
            if (!first_break) first_break = frame.received;
            ++breaks;
            start_.reset();
            gap_.reset();
        } else if (!start_) {
            if (frame.probability >= .35f) start_ = frame.start;
        } else if (frame.probability >= .35f) {
            gap_.reset();
        } else if (frame.probability < .20f) {
            if (!gap_) gap_ = frame.start;
            if (frame.start-*gap_ >= 800) {
                candidate(*start_, *gap_, frame.end, frame.received, true);
                start_.reset();
                gap_.reset();
            }
        }
        if (start_) candidate(*start_, gap_.value_or(frame.end), frame.end, frame.received, false);
        low_ = trough ? std::optional<Low>{Low{frame.start, frame.probability}} : std::nullopt;
        history_[next_] = level;
        next_ = (next_ + 1) % history_.size();
        count_ = std::min<unsigned>(count_ + 1, history_.size());
        final_ = frame;
    }

    void finish(Sample received) {
        if (start_ && final_)
            candidate(*start_, gap_.value_or(final_->end), final_->end, received, true);
    }
};
}
