#pragma once

#include "../discriminative/ctc_keyword.hpp"

#include <map>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define TELE_KEYWORD_AVX2 1
#endif

namespace tele_ctc_keyword {

// The vocabulary exposes the exact phone sequence for every original
// keyword. Replaying its insertion order recovers the private graph edge
// indices without changing Graph or reading its object representation.
class PackedLayout {
public:
    template <class Phones>
    PackedLayout(const Graph& graph, Phones phones) : graph_(graph) {
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> edges;
        std::uint32_t next = 1;
        for (std::size_t term = 0; term < graph.size(); ++term) {
            std::uint32_t parent = 0;
            for (const int token : phones(term)) {
                if (token <= 0 || token >= int(alphabet)) throw std::invalid_argument("invalid packed keyword symbol");
                const auto found = edges.emplace(std::make_pair(parent, std::uint32_t(token)), next);
                const auto node = found.first->second;
                if (found.second) {
                    if (node >= graph.nodes()) throw std::invalid_argument("packed keyword node count differs");
                    parents_[node] = parent;
                    symbols_[node] = static_cast<std::uint32_t>(token);
                    allow_[node] = parent && symbols_[parent] != symbols_[node] ? ~std::uint32_t(0) : 0;
                    ++next;
                }
                parent = node;
            }
            if (parent != graph.keyword(static_cast<std::uint16_t>(term)).node) {
                throw std::invalid_argument("packed keyword terminal differs");
            }
        }
        if (next != graph.nodes()) throw std::invalid_argument("packed keyword graph differs");
#ifdef TELE_KEYWORD_AVX2
        vector_ = __builtin_cpu_supports("avx2");
#endif
    }

    const Graph& graph() const noexcept { return graph_; }
    bool uses_avx2() const noexcept { return vector_; }

private:
    friend class PackedStream;
    const Graph& graph_;
    alignas(32) std::array<std::uint32_t, max_nodes> parents_{};
    alignas(32) std::array<std::uint32_t, max_nodes> symbols_{};
    alignas(32) std::array<std::uint32_t, max_nodes> allow_{};
    bool vector_ = false;
};

class PackedStream {
public:
    explicit PackedStream(const PackedLayout& layout) noexcept : layout_(layout) { reset(); }

    std::uint32_t frames() const noexcept { return frames_; }

    void reset() noexcept {
        for (const auto row : {std::size_t(0), blank_offset}) {
            std::fill_n(cost_.begin() + row, layout_.graph().nodes(), no_score);
            std::fill_n(worst_.begin() + row, layout_.graph().nodes(), 0.f);
            std::fill_n(begin_.begin() + row, layout_.graph().nodes(), 0);
            std::fill_n(held_.begin() + row, layout_.graph().nodes(), 0);
        }
        frames_ = 0;
    }

    template <class Observe>
    bool push(const Emissions& scores, Observe&& observe) noexcept {
        if (frames_ == std::numeric_limits<std::uint32_t>::max()) return false;
        float peak = -no_score;
        for (const auto score : scores) {
            if (std::isnan(score) || score == no_score) return false;
            peak = std::max(peak, score);
        }
        if (!std::isfinite(peak)) return false;
        Emissions losses;
        for (std::size_t i = 0; i < losses.size(); ++i) losses[i] = peak - scores[i];

        std::size_t tail = layout_.graph().nodes();
#ifdef TELE_KEYWORD_AVX2
        if (layout_.vector_) tail = vector_update(losses, tail);
#endif
        while (tail > 1) update_one(--tail, losses);
        ++frames_;
        for (std::size_t i = 0; i < layout_.graph().size(); ++i) {
            const auto& word = layout_.graph().keyword(static_cast<std::uint16_t>(i));
            const auto at = word.node;
            if (!std::isfinite(cost_[at])) continue;
            if (frames_ - begin_[at] > 9.f / word.inverse_length) continue;
            const float score = (cost_[at] + .45f * worst_[at]) * word.inverse_length + word.length_penalty;
            observe(word.role, Match{static_cast<std::uint16_t>(i), score, begin_[at], frames_});
        }
        return true;
    }

private:
    static constexpr std::size_t blank_offset = max_nodes;
    static constexpr std::uint32_t blank_limit = 8;
    static constexpr std::uint32_t phone_limit = 9;
    struct Token {
        float cost = no_score;
        float worst = 0;
        std::uint32_t begin = 0;
        std::uint32_t held = 0;
    };

    Token token(std::size_t i) const noexcept { return {cost_[i], worst_[i], begin_[i], held_[i]}; }

    void store(std::size_t i, const Token& value) noexcept {
        cost_[i] = value.cost;
        worst_[i] = value.worst;
        begin_[i] = value.begin;
        held_[i] = value.held;
    }

    static Token add(Token value, float loss, bool entering_phone) noexcept {
        value.cost += loss;
        if (entering_phone) value.worst = std::max(value.worst, loss);
        ++value.held;
        return value;
    }

    static Token enter(Token value, float loss, bool entering_phone) noexcept {
        value.held = 0;
        return add(value, loss, entering_phone);
    }

    void update_one(std::size_t i, const Emissions& losses) noexcept {
        const auto old = token(i);
        const auto old_blank = token(blank_offset + i);
        Token blank;
        if (old_blank.held < blank_limit) blank = add(old_blank, losses[0], false);
        const auto from_phone = enter(old, losses[0], false);
        if (from_phone.cost < blank.cost) blank = from_phone;

        const float loss = losses[layout_.symbols_[i]];
        Token phone;
        if (old.held < phone_limit) phone = add(old, loss, false);
        const auto parent = layout_.parents_[i];
        if (parent) {
            const auto from_blank = enter(token(blank_offset + parent), loss, true);
            if (from_blank.cost < phone.cost) phone = from_blank;
            if (layout_.allow_[i]) {
                const auto from_parent = enter(token(parent), loss, true);
                if (from_parent.cost < phone.cost) phone = from_parent;
            }
        } else if (loss <= phone.cost) {
            phone = Token{loss, loss, frames_, 1};
        }
        store(i, phone);
        store(blank_offset + i, blank);
    }

#ifdef TELE_KEYWORD_AVX2
    // Eight child prefixes are independent while reading the previous
    // frame. Work in descending blocks and make every gather before stores.
    // The order of strict comparisons is the scalar tie-break order.
    __attribute__((target("avx2,no-fma")))
    std::size_t vector_update(const Emissions& losses, std::size_t end) noexcept {
        const auto zero_i = _mm256_setzero_si256();
        const auto one = _mm256_set1_epi32(1);
        const auto blank_address = _mm256_set1_epi32(static_cast<int>(blank_offset));
        const auto frame = _mm256_set1_epi32(static_cast<int>(frames_));
        const auto zero = _mm256_setzero_ps();
        const auto inf = _mm256_set1_ps(no_score);
        const auto blank_loss = _mm256_set1_ps(losses[0]);
        const auto repeat = _mm256_set1_epi32(phone_limit);
        const auto survive = _mm256_set1_epi32(blank_limit);

        while (end > 8) {
            end -= 8;
            const auto b = blank_offset + end;
            const auto parent = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(layout_.parents_.data() + end));
            const auto symbols = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(layout_.symbols_.data() + end));
            const auto allowed = _mm256_castsi256_ps(_mm256_loadu_si256(
                reinterpret_cast<const __m256i_u*>(layout_.allow_.data() + end)));
            const auto loss = _mm256_i32gather_ps(losses.data(), symbols, 4);

            const auto previous_phone = _mm256_loadu_ps(cost_.data() + end);
            const auto previous_blank = _mm256_loadu_ps(cost_.data() + b);
            const auto old_held_phone = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(held_.data() + end));
            const auto old_held_blank = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(held_.data() + b));
            const auto keep_phone = _mm256_cmpgt_epi32(repeat, old_held_phone);
            const auto keep_blank = _mm256_cmpgt_epi32(survive, old_held_blank);
            const auto old_begin_phone = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(begin_.data() + end));
            const auto old_begin_blank = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(begin_.data() + b));
            const auto old_worst_phone = _mm256_loadu_ps(worst_.data() + end);
            const auto old_worst_blank = _mm256_loadu_ps(worst_.data() + b);

            auto bc = _mm256_blendv_ps(inf, _mm256_add_ps(previous_blank, blank_loss),
                                       _mm256_castsi256_ps(keep_blank));
            auto bw = _mm256_and_ps(old_worst_blank, _mm256_castsi256_ps(keep_blank));
            auto bi = _mm256_and_si256(old_begin_blank, keep_blank);
            auto bh = _mm256_and_si256(_mm256_add_epi32(old_held_blank, one), keep_blank);
            const auto blank_enter = _mm256_add_ps(previous_phone, blank_loss);
            const auto blank_changed = _mm256_cmp_ps(blank_enter, bc, _CMP_LT_OQ);
            bc = _mm256_blendv_ps(bc, blank_enter, blank_changed);
            bw = _mm256_blendv_ps(bw, old_worst_phone, blank_changed);
            bi = _mm256_blendv_epi8(bi, old_begin_phone, _mm256_castps_si256(blank_changed));
            bh = _mm256_blendv_epi8(bh, one, _mm256_castps_si256(blank_changed));

            auto pc = _mm256_blendv_ps(inf, _mm256_add_ps(previous_phone, loss),
                                       _mm256_castsi256_ps(keep_phone));
            auto pw = _mm256_and_ps(old_worst_phone, _mm256_castsi256_ps(keep_phone));
            auto pi = _mm256_and_si256(old_begin_phone, keep_phone);
            auto ph = _mm256_and_si256(_mm256_add_epi32(old_held_phone, one), keep_phone);
            const auto parent_b = _mm256_add_epi32(parent, blank_address);
            const auto via_blank = _mm256_add_ps(_mm256_i32gather_ps(cost_.data(), parent_b, 4), loss);
            const auto changed_blank = _mm256_cmp_ps(via_blank, pc, _CMP_LT_OQ);
            pc = _mm256_blendv_ps(pc, via_blank, changed_blank);
            const auto via_phone = _mm256_add_ps(_mm256_i32gather_ps(cost_.data(), parent, 4), loss);
            const auto changed_phone = _mm256_and_ps(allowed, _mm256_cmp_ps(via_phone, pc, _CMP_LT_OQ));
            pc = _mm256_blendv_ps(pc, via_phone, changed_phone);

            const auto changed = _mm256_or_ps(changed_blank, changed_phone);
            if (_mm256_movemask_ps(changed)) {
                const auto parent_state = _mm256_blendv_epi8(parent_b, parent, _mm256_castps_si256(changed_phone));
                const auto prior_worst = _mm256_mask_i32gather_ps(zero, worst_.data(), parent_state, changed, 4);
                const auto prior_begin = _mm256_mask_i32gather_epi32(zero_i,
                    reinterpret_cast<const int*>(begin_.data()), parent_state, _mm256_castps_si256(changed), 4);
                pw = _mm256_blendv_ps(pw, _mm256_max_ps(loss, prior_worst), changed);
                pi = _mm256_blendv_epi8(pi, prior_begin, _mm256_castps_si256(changed));
                ph = _mm256_blendv_epi8(ph, one, _mm256_castps_si256(changed));
            }
            const auto root = _mm256_castsi256_ps(_mm256_cmpeq_epi32(parent, zero_i));
            const auto restarted = _mm256_and_ps(root, _mm256_cmp_ps(loss, pc, _CMP_LE_OQ));
            pc = _mm256_blendv_ps(pc, loss, restarted);
            pw = _mm256_blendv_ps(pw, loss, restarted);
            pi = _mm256_blendv_epi8(pi, frame, _mm256_castps_si256(restarted));
            ph = _mm256_blendv_epi8(ph, one, _mm256_castps_si256(restarted));

            _mm256_storeu_ps(cost_.data() + b, bc);
            _mm256_storeu_ps(worst_.data() + b, bw);
            _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(begin_.data() + b), bi);
            _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(held_.data() + b), bh);
            _mm256_storeu_ps(cost_.data() + end, pc);
            _mm256_storeu_ps(worst_.data() + end, pw);
            _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(begin_.data() + end), pi);
            _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(held_.data() + end), ph);
        }
        return end;
    }
#endif

    const PackedLayout& layout_;
    std::uint32_t frames_ = 0;
    alignas(32) std::array<float, 2 * max_nodes> cost_, worst_;
    alignas(32) std::array<std::uint32_t, 2 * max_nodes> begin_, held_;
};

}  // namespace tele_ctc_keyword

#ifdef TELE_KEYWORD_AVX2
#undef TELE_KEYWORD_AVX2
#endif
