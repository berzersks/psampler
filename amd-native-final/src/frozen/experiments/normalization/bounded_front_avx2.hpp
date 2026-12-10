#pragma once

#include "bounded_front.hpp"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(TELE_FRONT_DISABLE_AVX2)
#include <immintrin.h>
#include <variant>
#define TELE_FRONT_BUILD_AVX2
#endif

namespace tele {

#ifdef TELE_FRONT_BUILD_AVX2
namespace front_avx2_detail {

using namespace front_detail;

struct Spectrum {
    alignas(32) std::array<float, fft_size> real{};
    alignas(32) std::array<float, fft_size> imag{};
};

struct State {
    std::array<float, overlap> tail{};
    std::array<float, cepstra> mean{};
    std::array<float, deltas> previous{}, older{};
    float sample = 0;
    unsigned frames = 0;
};

struct PackedTables {
    // Three 8-lane stages, followed by the five contiguous half stages.
    static constexpr int small_stage_size = 3 * 8;
    static constexpr int twiddle_size = small_stage_size + fft_size - 8;
    alignas(32) std::array<float, twiddle_size> real{}, imag{};
    alignas(32) std::array<std::array<float, 16>, bands> dct{};

    PackedTables() noexcept {
        int offset = 0;
        for (int half = 1; half < fft_size; half *= 2) {
            const int lanes = std::max(8, half);
            for (int j = 0; j < lanes; ++j) {
                const auto w = tables.twiddle[(j % half) * (fft_size / (2 * half))];
                real[offset + j] = w.real;
                imag[offset + j] = w.imag;
            }
            offset += lanes;
        }
        for (int j = 0; j < bands; ++j) {
            for (int k = 0; k < cepstra; ++k) dct[j][k] = tables.dct[k][j];
        }
    }
};

inline const PackedTables packed;

inline Spectrum prepare(State& s, const std::int16_t* input) noexcept {
    Spectrum spectrum;
    for (int i = 0; i < overlap; ++i) {
        spectrum.real[tables.bit_reverse[i]] = s.tail[i] * tables.hamming[i];
    }
    for (int i = 0; i < hop; ++i) {
        const float pcm = input[i] * (1.f / 32768.f);
        const float emphasized = pcm - .97f * s.sample;
        s.sample = pcm;
        const int at = overlap + i;
        spectrum.real[tables.bit_reverse[at]] = emphasized * tables.hamming[at];
        if (i >= hop - overlap) s.tail[i - (hop - overlap)] = emphasized;
    }
    return spectrum;
}

template<int Half, int Mask, int Offset>
__attribute__((target("avx2,no-fma")))
inline void small_radix(__m256& real, __m256& imag) noexcept {
    const __m256i order = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    const auto low = _mm256_andnot_si256(_mm256_set1_epi32(Half), order);
    const auto high = _mm256_or_si256(_mm256_set1_epi32(Half), order);
    const auto tw_real = _mm256_load_ps(packed.real.data() + Offset);
    const auto tw_imag = _mm256_load_ps(packed.imag.data() + Offset);
    const auto a_real = _mm256_permutevar8x32_ps(real, low);
    const auto a_imag = _mm256_permutevar8x32_ps(imag, low);
    const auto b_real = _mm256_permutevar8x32_ps(real, high);
    const auto b_imag = _mm256_permutevar8x32_ps(imag, high);
    const auto mix_real = _mm256_sub_ps(_mm256_mul_ps(b_real, tw_real), _mm256_mul_ps(b_imag, tw_imag));
    const auto mix_imag = _mm256_add_ps(_mm256_mul_ps(b_real, tw_imag), _mm256_mul_ps(b_imag, tw_real));
    real = _mm256_blend_ps(_mm256_add_ps(a_real, mix_real), _mm256_sub_ps(a_real, mix_real), Mask);
    imag = _mm256_blend_ps(_mm256_add_ps(a_imag, mix_imag), _mm256_sub_ps(a_imag, mix_imag), Mask);
}

__attribute__((target("avx2,no-fma")))
inline void fft(Spectrum& spectrum) noexcept {
    auto* xr = spectrum.real.data();
    auto* xi = spectrum.imag.data();
    for (int i = 0; i < fft_size; i += 8) {
        auto real = _mm256_load_ps(xr + i);
        auto imag = _mm256_load_ps(xi + i);
        small_radix<1, 0xaa, 0>(real, imag);
        small_radix<2, 0xcc, 8>(real, imag);
        small_radix<4, 0xf0, 16>(real, imag);
        _mm256_store_ps(xr + i, real);
        _mm256_store_ps(xi + i, imag);
    }
    int offset = PackedTables::small_stage_size;
    for (int half = 8; half < fft_size; half *= 2) {
        for (int block = 0; block < fft_size; block += 2 * half) {
            for (int j = 0; j < half; j += 8) {
                const auto low = block + j;
                const auto high = low + half;
                const auto ar = _mm256_load_ps(xr + low);
                const auto ai = _mm256_load_ps(xi + low);
                const auto br = _mm256_load_ps(xr + high);
                const auto bi = _mm256_load_ps(xi + high);
                const auto wr = _mm256_load_ps(packed.real.data() + offset + j);
                const auto wi = _mm256_load_ps(packed.imag.data() + offset + j);
                const auto real = _mm256_sub_ps(_mm256_mul_ps(br, wr), _mm256_mul_ps(bi, wi));
                const auto imag = _mm256_add_ps(_mm256_mul_ps(br, wi), _mm256_mul_ps(bi, wr));
                _mm256_store_ps(xr + low, _mm256_add_ps(ar, real));
                _mm256_store_ps(xi + low, _mm256_add_ps(ai, imag));
                _mm256_store_ps(xr + high, _mm256_sub_ps(ar, real));
                _mm256_store_ps(xi + high, _mm256_sub_ps(ai, imag));
            }
        }
        offset += half;
    }
}

using Mel = std::array<float, bands>;

__attribute__((target("avx2,no-fma")))
inline Mel log_mel(const Spectrum& spectrum) noexcept {
    alignas(32) std::array<float, (bins + 7) & ~7> power;
    for (int i = 0; i < bins; i += 8) {
        const auto real = _mm256_load_ps(spectrum.real.data() + i);
        const auto imag = _mm256_load_ps(spectrum.imag.data() + i);
        _mm256_store_ps(power.data() + i, _mm256_add_ps(_mm256_mul_ps(real, real), _mm256_mul_ps(imag, imag)));
    }
    Mel energy;
    float peak = 1e-12f;
    for (int k = 0; k < bands; ++k) {
        const auto& filter = tables.mel_filter[k];
        float sum = 0.f;
        for (int j = filter.begin; j < filter.end; ++j) sum += power[j] * filter.weight[j];
        energy[k] = sum;
        peak = std::max(peak, sum);
    }
    const auto inverse_peak = 1.f / peak;
    for (auto& e : energy) e = std::log(std::max(1e-6f, e * inverse_peak));
    return energy;
}

__attribute__((target("avx2,no-fma")))
inline Feature cepstrum(State& s, const Mel& m) noexcept {
    auto low = _mm256_setzero_ps(), high = _mm256_setzero_ps();
    for (int j = 0; j < bands; ++j) {
        const auto x = _mm256_set1_ps(m[j]);
        low = _mm256_add_ps(low, _mm256_mul_ps(x, _mm256_load_ps(packed.dct[j].data())));
        high = _mm256_add_ps(high, _mm256_mul_ps(x, _mm256_load_ps(packed.dct[j].data() + 8)));
    }
    alignas(32) Feature out;
    _mm256_store_ps(out.data(), low);
    _mm256_store_ps(out.data() + 8, high);
    for (int k = 0; k < cepstra; ++k) {
        s.mean[k] += .025f * (out[k] - s.mean[k]);
        out[k] -= .65f * s.mean[k];
    }
    for (int k = 0; k < deltas; ++k) {
        const auto past = s.frames == 0 ? out[k] : s.frames == 1 ? s.previous[k] : s.older[k];
        out[cepstra + k] = .65f * (out[k] - past);
        s.older[k] = s.previous[k];
        s.previous[k] = out[k];
    }
    if (s.frames < 2) ++s.frames;
    return out;
}

__attribute__((target("avx2,no-fma")))
inline Feature push(State& state, const std::int16_t* samples) noexcept {
    auto spectrum = prepare(state, samples);
    fft(spectrum);
    return cepstrum(state, log_mel(spectrum));
}

}  // namespace front_avx2_detail
#endif

class FrontAvx2 {
public:
    explicit FrontAvx2(bool enable_avx2 = true) noexcept {
#ifdef TELE_FRONT_BUILD_AVX2
        if (enable_avx2 && __builtin_cpu_supports("avx2")) state_.emplace<front_avx2_detail::State>();
#else
        (void)enable_avx2;
#endif
    }

    bool uses_avx2() const noexcept {
#ifdef TELE_FRONT_BUILD_AVX2
        return std::holds_alternative<front_avx2_detail::State>(state_);
#else
        return false;
#endif
    }

    Feature push(const std::int16_t* samples160) noexcept {
#ifdef TELE_FRONT_BUILD_AVX2
        if (auto* simd = std::get_if<front_avx2_detail::State>(&state_)) {
            return front_avx2_detail::push(*simd, samples160);
        }
        return std::get<Front>(state_).push(samples160);
#else
        return state_.push(samples160);
#endif
    }

private:
#ifdef TELE_FRONT_BUILD_AVX2
    std::variant<Front, front_avx2_detail::State> state_;
#else
    Front state_;
#endif
};

}  // namespace tele

#ifdef TELE_FRONT_BUILD_AVX2
#undef TELE_FRONT_BUILD_AVX2
#endif
