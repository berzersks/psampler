#pragma once

#include "phone_ctc_v2.hpp"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define TELE_CTC_V2_AVX2_DISPATCH 1
#endif

namespace tele {

namespace transposed_ctc_detail {

constexpr std::size_t tile = 8;

#if defined(TELE_CTC_V2_AVX2_DISPATCH)
inline bool avx2_available() noexcept { return __builtin_cpu_supports("avx2"); }
#else
inline bool avx2_available() noexcept { return false; }
#endif

template <std::size_t inputs, std::size_t outputs>
class Projection {
    static_assert(inputs % 4 == 0 && outputs % tile == 0);

public:
    bool load(std::istream& in) {
        for (std::size_t unit = 0; unit < outputs; ++unit) {
            const auto start = unit / tile * inputs * tile + unit % tile;
            for (std::size_t k = 0; k < inputs; ++k) {
                auto& value = weights_[start + k * tile];
                if (!(in >> value) || !std::isfinite(value) || std::abs(value) > 100.f) return false;
            }
        }
        for (auto& value : bias_) {
            if (!(in >> value) || !std::isfinite(value) || std::abs(value) > 100.f) return false;
        }
        return true;
    }

    template <bool relu>
    void project(const std::array<float, inputs>& input, std::array<float, outputs>& output,
                 bool vector) const noexcept {
#if defined(TELE_CTC_V2_AVX2_DISPATCH)
        if (vector) {
            avx2<relu>(input, output);
            return;
        }
#else
        (void)vector;
#endif
        for (std::size_t block = 0; block < outputs; block += tile) {
            const auto* weights = weights_.data() + block * inputs;
            for (std::size_t unit = 0; unit < tile; ++unit) {
                std::array<float, 4> lane{};
                for (std::size_t i = 0; i < inputs; i += 4) {
                    for (std::size_t k = 0; k < lane.size(); ++k) {
                        lane[k] += weights[(i + k) * tile + unit] * input[i + k];
                    }
                }
                const float value = bias_[block + unit] + ((lane[0] + lane[1]) + (lane[2] + lane[3]));
                output[block + unit] = relu ? std::max(0.f, value) : value;
            }
        }
    }

private:
#if defined(TELE_CTC_V2_AVX2_DISPATCH)
    // Each SIMD lane is one output unit. Each output still accumulates
    // inputs in four independent groups and reduces in the reference order.
    template <bool relu>
    __attribute__((target("avx2,no-fma")))
    void avx2(const std::array<float, inputs>& input,
              std::array<float, outputs>& output) const noexcept {
        const __m256 zero = _mm256_setzero_ps();
        for (std::size_t block = 0; block < outputs; block += tile) {
            const float* weights = weights_.data() + block * inputs;
            auto a = zero, b = zero, c = zero, d = zero;
            for (std::size_t i = 0; i < inputs; i += 4) {
                a = _mm256_add_ps(a, _mm256_mul_ps(_mm256_load_ps(weights), _mm256_set1_ps(input[i])));
                b = _mm256_add_ps(b, _mm256_mul_ps(_mm256_load_ps(weights + 8), _mm256_set1_ps(input[i + 1])));
                c = _mm256_add_ps(c, _mm256_mul_ps(_mm256_load_ps(weights + 16), _mm256_set1_ps(input[i + 2])));
                d = _mm256_add_ps(d, _mm256_mul_ps(_mm256_load_ps(weights + 24), _mm256_set1_ps(input[i + 3])));
                weights += 32;
            }
            auto value = _mm256_add_ps(_mm256_load_ps(bias_.data() + block),
                _mm256_add_ps(_mm256_add_ps(a, b), _mm256_add_ps(c, d)));
            if constexpr (relu) value = _mm256_max_ps(value, zero);
            _mm256_storeu_ps(output.data() + block, value);
        }
    }
#endif

    alignas(32) std::array<float, inputs * outputs> weights_{};
    alignas(32) std::array<float, outputs> bias_{};
};

}  // namespace transposed_ctc_detail

// Inference-only adapter for TELE_PHONE_CTC_V2. One model is shared by
// streams. Loading stores only the packed weights, not a second copy.
class PhoneCtcV2Transposed {
public:
    using State = PhoneCtcV2::State;
    using Activation = PhoneCtcV2::Activation;

    bool load(std::istream& in) {
        PhoneCtcV2Transposed candidate;
        std::string tag;
        int coefficients = 0, width = 0, symbols = 0;
        if (!(in >> tag >> coefficients >> width >> symbols) || tag != "TELE_PHONE_CTC_V2" ||
            coefficients != dims || width != PhoneCtcV2::units || symbols != ctc_symbols) return false;
        if (!(in >> candidate.blank_penalty_) || !std::isfinite(candidate.blank_penalty_) ||
            std::abs(candidate.blank_penalty_) > 12.f) return false;
        for (float& x : candidate.center_) if (!(in >> x) || !std::isfinite(x)) return false;
        for (float& x : candidate.inverse_) if (!(in >> x) || !(x > 0) || x > 5) return false;
        if (!candidate.first_.load(in) || !candidate.second_.load(in) || !candidate.output_.load(in)) return false;
        candidate.avx2_ = transposed_ctc_detail::avx2_available();
        candidate.loaded_ = true;
        *this = candidate;
        return true;
    }

    bool uses_avx2() const noexcept { return avx2_; }

    float blank_penalty() const noexcept { return blank_penalty_; }

    CtcLogProbs push(State& state, const Feature& frame) const noexcept {
        CtcLogProbs output;
        if (!loaded_) {
            output.fill(ctc_detail::impossible);
            output[ctc_blank] = 0;
            return output;
        }

        auto& current = state.raw[state.raw_at];
        for (int k = 0; k < dims; ++k) {
            current[k] = std::clamp((frame[k] - center_[k]) * inverse_[k], -7.f, 7.f);
        }
        ShortInput short_input;
        for (std::size_t i = 0; i < PhoneCtcV2::short_lags.size(); ++i) {
            const auto lag = std::min(unsigned(PhoneCtcV2::short_lags[i]), state.observed);
            const auto& earlier = state.raw[(state.raw_at + 3 - lag) % 3];
            std::copy(earlier.begin(), earlier.end(), short_input.begin() + i * dims);
        }

        auto& encoded = state.encoded[state.encoded_at];
        first_.project<true>(short_input, encoded, avx2_);
        LongInput long_input;
        for (std::size_t i = 0; i < PhoneCtcV2::long_lags.size(); ++i) {
            const auto lag = std::min(unsigned(PhoneCtcV2::long_lags[i]), state.observed);
            const auto& earlier = state.encoded[(state.encoded_at + 12 - lag) % 12];
            std::copy(earlier.begin(), earlier.end(), long_input.begin() + i * PhoneCtcV2::units);
        }
        state.raw_at = (state.raw_at + 1) % 3;
        state.encoded_at = (state.encoded_at + 1) % 12;
        state.observed = std::min(11u, state.observed + 1);

        Activation second;
        second_.project<true>(long_input, second, avx2_);
        output_.project<false>(second, output, avx2_);
        output[ctc_blank] -= blank_penalty_;
        const float peak = *std::max_element(output.begin(), output.end());
        float sum = 0;
        for (float& x : output) {
            x -= peak;
            sum += std::exp(x);
        }
        const float norm = std::log(sum);
        for (float& x : output) x -= norm;
        return output;
    }

private:
    using ShortInput = std::array<float, PhoneCtcV2::short_inputs>;
    using LongInput = std::array<float, PhoneCtcV2::long_inputs>;
    transposed_ctc_detail::Projection<PhoneCtcV2::short_inputs, PhoneCtcV2::units> first_;
    transposed_ctc_detail::Projection<PhoneCtcV2::long_inputs, PhoneCtcV2::units> second_;
    transposed_ctc_detail::Projection<PhoneCtcV2::units, ctc_symbols> output_;
    Feature center_{};
    Feature inverse_{};
    float blank_penalty_ = 0;
    bool loaded_ = false;
    bool avx2_ = false;
};

}  // namespace tele

#if defined(TELE_CTC_V2_AVX2_DISPATCH)
#undef TELE_CTC_V2_AVX2_DISPATCH
#endif
