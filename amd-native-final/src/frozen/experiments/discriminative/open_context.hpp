#pragma once

#include "bounded_context.hpp"
#include "ctc_keyword.hpp"
#ifdef JOINT_PACKED
#include "../normalization/ctc_keyword_packed.hpp"
#endif

namespace tele_open_context {

using tele_ctc_keyword::Match;
using tele_ctc_keyword::no_score;
using Model = tele_context::Model;
enum class Role : size_t {
    Mailbox, Unavailable, Directive, Message, Instruction, Signal,
    Greeting, Question, HumanReply, MenuVerb, MenuChoice, Provider, Conflict, Count
};
enum class Pattern : size_t {
    MailboxInstruction, UnavailableInstruction, InstructionSignal, SignalInstruction,
    DirectiveMessage, GreetingQuestion, MenuVerbChoice, MailboxConflict, Count
};
inline constexpr size_t roles = size_t(Role::Count);
inline constexpr size_t patterns = size_t(Pattern::Count);

class Vocabulary {
public:
    void add(Role role, std::string text, std::vector<int> phones, float penalty = 0) {
        if (size_t(role) >= roles) throw std::invalid_argument("unknown semantic role");
        entries_.push_back({text, role, phones, penalty});
        try {
            graph_.add(std::move(text), uint8_t(role), phones, penalty);
        } catch (...) {
            entries_.pop_back();
            throw;
        }
    }

    const tele_ctc_keyword::Graph& graph() const noexcept { return graph_; }
    const std::vector<int>& phones(size_t keyword) const { return entries_.at(keyword).phones; }

    void save(std::ostream& out) const {
        out << "phonetic-open-vocab-v1 " << entries_.size() << '\n'
            << std::setprecision(std::numeric_limits<float>::max_digits10);
        for (const auto& entry : entries_) {
            out << size_t(entry.role) << ' ' << entry.phones.size();
            for (int phone : entry.phones) out << ' ' << phone;
            out << ' ' << entry.penalty << ' ' << std::quoted(entry.text) << '\n';
        }
        if (!out) throw std::runtime_error("cannot save open semantic vocabulary");
    }

    static Vocabulary load(std::istream& input) {
        Vocabulary vocabulary;
        size_t count = 0;
        std::string version;
        if (!(input >> version >> count) || version != "phonetic-open-vocab-v1" ||
            !count || count > tele_ctc_keyword::max_keywords) throw std::runtime_error("invalid open vocabulary");
        for (size_t i = 0; i < count; ++i) {
            size_t role = 0, length = 0;
            if (!(input >> role >> length) || role >= roles || length < 1 || length > 48) {
                throw std::runtime_error("invalid open keyword shape");
            }
            std::vector<int> phones(length);
            for (int& phone : phones) {
                if (!(input >> phone) || phone <= 0 || phone >= int(tele_ctc_keyword::alphabet)) {
                    throw std::runtime_error("invalid open keyword phones");
                }
            }
            std::string text;
            float penalty = 0;
            if (!(input >> penalty >> std::quoted(text))) throw std::runtime_error("missing open keyword text");
            vocabulary.add(Role(role), std::move(text), std::move(phones), penalty);
        }
        return vocabulary;
    }

private:
    struct Entry { std::string text; Role role; std::vector<int> phones; float penalty; };
    tele_ctc_keyword::Graph graph_;
    std::vector<Entry> entries_;
};

struct Pair {
    Match first, second;
    float cost = no_score;
    uint32_t gap() const noexcept { return second.begin - first.end; }
    explicit operator bool() const noexcept { return bool(first) && bool(second); }
};

#ifdef JOINT_PACKED
template <class Detector, class DetectorLayout>
class BasicEvidence {
public:
    BasicEvidence(const Vocabulary& vocabulary, const DetectorLayout& layout) noexcept
        : vocabulary_(vocabulary), detector_(layout) {}
#else
class Evidence {
public:
    explicit Evidence(const Vocabulary& vocabulary) noexcept : vocabulary_(vocabulary), detector_(vocabulary.graph()) {}
#endif

    bool push(const tele_ctc_keyword::Emissions& log_probabilities) noexcept {
        std::array<Match, roles> current{};
        if (!detector_.push(log_probabilities, [&](size_t role, const Match& match) noexcept {
                if (match.cost < current[role].cost) current[role] = match;
            })) return false;
        for (size_t i = 0; i < current.size(); ++i) {
            if (current[i].cost < words_[i].cost) words_[i] = current[i];
        }
        if (frames() <= 75) early_ = words_;
        pair(Pattern::MailboxInstruction, Role::Mailbox, current[size_t(Role::Instruction)], 170);
        pair(Pattern::UnavailableInstruction, Role::Unavailable, current[size_t(Role::Instruction)], 170);
        pair(Pattern::InstructionSignal, Role::Instruction, current[size_t(Role::Signal)], 55);
        pair(Pattern::SignalInstruction, Role::Signal, current[size_t(Role::Instruction)], 65);
        pair(Pattern::DirectiveMessage, Role::Directive, current[size_t(Role::Message)], 32);
        pair(Pattern::GreetingQuestion, Role::Greeting, current[size_t(Role::Question)], 90);
        pair(Pattern::GreetingQuestion, Role::Greeting, current[size_t(Role::HumanReply)], 90);
        pair(Pattern::MenuVerbChoice, Role::MenuVerb, current[size_t(Role::MenuChoice)], 100);
        pair(Pattern::MailboxConflict, Role::Mailbox, current[size_t(Role::Conflict)], 35);
        for (size_t i = 0; i < current.size(); ++i) {
            const auto& match = current[i];
            if (match.cost >= max_word_cost) continue;
            const uint32_t slot = match.end / bucket_frames;
            auto& destination = history_[i][slot % buckets];
            if (!destination || destination.end / bucket_frames != slot || match.cost < destination.cost) {
                destination = match;
            }
        }
        const float most_likely_phone = *std::max_element(log_probabilities.begin() + 1, log_probabilities.end());
        if (most_likely_phone > log_probabilities[0]) {
            log_odds_ += std::min(8.f, most_likely_phone - log_probabilities[0]);
            ++phone_frames_;
        }
        return true;
    }

    uint32_t frames() const noexcept { return detector_.frames(); }
    const std::array<Match, roles>& words() const noexcept { return words_; }
    const std::array<Pair, patterns>& pairs() const noexcept { return pairs_; }

    bool postal_construction() const noexcept {
        for (size_t i = 0; i < size_t(Pattern::DirectiveMessage); ++i) {
            if (pairs_[i]) return true;
        }
        return false;
    }

    bool has_class_evidence(tele_context::Label label) const noexcept {
        switch (label) {
        case tele_context::Label::Postal:
            return postal_construction();
        case tele_context::Label::Human:
            return words_[size_t(Role::Greeting)].cost < max_word_cost ||
                   words_[size_t(Role::Question)].cost < max_word_cost ||
                   words_[size_t(Role::HumanReply)].cost < max_word_cost;
        case tele_context::Label::Automation:
            return bool(pairs_[size_t(Pattern::MenuVerbChoice)]);
        case tele_context::Label::Abstain:
            return true;
        }
        return false;
    }

    tele_context::Features summarize() const noexcept {
        static_assert(4 * roles + 3 * patterns + 1 == tele_context::dimensions);
        tele_context::Features values{};
        size_t next = 0;
        for (const auto& match : words_) {
            values[next++] = strength(match.cost);
            values[next++] = match.cost < max_word_cost;
        }
        for (const auto& pair : pairs_) {
            values[next++] = strength(pair.cost);
            values[next++] = bool(pair);
        }
        for (const auto& match : early_) values[next++] = strength(match.cost);
        for (const auto& pair : pairs_) values[next++] = pair ? double(pair.gap()) / 170. : 0.;
        for (const auto& match : words_) {
            values[next++] = match ? (match.end - match.begin) *
                vocabulary_.graph().keyword(match.id).inverse_length / 9. : 0.;
        }
        values[next] = phone_frames_ ? log_odds_ / (8. * phone_frames_) : 0.;
        return values;
    }

    std::array<double, 3> direct() const noexcept {
        float postal = no_score;
        for (size_t i = 0; i < size_t(Pattern::DirectiveMessage); ++i) postal = std::min(postal, pairs_[i].cost);
        const float human = std::min({words_[size_t(Role::Greeting)].cost + 1.15f,
            words_[size_t(Role::Question)].cost, words_[size_t(Role::HumanReply)].cost,
            pairs_[size_t(Pattern::GreetingQuestion)].cost});
        const float menu = pairs_[size_t(Pattern::MenuVerbChoice)].cost;
        const double competing = std::max(strength(menu), strength(words_[size_t(Role::Provider)].cost));
        const double postal_conflict = std::max(strength(pairs_[size_t(Pattern::MailboxConflict)].cost),
                                               strength(words_[size_t(Role::Conflict)].cost));
        return {std::max(0., strength(postal) - .25 * competing - .20 * postal_conflict),
                std::max(0., strength(human) - .25 * std::max(strength(postal), strength(menu))),
                std::max(0., strength(menu) - .15 * strength(postal))};
    }

private:
    static constexpr float max_word_cost = 6.f;
    static constexpr size_t buckets = 32;
    static constexpr uint32_t bucket_frames = 8;

    static double strength(float cost) noexcept { return std::isfinite(cost) ? 1. / (1. + cost) : 0.; }

    void pair(Pattern type, Role left, const Match& right, uint32_t max_gap) noexcept {
        if (right.cost >= max_word_cost) return;
        auto& best = pairs_[size_t(type)];
        if (right.cost >= best.cost) return;
        for (const auto& first : history_[size_t(left)]) {
            if (!first || first.end > right.begin || right.begin - first.end > max_gap ||
                right.end - first.end >= buckets * bucket_frames) continue;
            const float gap_cost = .002f * (right.begin - first.end);
            const float cost = std::max(first.cost, right.cost) + gap_cost;
            if (cost < best.cost) best = {first, right, cost};
        }
    }

    const Vocabulary& vocabulary_;
#ifdef JOINT_PACKED
    Detector detector_;
#else
    tele_ctc_keyword::Stream detector_;
#endif
    std::array<std::array<Match, buckets>, roles> history_{};
    std::array<Match, roles> words_{}, early_{};
    std::array<Pair, patterns> pairs_{};
    double log_odds_ = 0;
    uint32_t phone_frames_ = 0;
};

#ifdef JOINT_PACKED
class Evidence : public BasicEvidence<tele_ctc_keyword::Stream, tele_ctc_keyword::Graph> {
public:
    explicit Evidence(const Vocabulary& vocabulary) noexcept
        : BasicEvidence(vocabulary, vocabulary.graph()) {}
};

class PackedEvidence : public BasicEvidence<tele_ctc_keyword::PackedStream, tele_ctc_keyword::PackedLayout> {
public:
    PackedEvidence(const Vocabulary& vocabulary, const tele_ctc_keyword::PackedLayout& layout) noexcept
        : BasicEvidence(vocabulary, layout) {}
};
#endif

enum class Method { Regression, Direct };

struct Thresholds {
    Method method = Method::Regression;
    std::array<double, 3> minimum{-1, -1, -1};

    static Thresholds load(std::istream& in) {
        std::string type;
        Thresholds result;
        if (!(in >> type) || (type != "regression" && type != "direct")) {
            throw std::runtime_error("invalid open context classification method");
        }
        result.method = type == "direct" ? Method::Direct : Method::Regression;
        for (double& value : result.minimum) {
            if (!(in >> value) || !std::isfinite(value) || (value != -1 && (value < 0 || value > 1))) {
                throw std::runtime_error("invalid open context cutoff");
            }
        }
        return result;
    }
};

struct Decision {
    tele_context::Label label = tele_context::Label::Abstain;
    uint32_t frame = 0;
    double score = 0;
    bool overrides_tentative_human = false;
};

class Predictor {
public:
    Predictor(const Vocabulary& vocabulary, const tele_context::Model& model, Thresholds thresholds) noexcept
        : model_(model), thresholds_(thresholds), evidence_(vocabulary) {}

    bool push(const tele_ctc_keyword::Emissions& emissions) noexcept {
        if (!evidence_.push(emissions)) return false;
        const uint32_t frame = evidence_.frames();
        if (frame < tele_context::min_frames || frame % 5) return true;
        std::array<double, 3> scores;
        if (thresholds_.method == Method::Direct) {
            scores = evidence_.direct();
        } else {
            const auto p = model_.score(evidence_.summarize()).probability;
            for (size_t i = 0; i < scores.size(); ++i) scores[i] = p[i];
        }
        for (size_t i = 0; i < scores.size(); ++i) {
            if (!evidence_.has_class_evidence(tele_context::Label(i))) scores[i] = -1;
            const double support = std::min(scores[i], previous_[i]);
            if (!first_[i].frame && thresholds_.minimum[i] >= 0 && support >= thresholds_.minimum[i]) {
                first_[i] = {tele_context::Label(i), frame, support,
                             i == 0 && first_[1].frame > 0 && first_[1].frame < frame};
            }
        }
        previous_ = scores;
        return true;
    }

    Decision decision() const noexcept {
        if (first_[0].frame) return first_[0];
        if (first_[2].frame) return first_[2];
        return first_[1];
    }

    uint32_t frames() const noexcept { return evidence_.frames(); }
    const Evidence& evidence() const noexcept { return evidence_; }

private:
    const tele_context::Model& model_;
    const Thresholds thresholds_;
    Evidence evidence_;
    std::array<double, 3> previous_{-1, -1, -1};
    std::array<Decision, 3> first_{};
};

} // namespace tele_open_context
