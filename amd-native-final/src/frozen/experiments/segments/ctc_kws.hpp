#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ctc_kws {

inline constexpr std::size_t symbols = 32;
inline constexpr std::uint16_t none = std::numeric_limits<std::uint16_t>::max();
inline constexpr float missing = -std::numeric_limits<float>::infinity();

template<std::size_t Nodes = 1536>
class Trie {
    static_assert(Nodes > 1 && Nodes < none);

public:
    static constexpr std::size_t capacity = Nodes;

    struct Node {
        std::uint16_t parent = none;
        std::uint16_t first_child = none;
        std::uint16_t next_sibling = none;
        std::uint16_t phrase = none;
        std::uint16_t aliases = 0;
        std::uint8_t token = 0;
        std::uint8_t depth = 0;
    };

    struct Phrase {
        std::string text;
        std::uint16_t node;
    };

    Trie() : nodes_(1) {}

    std::uint16_t add(std::string text, const int* phones, std::size_t count) {
        if (!phones || !count || count > 150 || phrases_.size() >= none || text.empty()) {
            throw std::invalid_argument("invalid closed-vocabulary phrase");
        }
        if (std::any_of(phones, phones + count, [](int p) { return p < 1 || p >= int(symbols); })) {
            throw std::invalid_argument("token outside the CTC phone alphabet");
        }
        std::uint16_t at = 0;
        for (std::size_t k = 0; k < count; ++k) {
            auto child = nodes_[at].first_child;
            while (child != none && nodes_[child].token != phones[k]) {
                child = nodes_[child].next_sibling;
            }
            if (child == none) {
                if (nodes_.size() == Nodes) {
                    throw std::length_error("CTC trie capacity exhausted");
                }
                child = static_cast<std::uint16_t>(nodes_.size());
                Node node;
                node.parent = at;
                node.next_sibling = nodes_[at].first_child;
                node.token = static_cast<std::uint8_t>(phones[k]);
                node.depth = static_cast<std::uint8_t>(k + 1);
                nodes_.push_back(node);
                nodes_[at].first_child = child;
            }
            at = child;
        }
        const auto id = static_cast<std::uint16_t>(phrases_.size());
        phrases_.push_back({std::move(text), at});
        if (!nodes_[at].aliases++) {
            nodes_[at].phrase = id;
        }
        return id;
    }

    std::size_t nodes() const noexcept { return nodes_.size(); }
    std::size_t phrases() const noexcept { return phrases_.size(); }
    const Node& node(std::uint16_t id) const noexcept { return nodes_[id]; }
    const Phrase& phrase(std::uint16_t id) const noexcept { return phrases_[id]; }

private:
    std::vector<Node> nodes_;
    std::vector<Phrase> phrases_;
};

enum class Mode { isolated, continuous };

struct Settings {
    Mode mode = Mode::isolated;
    std::uint16_t minimum_frames = 5;
    std::uint16_t maximum_frames = 400;
    std::uint16_t hold_frames = 3;
    std::uint16_t reset_frames = 8;
    float background = -.55f;        // log-ratio per phone against free Viterbi.
    float margin = .05f;
    float posterior = .52f;
    float temperature = .12f;
    float blank_logp = -.357f;       // approximately log(.70).
    float forward_weight = 0.f;     // Isolated window only.
    bool allow_blank_end = false;
};

struct Hit {
    std::uint16_t phrase = none;
    std::uint16_t node = none;
    std::string_view text;
    std::uint64_t begin = 0;       // First nonblank frame, zero based.
    std::uint64_t end = 0;         // Frame immediately after the last nonblank.
    std::uint64_t ready = 0;       // Number of frames received at publication.
    float score = missing;         // Mean relative Viterbi log-likelihood per phone.
    float competing = missing;     // Best rival phrase or the configured background.
    float margin = missing;
    float posterior = 0;           // Normalized over terminal logits and the null.
    float log_mass = missing;      // Raw CTC prefix mass, exact in unpruned isolated mode.

    explicit operator bool() const noexcept { return phrase != none; }
};

namespace detail {

inline float log_add(float first, float second) noexcept {
    const auto high = std::max(first, second);
    const auto low = std::min(first, second);
    if (low == missing) return high;
    return high + std::log1p(std::exp(low - high));
}

struct Path {
    float mass = missing;
    float relative = missing;
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
};

struct Prefix {
    std::uint16_t node = none;
    Path blank;
    Path phone;
    float priority = missing;
};

inline void merge(Path& out, const Path& in, float logp, float best_frame,
                  std::uint64_t frame, bool emit, bool first) noexcept {
    if (in.mass == missing || logp == missing) return;
    out.mass = log_add(out.mass, in.mass + logp);
    const auto value = in.relative + (logp - best_frame);
    if (value > out.relative) {
        out.relative = value;
        out.begin = first ? frame : in.begin;
        out.end = emit ? frame + 1 : in.end;
    }
}

} // namespace detail

template<std::size_t Nodes = 1536, std::size_t Beam = 64>
class Decoder {
    static_assert(Beam > 0 && Beam < none);

public:
    explicit Decoder(const Trie<Nodes>& trie, Settings settings = {}) noexcept
        : trie_(trie), settings_(settings) {
        reset();
    }

    void reset() noexcept {
        frame_ = 0;
        last_end_ = 0;
        quiet_ = 0;
        blank_ = 0;
        clear_segment();
    }

    Hit push(const float* logp, std::size_t count, bool speech = true) noexcept {
        if (!logp || count != symbols || !settings_.maximum_frames) return {};
        const auto best_frame = *std::max_element(logp, logp + count);
        if (!std::isfinite(best_frame)) return {};

        if (speech && (!engaged_ ||
            (settings_.mode == Mode::isolated && quiet_ >= settings_.reset_frames))) {
            clear_segment();
            engaged_ = true;
        }
        quiet_ = speech ? 0 : saturating_increment(quiet_);
        blank_ = logp[0] >= settings_.blank_logp ? saturating_increment(blank_) : 0;
        if (!engaged_) {
            ++frame_;
            return {};
        }

        step(logp, best_frame, speech);
        background_path_ += best_frame;
        ++frame_;
        candidate_ = terminal();
        const bool accepts_blank = settings_.allow_blank_end || settings_.mode == Mode::continuous;
        const bool quiet_end = quiet_ >= settings_.hold_frames ||
                               (accepts_blank && blank_ >= settings_.hold_frames);
        if (!candidate_ || !quiet_end || candidate_.end + settings_.hold_frames > frame_ ||
            candidate_.margin < settings_.margin || candidate_.posterior < settings_.posterior ||
            (settings_.mode == Mode::isolated && emitted_) ||
            (last_end_ && candidate_.begin < last_end_)) {
            return {};
        }
        emitted_ = true;
        last_end_ = candidate_.end;
        auto accepted = candidate_;
        accepted.ready = frame_;
        if (settings_.mode == Mode::continuous) {
            active_count_ = 0;
        }
        return accepted;
    }

    Hit push(const std::array<float, symbols>& logp, bool speech = true) noexcept {
        return push(logp.data(), logp.size(), speech);
    }

    const Hit& candidate() const noexcept { return candidate_; }
    std::uint64_t frames() const noexcept { return frame_; }

private:
    const Trie<Nodes>& trie_;
    Settings settings_;
    using Prefix = detail::Prefix;
    using Path = detail::Path;
    std::array<Prefix, Beam> active_{};
    std::array<Prefix, Beam> next_{};
    std::array<std::uint16_t, Nodes> slots_{};
    std::size_t active_count_ = 0;
    std::size_t next_count_ = 0;
    Path root_;
    Hit candidate_;
    float background_path_ = 0;
    std::uint64_t frame_ = 0;
    std::uint64_t last_end_ = 0;
    std::uint16_t quiet_ = 0;
    std::uint16_t blank_ = 0;
    bool engaged_ = false;
    bool emitted_ = false;

    static std::uint16_t saturating_increment(std::uint16_t n) noexcept {
        return n == none ? n : static_cast<std::uint16_t>(n + 1);
    }

    void clear_segment() noexcept {
        engaged_ = false;
        emitted_ = false;
        candidate_ = {};
        active_count_ = 0;
        background_path_ = 0;
        root_ = {0, 0, 0, 0};
    }

    static bool stronger(const Prefix& a, const Prefix& b) noexcept {
        return a.priority == b.priority ? a.node < b.node : a.priority > b.priority;
    }

    void keep(Prefix state) noexcept {
        if (state.blank.mass == missing && state.phone.mass == missing) return;
        const auto density = [&](const Path& path) {
            // Avoid replacing all long prefixes with cheap restarts.
            return path.relative / std::max(1, int(trie_.node(state.node).depth));
        };
        state.priority = std::max(density(state.blank), density(state.phone));
        if (next_count_ < Beam) {
            next_[next_count_++] = state;
            std::push_heap(next_.begin(), next_.begin() + next_count_, stronger);
        } else if (stronger(state, next_.front())) {
            std::pop_heap(next_.begin(), next_.end(), stronger);
            next_.back() = state;
            std::push_heap(next_.begin(), next_.end(), stronger);
        }
    }

    void update(std::uint16_t id, const float* logp, float best_frame,
                bool allow_start) noexcept {
        Prefix result;
        result.node = id;
        const auto& node = trie_.node(id);
        const auto transfer = [&](Path& out, const Path& in, float value, bool emit, bool first) {
            if (!first && frame_ - in.begin >= settings_.maximum_frames) return;
            detail::merge(out,in,value,best_frame,frame_,emit,first);
        };
        if (slots_[id] != none) {
            const auto& old = active_[slots_[id]];
            transfer(result.blank,old.blank,logp[0],false,false);
            transfer(result.blank,old.phone,logp[0],false,false);
            transfer(result.phone,old.phone,logp[node.token],true,false);
        }
        const auto parent = node.parent;
        if (parent == 0) {
            if (allow_start) {
                transfer(result.phone,root_,logp[node.token],true,true);
            }
        } else if (slots_[parent] != none) {
            const auto& prior = active_[slots_[parent]];
            transfer(result.phone,prior.blank,logp[node.token],true,false);
            if (trie_.node(parent).token != node.token) {
                transfer(result.phone,prior.phone,logp[node.token],true,false);
            }
        }
        keep(result);
    }

    void step(const float* logp, float best_frame, bool speech) noexcept {
        std::fill_n(slots_.begin(), trie_.nodes(), none);
        for (std::size_t i = 0; i < active_count_; ++i) {
            slots_[active_[i].node] = static_cast<std::uint16_t>(i);
        }
        next_count_ = 0;
        const bool allow_start = settings_.mode == Mode::isolated || speech;
        for (std::size_t i = 0; i < active_count_; ++i) {
            const auto id = active_[i].node;
            update(id, logp, best_frame, allow_start);
            if (logp[0] >= settings_.blank_logp && !speech) continue;
            for (auto child = trie_.node(id).first_child; child != none;
                 child = trie_.node(child).next_sibling) {
                if (slots_[child] == none) update(child, logp, best_frame, allow_start);
            }
        }
        if (allow_start) {
            for (auto child = trie_.node(0).first_child; child != none;
                 child = trie_.node(child).next_sibling) {
                if (slots_[child] == none) update(child, logp, best_frame, true);
            }
        }
        if (settings_.mode == Mode::isolated) {
            root_.mass += logp[0];
            root_.relative += logp[0] - best_frame;
        }
        active_.swap(next_);
        active_count_ = next_count_;
    }

    Hit terminal() const noexcept {
        Hit best;
        float next = settings_.background;
        float log_denominator = settings_.background / std::max(.01f, settings_.temperature);
        for (std::size_t i = 0; i < active_count_; ++i) {
            const auto& state = active_[i];
            const auto& node = trie_.node(state.node);
            if (node.phrase == none) continue;
            const auto& winner = state.blank.relative >= state.phone.relative ? state.blank : state.phone;
            if (!std::isfinite(winner.relative) ||
                winner.end - winner.begin < settings_.minimum_frames ||
                (last_end_ && winner.begin < last_end_)) {
                continue;
            }
            const auto mass = detail::log_add(state.blank.mass, state.phone.mass);
            const auto weight = settings_.mode == Mode::isolated
                ? std::clamp(settings_.forward_weight,0.f,1.f) : 0.f;
            const auto score = (winner.relative + weight *
                ((mass - background_path_) - winner.relative)) / node.depth;
            const auto logit = score / std::max(.01f, settings_.temperature);
            for (std::size_t alias = 0; alias < node.aliases; ++alias) {
                log_denominator = detail::log_add(log_denominator, logit);
            }
            if (!best || score > best.score || (score == best.score && node.phrase < best.phrase)) {
                next = std::max(next, best.score);
                best = {node.phrase, state.node, trie_.phrase(node.phrase).text, winner.begin,
                        winner.end, 0, score, missing, missing, 0, mass};
            } else {
                next = std::max(next, score);
            }
            if (node.aliases > 1) next = std::max(next, score);
        }
        if (best) {
            best.competing = next;
            best.margin = best.score - next;
            best.posterior = std::exp(best.score / std::max(.01f, settings_.temperature) -
                                      log_denominator);
        }
        return best;
    }
};

} // namespace ctc_kws
