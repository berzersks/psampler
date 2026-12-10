#pragma once

#include <array>
#include <cstddef>
#include <immintrin.h>

namespace amd_encoder8k {

using Magnitude = std::array<float, 260>;
using Encoded = std::array<float, 128>;
// Each layer's row-major ONNX [output][input][tap] weights, then its bias.
using Parameters = std::array<float, 86784>;

namespace detail {

template <std::size_t In, std::size_t Times, std::size_t OutTimes, std::size_t Stride>
inline auto columns(const float* source) noexcept {
    std::array<std::array<float, In * 3>, OutTimes> result;
    for (std::size_t t = 0; t < OutTimes; ++t) {
        for (std::size_t c = 0; c < In; ++c) {
            for (std::size_t tap = 0; tap < 3; ++tap) {
                const auto at = t * Stride + tap;
                result[t][c * 3 + tap] = at > 0 && at <= Times ? source[c * Times + at - 1] : 0.0f;
            }
        }
    }
    return result;
}

template <std::size_t In, std::size_t Out, std::size_t Times, std::size_t OutTimes, std::size_t Stride>
class Spatial {
    static constexpr std::size_t lanes = 8, k_count = In * 3;
    alignas(32) std::array<std::array<std::array<float, lanes>, k_count>, Out / lanes> weights_{};
    std::array<float, Out> bias_{};

public:
    Spatial(const float* weights, const float* bias) noexcept {
        for (std::size_t o = 0; o < Out; ++o) {
            for (std::size_t k = 0; k < k_count; ++k) weights_[o / lanes][k][o % lanes] = weights[o * k_count + k];
            bias_[o] = bias[o];
        }
    }

    __attribute__((target("avx2,fma")))
    void run(const float* source, float* output) const noexcept {
        const auto x = columns<In, Times, OutTimes, Stride>(source);
        const auto zero = _mm256_setzero_ps();
        for (std::size_t block = 0; block < weights_.size(); ++block) {
            __m256 sum[OutTimes];
            for (auto& v : sum) v = zero;
            for (std::size_t k = 0; k < k_count; ++k) {
                const auto w = _mm256_load_ps(weights_[block][k].data());
                for (std::size_t t = 0; t < OutTimes; ++t) {
                    sum[t] = _mm256_fmadd_ps(_mm256_set1_ps(x[t][k]), w, sum[t]);
                }
            }
            const auto bias = _mm256_loadu_ps(bias_.data() + block * lanes);
            for (std::size_t t = 0; t < OutTimes; ++t) {
                alignas(32) std::array<float, lanes> values;
                _mm256_store_ps(values.data(), _mm256_max_ps(_mm256_add_ps(sum[t], bias), zero));
                for (std::size_t lane = 0; lane < lanes; ++lane) output[(block * lanes + lane) * OutTimes + t] = values[lane];
            }
        }
    }
};

template <std::size_t In, std::size_t Out, std::size_t Times>
class OnePosition {
    static constexpr std::size_t lanes = 8;
    static constexpr std::size_t k_count = In * 3;
    alignas(32) std::array<std::array<float, k_count>, Out> weights_{};
    std::array<float, Out> bias_{};

    // One sum per lane; sum lanes 0..3 and 4..7 separately in ascending
    // order before combining halves. Each output uses this same tree.
    __attribute__((target("avx2,fma")))
    static __m128 horizontal_four(const __m256 (&s)[4]) noexcept {
        const auto ab_lo = _mm256_unpacklo_ps(s[0], s[1]);
        const auto ab_hi = _mm256_unpackhi_ps(s[0], s[1]);
        const auto cd_lo = _mm256_unpacklo_ps(s[2], s[3]);
        const auto cd_hi = _mm256_unpackhi_ps(s[2], s[3]);
        const auto x0 = _mm256_castpd_ps(_mm256_unpacklo_pd(_mm256_castps_pd(ab_lo), _mm256_castps_pd(cd_lo)));
        const auto x1 = _mm256_castpd_ps(_mm256_unpackhi_pd(_mm256_castps_pd(ab_lo), _mm256_castps_pd(cd_lo)));
        const auto x2 = _mm256_castpd_ps(_mm256_unpacklo_pd(_mm256_castps_pd(ab_hi), _mm256_castps_pd(cd_hi)));
        const auto x3 = _mm256_castpd_ps(_mm256_unpackhi_pd(_mm256_castps_pd(ab_hi), _mm256_castps_pd(cd_hi)));
        const auto halves = _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(x0, x1), x2), x3);
        return _mm_add_ps(_mm256_castps256_ps128(halves), _mm256_extractf128_ps(halves, 1));
    }

public:
    OnePosition(const float* weights, const float* bias) noexcept {
        for (std::size_t o = 0; o < Out; ++o) {
            for (std::size_t k = 0; k < k_count; ++k) weights_[o][k] = weights[o * k_count + k];
            bias_[o] = bias[o];
        }
    }

    __attribute__((target("avx2,fma")))
    void run(const float* source, float* output) const noexcept {
        const auto x = columns<In, Times, 1, 1>(source);
        for (std::size_t o = 0; o < Out; o += 4) {
            __m256 sums[4];
            for (auto& s : sums) s = _mm256_setzero_ps();
            for (std::size_t k = 0; k < k_count; k += lanes) {
                const auto values = _mm256_loadu_ps(x[0].data() + k);
                for (std::size_t row = 0; row < 4; ++row) {
                    const auto w = _mm256_load_ps(weights_[o + row].data() + k);
                    sums[row] = _mm256_add_ps(sums[row], _mm256_mul_ps(values, w));
                }
            }
            const auto summed = _mm_add_ps(horizontal_four(sums), _mm_loadu_ps(bias_.data() + o));
            _mm_storeu_ps(output + o, _mm_max_ps(summed, _mm_setzero_ps()));
        }
    }
};

}  // namespace detail

// Compile with -ffp-contract=off and without fast-math. This is necessary
// because the two one-position kernels use separate multiply and add.
class Packed {
    detail::Spatial<65, 128, 4, 4, 1> first_;
    detail::Spatial<128, 64, 4, 2, 2> second_;
    detail::OnePosition<64, 64, 2> third_;
    detail::OnePosition<64, 128, 1> fourth_;

public:
    struct Intermediate {
        std::array<float, 512> first;
        std::array<float, 128> second;
        std::array<float, 64> third;
    };

    explicit Packed(const Parameters& params) noexcept
        : first_(params.data(), params.data() + 24960),
          second_(params.data() + 25088, params.data() + 49664),
          third_(params.data() + 49728, params.data() + 62016),
          fourth_(params.data() + 62080, params.data() + 86656) {}

    static bool supported() noexcept {
        return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
    }

    void encode_with_intermediate(const Magnitude& input, Encoded& output, Intermediate& values) const noexcept {
        first_.run(input.data(), values.first.data());
        second_.run(values.first.data(), values.second.data());
        third_.run(values.second.data(), values.third.data());
        fourth_.run(values.third.data(), output.data());
    }

    void encode(const Magnitude& input, Encoded& output) const noexcept {
        Intermediate intermediate;
        encode_with_intermediate(input, output, intermediate);
    }
};

}  // namespace amd_encoder8k
