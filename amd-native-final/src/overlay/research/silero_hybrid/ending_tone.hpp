#pragma once

#include "acoustic_probe.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>

namespace ending_tone {
using Packet = std::array<std::int16_t, 160>;
using ToneWindow = std::array<Packet, 10>;

inline bool narrow_band(const ToneWindow& window) noexcept {
    constexpr unsigned samples = 1600;
    constexpr unsigned fft_size = 2048;
    constexpr double pi = 3.14159265358979323846;
    constexpr double bin_hz = 8000.0 / fft_size;
    std::array<std::complex<double>, fft_size> spectrum{};
    double mean = 0.0;
    for (const auto& packet : window)
        for (const auto value : packet) mean += value;
    mean /= samples;
    for (unsigned k = 0; k < samples; ++k) {
        const auto value = window[k / Packet{}.size()][k % Packet{}.size()];
        spectrum[k] = (value - mean) * (.5 - .5 * std::cos(2 * pi * k / (samples - 1)));
    }
    for (unsigned i = 1, reversed = 0; i < fft_size; ++i) {
        auto bit = fft_size >> 1;
        for (; reversed & bit; bit >>= 1) reversed ^= bit;
        reversed ^= bit;
        if (i < reversed) std::swap(spectrum[i], spectrum[reversed]);
    }
    for (unsigned span = 2; span <= fft_size; span *= 2) {
        const auto step = std::polar(1.0, -2 * pi / span);
        for (unsigned i = 0; i < fft_size; i += span) {
            std::complex<double> rotation{1, 0};
            for (unsigned j = 0; j < span / 2; ++j) {
                auto& lo = spectrum[i + j];
                auto& hi = spectrum[i + j + span / 2];
                const auto projected = hi * rotation;
                hi = lo - projected;
                lo += projected;
                rotation *= step;
            }
        }
    }
    double total = 0.0, peak_energy = 0.0;
    unsigned peak = 0;
    for (unsigned k = 1; k <= fft_size / 2; ++k) {
        const auto energy = std::norm(spectrum[k]);
        total += energy;
        if (energy > peak_energy) {
            peak_energy = energy;
            peak = k;
        }
    }
    const double hz = peak * bin_hz;
    if (hz < 300 || hz > 3350) return false;
    constexpr auto radius = static_cast<unsigned>(10 / bin_hz);
    double narrow = 0.0;
    for (unsigned k = peak - radius; k <= peak + radius; ++k) narrow += std::norm(spectrum[k]);
    return narrow >= .78 * total;
}

class Gate {
    std::optional<silero::Candidate> last_;
    unsigned run_ = 0;
    unsigned lag_ = 0;
    ToneWindow tone_{};

public:
    void missing() noexcept { run_ = 0; }

    void observe(const std::optional<silero::Candidate>& closed) noexcept {
        if (closed && closed->end - closed->start >= reliability::ms(250) &&
            (!last_ || closed->start >= last_->end)) {
            last_ = closed;
            run_ = 0;
        }
    }

    bool push(const Packet& packet, std::uint64_t received, const silero::Result& state) noexcept {
        if (!last_ || !state.probability || *state.probability >= .20f ||
            last_->end - last_->start >= reliability::ms(2000) ||
            received < last_->end + reliability::ms(60) || received > last_->end + reliability::ms(4000)) {
            run_ = 0;
            return false;
        }
        const auto repeat = reliability::periodic(packet);
        if (repeat.correlation < .98) {
            run_ = 0;
            return false;
        }
        if (run_ && lag_ != repeat.lag) run_ = 0;
        lag_ = repeat.lag;
        if (run_ >= tone_.size()) return false;
        tone_[run_++] = packet;
        return run_ == tone_.size() && narrow_band(tone_);
    }
};
}  // namespace ending_tone
