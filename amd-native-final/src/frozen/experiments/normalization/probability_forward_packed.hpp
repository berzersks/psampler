#pragma once

#include "bounded_front.hpp"
#include "../segments/ctc_fusion.hpp"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define TELE_FORWARD_AVX2 1
#endif

namespace joint {

// One immutable layout per trie. The call-site keeps the trie and this
// layout alive until its last stream ends.
template <std::size_t Nodes>
class PackedProbabilityLayout {
public:
    explicit PackedProbabilityLayout(const ctc_kws::Trie<Nodes>& trie) : trie_(trie) {
        if (trie.phrases() > ctc_kws::fusion_phrases) throw std::invalid_argument("too many forward phrases");
        for (std::size_t i = 1; i < trie.nodes(); ++i) {
            const auto& node = trie.node(static_cast<std::uint16_t>(i));
            parents_[i] = node.parent;
            symbols_[i] = node.token;
            allow_[i] = trie.node(node.parent).token != node.token ? ~std::uint64_t(0) : 0;
        }

        std::array<std::uint16_t, Nodes> slots;
        slots.fill(ctc_kws::none);
        const auto slot = [&](std::uint16_t node) {
            auto& found = slots[node];
            if (found == ctc_kws::none) {
                found = static_cast<std::uint16_t>(unique_);
                nodes_for_mass_[unique_++] = node;
            }
            return found;
        };
        for (std::size_t i = 0; i < trie.phrases(); ++i) {
            const auto node = trie.phrase(static_cast<std::uint16_t>(i)).node;
            auto& word = words_[i];
            word.terminal = slot(node);
            word.depth = trie.node(node).depth;
            auto parent = trie.node(node).parent;
            for (std::size_t j = 0; j < word.ancestors.size() && parent; ++j) {
                word.ancestors[word.ancestors_count++] = slot(parent);
                parent = trie.node(parent).parent;
            }
        }
#ifdef TELE_FORWARD_AVX2
        avx2_ = __builtin_cpu_supports("avx2");
#endif
    }

    bool uses_avx2() const noexcept { return avx2_; }
    std::size_t shared_log_masses() const noexcept { return unique_; }

private:
    template <std::size_t, bool>
    friend class PackedProbabilityForward;
    static constexpr auto mass_capacity = std::min(Nodes, ctc_kws::fusion_phrases * 6);

    struct Phrase {
        std::uint16_t terminal = 0;
        std::array<std::uint16_t, 5> ancestors{};
        std::uint8_t depth = 1;
        std::uint8_t ancestors_count = 0;
    };
    const ctc_kws::Trie<Nodes>& trie_;
    alignas(32) std::array<std::uint32_t, Nodes> parents_{};
    alignas(32) std::array<std::uint32_t, Nodes> symbols_{};
    alignas(32) std::array<std::uint64_t, Nodes> allow_{};
    std::array<std::uint16_t, mass_capacity> nodes_for_mass_{};
    std::array<Phrase, ctc_kws::fusion_phrases> words_{};
    std::size_t unique_ = 0;
    bool avx2_ = false;
};

template <std::size_t Nodes, bool LazyScale = false>
class PackedProbabilityForward {
    using Trie = ctc_kws::Trie<Nodes>;
    using Layout = PackedProbabilityLayout<Nodes>;
    using Emissions = std::array<float, ctc_kws::symbols>;
    using Scores = std::array<ctc_kws::ForwardEvidence, ctc_kws::fusion_phrases>;

    struct Row {
        std::array<double, Nodes> blank{}, phone{};
        double scale = 1.;
    };

public:
    explicit PackedProbabilityForward(const Layout& layout) noexcept : layout_(layout) {}

    void reset() noexcept {
        origin_ = 0;
        consumed_ = 0;
    }

    std::size_t consumed(std::uint64_t origin, std::size_t n) const noexcept {
        return origin && origin_ == origin && consumed_ <= n ? consumed_ : 0;
    }

    Scores forward(const Trie& trie, const Emissions* input, std::size_t n, std::uint64_t origin) noexcept {
        Scores scores;
        if (!n || n > 400 || !input || trie.phrases() > scores.size() || &trie != &layout_.trie_) return scores;
        if (!consumed(origin, n)) {
            current_ = consumed_ = 0;
            origin_ = origin;
            log_scale_ = background_ = 0;
            scalar_only_ = false;
            auto& first = rows_[0];
            std::fill_n(first.blank.begin(), trie.nodes(), 0.);
            std::fill_n(first.phone.begin(), trie.nodes(), 0.);
            first.blank[0] = 1.;
            first.scale = 1.;
        }
        for (std::size_t t = consumed_; t < n; ++t) {
            const auto& in = input[t];
            const auto high = *std::max_element(in.begin(), in.end());
            if (!std::isfinite(high)) {
                reset();
                return {};
            }
            std::array<double, ctc_kws::symbols> emits;
            for (std::size_t i = 0; i < emits.size(); ++i) {
                emits[i] = std::exp(double(in[i]) - high);
                // The frozen implementation's scalar NaN comparison is not
                // associative. Keep that path if an input poisons any mass.
                scalar_only_ |= std::isnan(emits[i]);
            }
            const auto& previous = rows_[current_];
            auto& next = rows_[1 - current_];
            next.blank[0] = normalized(previous.blank[0], previous.scale) * emits[0];
            next.phone[0] = 0.;
            double largest = next.blank[0];
            std::size_t i = 1;
#ifdef TELE_FORWARD_AVX2
            if (layout_.avx2_ && !scalar_only_) i = advance_simd(previous, next, emits, largest, trie.nodes());
#endif
            for (; i < trie.nodes(); ++i) {
                const auto parent = layout_.parents_[i];
                const auto stay = normalized(previous.phone[i], previous.scale);
                next.blank[i] = (stay + normalized(previous.blank[i], previous.scale)) * emits[0];
                const double extra = layout_.allow_[i] ? normalized(previous.phone[parent], previous.scale) : 0.;
                next.phone[i] = (stay + normalized(previous.blank[parent], previous.scale) + extra) *
                                emits[layout_.symbols_[i]];
                largest = std::max(largest, std::max(next.blank[i], next.phone[i]));
            }
            if (!(largest > 0)) {
                reset();
                return {};
            }
            const double inverse = 1. / largest;
            if (!std::isfinite(inverse)) scalar_only_ = true;
            if constexpr (LazyScale) {
                next.scale = inverse;
            } else {
                std::size_t j = 0;
#ifdef TELE_FORWARD_AVX2
                if (layout_.avx2_ && !scalar_only_) j = rescale_simd(next, inverse, trie.nodes());
#endif
                for (; j < trie.nodes(); ++j) {
                    next.blank[j] *= inverse;
                    next.phone[j] *= inverse;
                }
            }
            log_scale_ += std::log(largest) + high;
            background_ += high;
            current_ = 1 - current_;
        }
        consumed_ = n;
        const auto& now = rows_[current_];
        std::array<float, Layout::mass_capacity> mass;
        for (std::size_t i = 0; i < layout_.unique_; ++i) {
            const auto node = layout_.nodes_for_mass_[i];
            const auto a = normalized(now.blank[node], now.scale);
            const auto b = normalized(now.phone[node], now.scale);
            mass[i] = float(std::log(a + b) + log_scale_);
        }
        for (std::size_t j = 0; j < trie.phrases(); ++j) {
            const auto& word = layout_.words_[j];
            auto& target = scores[j];
            target.log_mass = mass[word.terminal];
            target.phone_cost = -target.log_mass / word.depth;
            target.relative_cost = (background_ - target.log_mass) / word.depth;
            target.unfinished_bound = target.phone_cost;
            for (std::uint8_t i = 0; i < word.ancestors_count; ++i) {
                const auto left = std::uint8_t(i + 1);
                const auto bound = (-mass[word.ancestors[i]] + 1.4f * left) / word.depth;
                if (bound < target.unfinished_bound) {
                    target.unfinished_bound = bound;
                    target.remaining = left;
                }
            }
        }
        return scores;
    }

private:
    static double normalized(double x, double inverse) noexcept {
        // LazyScale rounds the original per-cell multiply before any
        // subsequent addition, never distributes it over a sum.
        if constexpr (LazyScale) return x * inverse;
        return x;
    }

#ifdef TELE_FORWARD_AVX2
    __attribute__((target("avx2,no-fma")))
    std::size_t advance_simd(const Row& previous, Row& next, const std::array<double, ctc_kws::symbols>& emits,
                             double& largest, std::size_t count) const noexcept {
        const auto blank_loss = _mm256_set1_pd(emits[0]);
        const auto prior_scale = _mm256_set1_pd(previous.scale);
        auto largest_lanes = _mm256_set1_pd(largest);
        std::size_t i = 1;
        for (; i + 4 <= count; i += 4) {
            const auto parent = _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(layout_.parents_.data() + i));
            const auto token = _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(layout_.symbols_.data() + i));
            const auto allow = _mm256_castsi256_pd(_mm256_loadu_si256(
                reinterpret_cast<const __m256i_u*>(layout_.allow_.data() + i)));
            auto stay = _mm256_loadu_pd(previous.phone.data() + i);
            auto same_blank = _mm256_loadu_pd(previous.blank.data() + i);
            auto parent_blank = _mm256_i32gather_pd(previous.blank.data(), parent, 8);
            auto parent_phone = _mm256_mask_i32gather_pd(_mm256_setzero_pd(), previous.phone.data(), parent, allow, 8);
            if constexpr (LazyScale) {
                stay = _mm256_mul_pd(stay, prior_scale);
                same_blank = _mm256_mul_pd(same_blank, prior_scale);
                parent_blank = _mm256_mul_pd(parent_blank, prior_scale);
                parent_phone = _mm256_mul_pd(parent_phone, prior_scale);
            }
            const auto new_blank = _mm256_mul_pd(_mm256_add_pd(stay, same_blank), blank_loss);
            const auto new_phone = _mm256_mul_pd(_mm256_add_pd(_mm256_add_pd(stay, parent_blank), parent_phone),
                                                  _mm256_i32gather_pd(emits.data(), token, 8));
            _mm256_storeu_pd(next.blank.data() + i, new_blank);
            _mm256_storeu_pd(next.phone.data() + i, new_phone);
            // Clean probabilities are nonnegative. The maximum has no
            // rounding dependency on the order of these comparisons.
            largest_lanes = _mm256_max_pd(largest_lanes, _mm256_max_pd(new_blank, new_phone));
        }
        alignas(32) std::array<double, 4> lanes;
        _mm256_store_pd(lanes.data(), largest_lanes);
        for (const auto lane : lanes) largest = std::max(largest, lane);
        return i;
    }

    __attribute__((target("avx2,no-fma")))
    static std::size_t rescale_simd(Row& row, double inverse, std::size_t count) noexcept {
        const auto scale = _mm256_set1_pd(inverse);
        std::size_t i = 0;
        for (; i + 4 <= count; i += 4) {
            _mm256_storeu_pd(row.blank.data() + i, _mm256_mul_pd(_mm256_loadu_pd(row.blank.data() + i), scale));
            _mm256_storeu_pd(row.phone.data() + i, _mm256_mul_pd(_mm256_loadu_pd(row.phone.data() + i), scale));
        }
        return i;
    }
#endif

    const Layout& layout_;
    std::array<Row, 2> rows_{};
    std::size_t current_ = 0, consumed_ = 0;
    std::uint64_t origin_ = 0;
    double log_scale_ = 0, background_ = 0;
    bool scalar_only_ = false;
};

}  // namespace joint

#if defined(TELE_FORWARD_AVX2)
#undef TELE_FORWARD_AVX2
#endif
