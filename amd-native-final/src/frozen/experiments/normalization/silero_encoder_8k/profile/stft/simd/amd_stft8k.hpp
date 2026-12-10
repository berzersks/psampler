#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <immintrin.h>

namespace amd_stft8k {

using Window = std::array<float, 288>;
using Basis = std::array<std::array<float, 128>, 130>;
using Magnitude = std::array<float, 260>;
using Padded = std::array<float, 320>;
using Spectrum = std::array<float, 520>;

inline Padded reflect(const Window& input) noexcept {
    Padded buffer;
    std::copy(input.begin(), input.end(), buffer.begin());
    for (std::size_t i = 0; i < 32; ++i) buffer[input.size() + i] = input[input.size() - 2 - i];
    return buffer;
}

// The companion model uses binary32 with rounding to nearest and no implicit
// contraction. Compile the caller with -ffp-contract=off and without fast-math.
class Packed {
    static constexpr std::size_t bins = 65, taps = 128, stride = 64, times = 4, lanes = 8;
    static constexpr std::size_t bands = (bins + lanes - 1) / lanes;

    struct alignas(32) Tap {
        std::array<float, lanes> real, imag;
    };

    using Block = std::array<Tap, taps>;
    std::array<Block, bands> blocks_{};

    struct Sums {
        __m256 real[times], imag[times];
    };

    __attribute__((target("avx2,fma")))
    static void accumulate(const Block& block, const Padded& input, Sums& sum) noexcept {
        for (std::size_t t = 0; t < times; ++t) sum.real[t] = sum.imag[t] = _mm256_setzero_ps();
        for (std::size_t k = 0; k < taps; ++k) {
            const auto real = _mm256_load_ps(block[k].real.data());
            const auto imag = _mm256_load_ps(block[k].imag.data());
            for (std::size_t t = 0; t < times; ++t) {
                const auto x = _mm256_set1_ps(input[t * stride + k]);
                sum.real[t] = _mm256_fmadd_ps(x, real, sum.real[t]);
                sum.imag[t] = _mm256_fmadd_ps(x, imag, sum.imag[t]);
            }
        }
    }

    // Vector lanes are adjacent frequency bins. Store the four time positions
    // for each bin consecutively to match the ONNX output layout.
    __attribute__((target("avx2,fma")))
    static void store(const __m256 (&v)[times], float* output, bool tail) noexcept {
        const auto ab_lo = _mm256_unpacklo_ps(v[0], v[1]);
        const auto cd_lo = _mm256_unpacklo_ps(v[2], v[3]);
        const auto x0 = _mm256_shuffle_ps(ab_lo, cd_lo, 0x44);
        _mm_storeu_ps(output, _mm256_castps256_ps128(x0));
        if (tail) return;

        const auto ab_hi = _mm256_unpackhi_ps(v[0], v[1]);
        const auto cd_hi = _mm256_unpackhi_ps(v[2], v[3]);
        const auto x1 = _mm256_shuffle_ps(ab_lo, cd_lo, 0xee);
        const auto x2 = _mm256_shuffle_ps(ab_hi, cd_hi, 0x44);
        const auto x3 = _mm256_shuffle_ps(ab_hi, cd_hi, 0xee);
        _mm_storeu_ps(output + 4, _mm256_castps256_ps128(x1));
        _mm_storeu_ps(output + 8, _mm256_castps256_ps128(x2));
        _mm_storeu_ps(output + 12, _mm256_castps256_ps128(x3));
        _mm_storeu_ps(output + 16, _mm256_extractf128_ps(x0, 1));
        _mm_storeu_ps(output + 20, _mm256_extractf128_ps(x1, 1));
        _mm_storeu_ps(output + 24, _mm256_extractf128_ps(x2, 1));
        _mm_storeu_ps(output + 28, _mm256_extractf128_ps(x3, 1));
    }

public:
    explicit Packed(const Basis& basis) noexcept {
        for (std::size_t bin = 0; bin < bins; ++bin) {
            for (std::size_t k = 0; k < taps; ++k) {
                auto& tap = blocks_[bin / lanes][k];
                tap.real[bin % lanes] = basis[bin][k];
                tap.imag[bin % lanes] = basis[bins + bin][k];
            }
        }
    }

    // Call once before entering either AVX2/FMA method.
    static bool supported() noexcept {
        return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
    }

    __attribute__((target("avx2,fma")))
    void magnitude(const Window& window, Magnitude& result) const noexcept {
        const auto padded = reflect(window);
        for (std::size_t i = 0; i < bands; ++i) {
            Sums sum;
            accumulate(blocks_[i], padded, sum);
            __m256 value[times];
            for (std::size_t t = 0; t < times; ++t) {
                const auto rr = _mm256_mul_ps(sum.real[t], sum.real[t]);
                const auto ii = _mm256_mul_ps(sum.imag[t], sum.imag[t]);
                value[t] = _mm256_sqrt_ps(_mm256_add_ps(rr, ii));
            }
            store(value, result.data() + i * lanes * times, i + 1 == bands);
        }
    }

    // Same accumulators as magnitude(), with raw real and imaginary outputs.
    __attribute__((target("avx2,fma")))
    void spectrum(const Window& window, Spectrum& result) const noexcept {
        const auto padded = reflect(window);
        for (std::size_t i = 0; i < bands; ++i) {
            Sums sum;
            accumulate(blocks_[i], padded, sum);
            const auto index = i * lanes * times;
            const bool tail = i + 1 == bands;
            store(sum.real, result.data() + index, tail);
            store(sum.imag, result.data() + bins * times + index, tail);
        }
    }
};

}  // namespace amd_stft8k
