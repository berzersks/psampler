#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <immintrin.h>

namespace direct8k {

constexpr std::size_t units = 128;
constexpr std::size_t gates = 4 * units;
using Vector = std::array<float, units>;
using Projection = std::array<float, gates>;

struct Weights {
    std::array<Vector, gates> rows;
    Projection bias;
};

struct PackedProjection {
#ifdef SILERO_EXPERIMENT_LSTM_TILE64
    static constexpr std::size_t tile = 64;
#else
    static constexpr std::size_t tile = 32;
#endif
    std::array<std::array<std::array<float, tile>, units>, gates / tile> blocks;
    Projection bias;

    explicit PackedProjection(const Weights& weights) : bias(weights.bias) {
        for (std::size_t r = 0; r < gates; ++r) {
            for (std::size_t k = 0; k < units; ++k) blocks[r / tile][k][r % tile] = weights.rows[r][k];
        }
    }
};

__attribute__((target("avx2,fma")))
inline Projection projection(const PackedProjection& weights, const Vector& input) {
    Projection output;
    constexpr auto tile = PackedProjection::tile;
    for (std::size_t block = 0; block < weights.blocks.size(); ++block) {
        __m256 sum[tile / 8];
        for (auto& v : sum) v = _mm256_setzero_ps();
        for (std::size_t k = 0; k < units; ++k) {
            const auto x = _mm256_set1_ps(input[k]);
            for (std::size_t lane = 0; lane < tile / 8; ++lane) {
                const auto w = _mm256_loadu_ps(weights.blocks[block][k].data() + 8 * lane);
                sum[lane] = _mm256_fmadd_ps(x, w, sum[lane]);
            }
        }
        for (std::size_t lane = 0; lane < tile / 8; ++lane) {
            const auto index = block * tile + 8 * lane;
            const auto bias = _mm256_loadu_ps(weights.bias.data() + index);
            _mm256_storeu_ps(output.data() + index, _mm256_add_ps(sum[lane], bias));
        }
    }
    return output;
}

struct State {
    Vector h, c;
};

// Coefficient order and arithmetic observed in the pinned ORT AVX/FMA path.
// Every row captures the rational approximation in descending Horner order.
constexpr float tanh_num[] = {-2.76076847742355e-16f, 2.00018790482477e-13f, -8.60467152213735e-11f,
                              5.12229709037114e-08f, 1.48572235717979e-05f, 6.37261928875436e-04f,
                              4.89352455891786e-03f};
constexpr float tanh_den[] = {1.19825839466702e-06f, 1.18534705686654e-04f,
                              2.26843463243900e-03f, 4.89352518554385e-03f};
constexpr float sigmoid_num[] = {4.37031012579801e-11f, 1.15627324459942e-07f, 6.08574864600143e-05f,
                                 8.51377133304701e-03f, 2.48287947061529e-01f};
constexpr float sigmoid_den[] = {6.10247389755681e-13f, 5.76102136993427e-09f, 6.29106785017040e-06f,
                                 1.70198817374094e-03f, 1.16817656904453e-01f, 9.93151921023180e-01f};

template <std::size_t count>
__attribute__((target("avx2,fma")))
inline __m256 polynomial(__m256 square, const float (&coef)[count]) {
    auto accumulator = _mm256_set1_ps(coef[0]);
    for (std::size_t i = 1; i < count; ++i) {
        accumulator = _mm256_fmadd_ps(accumulator, square, _mm256_set1_ps(coef[i]));
    }
    return accumulator;
}

template <bool sigmoid>
__attribute__((target("avx2,fma")))
inline __m256 activation(__m256 input) {
    constexpr float limit = sigmoid ? 18.0f : 9.0f;
    const auto x = _mm256_min_ps(_mm256_set1_ps(limit), _mm256_max_ps(_mm256_set1_ps(-limit), input));
    const auto square = _mm256_mul_ps(x, x);
    if constexpr (sigmoid) {
        const auto num = _mm256_mul_ps(x, polynomial(square, sigmoid_num));
        const auto ratio = _mm256_div_ps(num, polynomial(square, sigmoid_den));
        return _mm256_max_ps(_mm256_setzero_ps(), _mm256_add_ps(ratio, _mm256_set1_ps(.5f)));
    } else {
        const auto num = _mm256_mul_ps(x, polynomial(square, tanh_num));
        return _mm256_div_ps(num, polynomial(square, tanh_den));
    }
}

template <bool sigmoid>
__attribute__((target("avx2,fma")))
Vector activate(const float* values) {
    Vector output;
    for (std::size_t i = 0; i < units; i += 8) {
        _mm256_storeu_ps(output.data() + i, activation<sigmoid>(_mm256_loadu_ps(values + i)));
    }
    return output;
}

__attribute__((target("avx2,fma")))
inline State recurrent(const PackedProjection& hh, const PackedProjection& ih, const Vector& encoded,
                       const State& previous) {
    const auto hidden = projection(hh, previous.h);
    const auto input = projection(ih, encoded);
    const auto gate = [&](std::size_t index) __attribute__((target("avx2,fma"))) {
        return _mm256_add_ps(_mm256_loadu_ps(hidden.data() + index), _mm256_loadu_ps(input.data() + index));
    };
    State next;
    for (std::size_t i = 0; i < units; i += 8) {
        const auto first = activation<true>(gate(i));
        const auto forget = activation<true>(gate(i + units));
        const auto candidate = activation<false>(gate(i + 2 * units));
        const auto output = activation<true>(gate(i + 3 * units));
        const auto kept = _mm256_mul_ps(forget, _mm256_loadu_ps(previous.c.data() + i));
        const auto added = _mm256_mul_ps(first, candidate);
        const auto c = _mm256_add_ps(kept, added);
        const auto h = _mm256_mul_ps(output, activation<false>(c));
        _mm256_storeu_ps(next.c.data() + i, c);
        _mm256_storeu_ps(next.h.data() + i, h);
    }
    return next;
}

inline float head_logit(const Vector& hidden, const Vector& weight, float bias) {
    float sum = 0;
    for (std::size_t k = 0; k < units; k += 4) {
        float group = std::max(0.f, hidden[k]) * weight[k];
        group += std::max(0.f, hidden[k + 1]) * weight[k + 1];
        group += std::max(0.f, hidden[k + 2]) * weight[k + 2];
        group += std::max(0.f, hidden[k + 3]) * weight[k + 3];
        sum += group;
    }
    return sum + bias;
}

__attribute__((target("avx2,fma")))
inline float head_score(float logit) {
    return _mm_cvtss_f32(_mm256_castps256_ps128(activation<true>(_mm256_set1_ps(logit))));
}

}  // namespace direct8k
