#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace tele_ctc_keyword {

inline constexpr size_t alphabet = 32;
inline constexpr size_t max_nodes = 2048;
inline constexpr size_t max_keywords = 256;
inline constexpr uint16_t no_keyword = std::numeric_limits<uint16_t>::max();
inline constexpr float no_score = std::numeric_limits<float>::infinity();
using Emissions = std::array<float, alphabet>;

struct Match {
    uint16_t id = no_keyword;
    float cost = no_score;
    uint32_t begin = 0;
    uint32_t end = 0;  // exclusive

    explicit operator bool() const noexcept { return id != no_keyword; }
};

class Graph {
public:
    struct Keyword {
        std::string text;
        uint16_t node;
        uint8_t role;
        float inverse_length;
        float length_penalty;
    };

    Graph() { nodes_.push_back({0, 0}); }

    void add(std::string text, uint8_t role, const std::vector<int>& phones, float extra_penalty = 0) {
        if (text.empty() || keywords_.size() >= max_keywords || phones.empty() || phones.size() > 48 ||
            !std::isfinite(extra_penalty) || extra_penalty < 0 ||
            std::any_of(phones.begin(), phones.end(), [](int symbol) { return symbol <= 0 || symbol >= int(alphabet); })) {
            throw std::invalid_argument("invalid CTC keyword");
        }
        const size_t original_nodes = nodes_.size();
        try {
            uint16_t last = 0;
            for (int phone : phones) last = intern(last, uint8_t(phone));
            const float penalty = phones.size() == 1 ? .70f : .20f / std::sqrt(float(phones.size()));
            keywords_.push_back({std::move(text), last, role, 1.f / phones.size(), penalty + extra_penalty});
        } catch (...) {
            nodes_.resize(original_nodes);
            throw;
        }
    }

    size_t nodes() const noexcept { return nodes_.size(); }
    size_t size() const noexcept { return keywords_.size(); }
    const Keyword& keyword(uint16_t id) const { return keywords_.at(id); }

private:
    friend class Stream;
    struct Node { uint16_t parent; uint8_t symbol; };

    uint16_t intern(uint16_t parent, uint8_t symbol) {
        for (size_t i = parent + 1; i < nodes_.size(); ++i) {
            if (nodes_[i].parent == parent && nodes_[i].symbol == symbol) return uint16_t(i);
        }
        if (nodes_.size() == max_nodes) throw std::length_error("too many CTC keyword states");
        nodes_.push_back({parent, symbol});
        return uint16_t(nodes_.size() - 1);
    }

    std::vector<Node> nodes_;
    std::vector<Keyword> keywords_;
};

class Stream {
public:
    explicit Stream(const Graph& graph) noexcept : graph_(graph) {}

    uint32_t frames() const noexcept { return frames_; }

    template <typename Observe>
    bool push(const Emissions& log_probabilities, Observe&& observe) noexcept {
        if (frames_ == std::numeric_limits<uint32_t>::max()) return false;
        float peak = -no_score;
        for (float log_probability : log_probabilities) {
            if (std::isnan(log_probability) || log_probability == no_score) return false;
            peak = std::max(peak, log_probability);
        }
        if (!std::isfinite(peak)) return false;
        Emissions losses;
        for (size_t i = 0; i < losses.size(); ++i) losses[i] = peak - log_probabilities[i];
        const float blank_loss = losses[0];

        // Each trie prefix has a token ending in a phone and one ending in blank.
        // Reverse order preserves the previous frame of all parent prefixes.
        for (size_t i = graph_.nodes_.size(); i-- > 1;) {
            const auto node = graph_.nodes_[i];
            auto& tokens = tokens_[i];

            Token blank;
            if (tokens.blank.held < blank_limit) blank = with_loss(tokens.blank, blank_loss, false);
            const Token from_phone = enter(tokens.phone, blank_loss, false);
            if (from_phone.cost < blank.cost) blank = from_phone;

            const float loss = losses[node.symbol];
            Token phone;
            if (tokens.phone.held < repeat_limit) phone = with_loss(tokens.phone, loss, false);
            if (node.parent) {
                const auto& parent = tokens_[node.parent];
                const Token from_blank = enter(parent.blank, loss, true);
                if (from_blank.cost < phone.cost) phone = from_blank;
                if (node.symbol != graph_.nodes_[node.parent].symbol) {
                    const Token from_parent_phone = enter(parent.phone, loss, true);
                    if (from_parent_phone.cost < phone.cost) phone = from_parent_phone;
                }
            } else {
                const Token start{loss, loss, frames_, 1};
                if (start.cost <= phone.cost) phone = start;
            }
            tokens = {phone, blank};
        }
        ++frames_;
        for (size_t i = 0; i < graph_.keywords_.size(); ++i) {
            const auto& keyword = graph_.keywords_[i];
            const auto& token = tokens_[keyword.node].phone;
            if (!std::isfinite(token.cost)) continue;
            const auto duration = frames_ - token.begin;
            if (duration > 9.f / keyword.inverse_length) continue;
            const float score = (token.cost + .45f * token.worst) * keyword.inverse_length + keyword.length_penalty;
            observe(keyword.role, Match{uint16_t(i), score, token.begin, frames_});
        }
        return true;
    }

    void reset() noexcept {
        std::fill_n(tokens_.begin(), graph_.nodes_.size(), States{});
        frames_ = 0;
    }

private:
    static constexpr uint8_t blank_limit = 8;
    static constexpr uint8_t repeat_limit = 9;
    struct Token {
        float cost = no_score;
        float worst = 0;
        uint32_t begin = 0;
        uint8_t held = 0;
    };
    struct States { Token phone, blank; };

    static Token with_loss(Token token, float cost, bool new_phone) noexcept {
        token.cost += cost;
        if (new_phone) token.worst = std::max(token.worst, cost);
        ++token.held;
        return token;
    }

    static Token enter(Token token, float cost, bool new_phone) noexcept {
        token.held = 0;
        return with_loss(token, cost, new_phone);
    }

    const Graph& graph_;
    std::array<States, max_nodes> tokens_{};
    uint32_t frames_ = 0;
};

} // namespace tele_ctc_keyword
