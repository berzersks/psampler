#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace e16_context {

enum class Vote { None, Human, Postal, Automation, AcousticMachine };
enum class Kind { None, Postal, Automation };
enum class State { Unknown, Human, Machine };
enum class Source { None, HumanVote, LexicalCorroboration, SignatureCorroboration, Cadence, Conflict };

struct Decision {
    State state = State::Unknown;
    Source source = Source::None;
    std::uint64_t frame = 0;
    float acoustic_score = 0;
};

struct Input {
    // Native proposal once, at the packet where it was published.
    Vote vote = Vote::None;
    float acoustic_score = 0;
    // Native expression, if this packet received a new hit. Never pass reference text.
    Kind lexical = Kind::None;
    bool double_signature = false;
    bool cadence = false;
};

class Gate {
public:
    // The 800 ms window reuses the historical context-pair horizon as a provisional
    // protocol constant. It applies on both sides of a candidate's publication.
    static constexpr std::uint64_t window_frames = 40;

    bool push(std::uint64_t frame, const Input& packet) noexcept {
        if (frame <= previous_frame_) return false;
        previous_frame_ = frame;
        if (packet.lexical != Kind::None) {
            lexical_[packet.lexical == Kind::Postal ? 0U : 1U] = frame;
        }
        if (packet.double_signature) signature_ = frame;

        if (packet.vote == Vote::Human) human_ = true;
        if (is_machine(packet.vote)) {
            proposal_ = {packet.vote, frame, packet.acoustic_score};
        }
        if (proposal_.frame && !recent(frame, proposal_.frame)) proposal_ = {};

        if (packet.cadence && !machine_) {
            machine_ = true;
            machine_source_ = Source::Cadence;
        } else if (!machine_ && proposal_.frame) {
            if (recent(frame, signature_)) {
                remember_machine(Source::SignatureCorroboration);
            } else if ((proposal_.vote != Vote::Automation && recent(frame, lexical_[0]))
                    || (proposal_.vote != Vote::Postal && recent(frame, lexical_[1]))) {
                remember_machine(Source::LexicalCorroboration);
            }
        }

        Decision next;
        if (human_ && machine_) next = {State::Unknown, Source::Conflict, frame, 0};
        else if (human_) next = {State::Human, Source::HumanVote, frame, packet.acoustic_score};
        else if (machine_) next = {State::Machine, machine_source_, frame, machine_score_};
        if (next.state == result_.state && next.source == result_.source) return false;
        result_ = next;
        return true;
    }

    const Decision& result() const noexcept { return result_; }

private:
    struct Pending {
        Vote vote = Vote::None;
        std::uint64_t frame = 0;
        float score = 0;
    };

    static bool recent(std::uint64_t now, std::uint64_t stamp) noexcept {
        return stamp && now - stamp <= window_frames;
    }

    static bool is_machine(Vote vote) noexcept {
        return vote == Vote::Postal || vote == Vote::Automation || vote == Vote::AcousticMachine;
    }

    void remember_machine(Source source) noexcept {
        machine_ = true;
        machine_source_ = source;
        machine_score_ = proposal_.score;
    }

    Pending proposal_{};
    Decision result_{};
    std::array<std::uint64_t, 2> lexical_{};
    std::uint64_t signature_ = 0;
    std::uint64_t previous_frame_ = 0;
    Source machine_source_ = Source::None;
    float machine_score_ = 0;
    bool human_ = false;
    bool machine_ = false;
};

namespace detail {

inline bool word_char(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9') || c >= 128;
}

inline char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : c; }

inline bool same(std::string_view word, std::string_view canonical) noexcept {
    if (word.size() != canonical.size()) return false;
    for (std::size_t i = 0; i < word.size(); ++i) {
        if (lower(word[i]) != canonical[i]) return false;
    }
    return true;
}

template <std::size_t N>
inline bool one_of(std::string_view word, const std::array<std::string_view, N>& alternatives) noexcept {
    for (auto alternative : alternatives) if (same(word, alternative)) return true;
    return false;
}

} // namespace detail

// Narrow phrase-level corroboration from the decoded catalog, not from its
// guessed word fragments. This shares parts of the acoustic frontend.
inline Kind qualify(std::string_view recognized) noexcept {
    using namespace std::literals;
    using detail::one_of;
    if (recognized.empty() || recognized.size() > 160 || recognized.find('?') != std::string_view::npos)
        return Kind::None;
    static constexpr std::array postal_verbs{"deixe"sv, "grave"sv, "registre"sv};
    static constexpr std::array postal_objects{"recado"sv, "recados"sv, "mensagem"sv, "mensagens"sv};
    static constexpr std::array menu_verbs{"digite"sv, "tecle"sv, "disque"sv, "pressione"sv, "selecione"sv, "escolha"sv};
    static constexpr std::array menu_choices{"opção"sv, "opcao"sv, "ramal"sv, "zero"sv, "um"sv, "dois"sv,
                                             "três"sv, "tres"sv, "quatro"sv, "cinco"sv, "seis"sv,
                                             "sete"sv, "oito"sv, "nove"sv};
    static constexpr std::array negations{"não"sv, "nao"sv, "nunca"sv};

    unsigned postal_limit = 0, menu_limit = 0, ordinal = 0;
    bool negative = false;
    bool postal = false, menu = false;
    for (std::size_t start = 0; start < recognized.size();) {
        if (!detail::word_char(recognized[start])) { ++start; continue; }
        auto end = start + 1;
        while (end < recognized.size() && detail::word_char(recognized[end])) ++end;
        const auto word = recognized.substr(start, end - start);
        start = end;
        ++ordinal;
        postal |= ordinal <= postal_limit && one_of(word, postal_objects);
        const bool digit = word.size() == 1 && word[0] >= '0' && word[0] <= '9';
        menu |= ordinal <= menu_limit && (digit || one_of(word, menu_choices));
        if (!negative && one_of(word, postal_verbs)) postal_limit = ordinal + 6;
        if (!negative && one_of(word, menu_verbs)) menu_limit = ordinal + 6;
        negative = one_of(word, negations);
    }
    if (postal == menu) return Kind::None;
    return postal ? Kind::Postal : Kind::Automation;
}

static_assert(sizeof(Gate) <= 128, "expect bounded per-call state");

} // namespace e16_context
