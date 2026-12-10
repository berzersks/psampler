#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace tele {

inline constexpr int dims = 16;
using Feature = std::array<float, dims>;

namespace front_detail {

constexpr int hop = 160;
constexpr int window = 200;
constexpr int overlap = window - hop;
constexpr int fft_size = 256;
constexpr int bins = fft_size / 2 + 1;
constexpr int bands = 24;
constexpr int cepstra = 12;
constexpr int deltas = dims - cepstra;
constexpr double pi = 3.14159265358979323846;

struct Complex {
    float real;
    float imag;
};

struct Filter {
    int begin = bins;
    int end = 0;
    std::array<float, bins> weight{};
};

struct Tables {
    std::array<float, window> hamming{};
    std::array<int, window> bit_reverse{};
    std::array<Complex, fft_size / 2> twiddle{};
    std::array<Filter, bands> mel_filter{};
    std::array<std::array<float, bands>, cepstra> dct{};

    Tables() noexcept {
        for (int i = 0; i < window; ++i) {
            hamming[i] = float(.54 - .46 * std::cos(2 * pi * i / (window - 1)));
            for (int bit = 0; bit < 8; ++bit) {
                bit_reverse[i] = (bit_reverse[i] << 1) | ((i >> bit) & 1);
            }
        }
        for (int i = 0; i < fft_size / 2; ++i) {
            const double angle = -2 * pi * i / fft_size;
            twiddle[i] = {float(std::cos(angle)), float(std::sin(angle))};
        }

        const auto mel = [](double hz) { return 2595 * std::log10(1 + hz / 700); };
        const double low_mel = mel(100);
        const double mel_step = (mel(3800) - low_mel) / (bands + 1);
        for (int bin = 0; bin < bins; ++bin) {
            const double position = (mel(8000.0 * bin / fft_size) - low_mel) / mel_step;
            for (int k = 0; k < bands; ++k) {
                const float weight = float(1 - std::abs(position - (k + 1)));
                if (weight <= 0) continue;
                auto& filter = mel_filter[k];
                filter.begin = std::min(filter.begin, bin);
                filter.end = bin + 1;
                filter.weight[bin] = weight;
            }
        }
        for (int k = 0; k < cepstra; ++k) {
            const double scale = std::sqrt(2.0 / bands) / (k < 2 ? 4 : k < 6 ? 2.5 : 1.8);
            for (int j = 0; j < bands; ++j) {
                dct[k][j] = float(scale * std::cos(pi * (k + 1) * (j + .5) / bands));
            }
        }
    }
};

inline const Tables tables;

inline void fft(std::array<Complex, fft_size>& values) noexcept {
    for (int len = 2; len <= fft_size; len *= 2) {
        const int half = len / 2;
        const int step = fft_size / len;
        for (int start = 0; start < fft_size; start += len) {
            for (int i = 0; i < half; ++i) {
                const Complex twiddle = tables.twiddle[i * step];
                const Complex high = values[start + i + half];
                const Complex low = values[start + i];
                const float real = high.real * twiddle.real - high.imag * twiddle.imag;
                const float imag = high.real * twiddle.imag + high.imag * twiddle.real;
                values[start + i] = {low.real + real, low.imag + imag};
                values[start + i + half] = {low.real - real, low.imag - imag};
            }
        }
    }
}

inline std::array<float, bands> log_mel(const std::array<Complex, fft_size>& spectrum) noexcept {
    std::array<float, bins> power;
    for (int bin = 0; bin < bins; ++bin) {
        const auto value = spectrum[bin];
        power[bin] = value.real * value.real + value.imag * value.imag;
    }

    std::array<float, bands> energies;
    float peak = 1e-12f;
    for (int k = 0; k < bands; ++k) {
        const auto& filter = tables.mel_filter[k];
        float energy = 0;
        for (int bin = filter.begin; bin < filter.end; ++bin) {
            energy += power[bin] * filter.weight[bin];
        }
        energies[k] = energy;
        peak = std::max(peak, energy);
    }
    // Relative log floor, 60 dB below the most energetic Mel band.
    const float inverse_peak = 1.f / peak;
    for (auto& value : energies) value = std::log(std::max(1e-6f, value * inverse_peak));
    return energies;
}

}  // namespace front_detail

// One Front per stream. Default construction represents a fresh stream.
// Each push consumes a complete 20 ms block and uses no future samples.
struct Front {
    void clear_overlap() noexcept {
        tail_.fill(0.f);
        previous_sample_ = 0.f;
    }

    Feature push(const std::int16_t* samples160) noexcept {
        using namespace front_detail;
        std::array<Complex, fft_size> spectrum{};
        const auto& table = tables;
        for (int i = 0; i < overlap; ++i) {
            spectrum[table.bit_reverse[i]].real = tail_[i] * table.hamming[i];
        }
        for (int i = 0; i < hop; ++i) {
            const float sample = samples160[i] * (1.f / 32768.f);
            const float emphasized = sample - .97f * previous_sample_;
            previous_sample_ = sample;
            const int at = overlap + i;
            spectrum[table.bit_reverse[at]].real = emphasized * table.hamming[at];
            if (i >= hop - overlap) tail_[i - (hop - overlap)] = emphasized;
        }
        fft(spectrum);

        const auto mel = log_mel(spectrum);
        Feature out{};
        for (int k = 0; k < cepstra; ++k) {
            float cepstrum = 0;
            for (int j = 0; j < bands; ++j) cepstrum += table.dct[k][j] * mel[j];
            mean_[k] += .025f * (cepstrum - mean_[k]);
            out[k] = cepstrum - .65f * mean_[k];
        }
        for (int k = 0; k < deltas; ++k) {
            const float older = frames_ == 0 ? out[k] : frames_ == 1 ? previous_[k] : older_[k];
            out[cepstra + k] = .65f * (out[k] - older);
            older_[k] = previous_[k];
            previous_[k] = out[k];
        }
        if (frames_ < 2) ++frames_;
        return out;
    }

private:
    std::array<float, front_detail::overlap> tail_{};
    std::array<float, front_detail::cepstra> mean_{};
    std::array<float, front_detail::deltas> previous_{};
    std::array<float, front_detail::deltas> older_{};
    float previous_sample_ = 0;
    unsigned frames_ = 0;
};

}  // namespace tele
