#pragma once

#include "open_context.hpp"

namespace tele_open_context {

struct PracticalPolicy {
    std::array<double, 3> minimum{-1, -1, -1};
    uint32_t wait_frames = 0;
    double dialogue = 0;
    bool file_fallback = false;

    static PracticalPolicy load(std::istream& input) {
        PracticalPolicy result;
        for (double& threshold : result.minimum) {
            if (!(input >> threshold) || !std::isfinite(threshold) ||
                (threshold != -1 && (threshold < 0 || threshold > 1))) {
                throw std::runtime_error("invalid practical class threshold");
            }
        }
        int fallback = 0;
        if (!(input >> result.wait_frames >> result.dialogue >> fallback) ||
            result.wait_frames > 200 || !std::isfinite(result.dialogue) ||
            result.dialogue < 0 || result.dialogue > 1 || (fallback != 0 && fallback != 1)) {
            throw std::runtime_error("invalid practical wait policy");
        }
        result.file_fallback = bool(fallback);
        return result;
    }
};

struct PracticalDecision {
    tele_context::Label label = tele_context::Label::Abstain;
    uint32_t frame = 0;
    uint32_t tentative_human_frame = 0;
    double score = 0;
    bool file_only = false;
};

#ifdef JOINT_PACKED
template <class EvidenceType>
class BasicPracticalPredictor {
public:
    template <class... EvidenceArgs>
    BasicPracticalPredictor(const Vocabulary& vocabulary, const tele_context::Model& model,
                            PracticalPolicy policy, EvidenceArgs&&... args) noexcept
        : model_(model), policy_(policy), evidence_(vocabulary, std::forward<EvidenceArgs>(args)...) {}
#else
class PracticalPredictor {
public:
    PracticalPredictor(const Vocabulary& vocabulary, const tele_context::Model& model,
                       PracticalPolicy policy) noexcept
        : model_(model), policy_(policy), evidence_(vocabulary) {}
#endif

    bool push(const tele_ctc_keyword::Emissions& emissions) noexcept {
        if (decision_.frame) return true;
        if (!evidence_.push(emissions)) return false;
        const uint32_t frame = evidence_.frames();
        if (frame < tele_context::min_frames || frame % 5) return true;
        const auto scores = model_.score(evidence_.summarize()).probability;
        for (size_t i = 0; i < previous_.size(); ++i) {
            const double current = evidence_.has_class_evidence(tele_context::Label(i)) ? scores[i] : -1.;
            sustained_[i] = std::min(current, previous_[i]);
            previous_[i] = current;
        }
        if (!decision_.tentative_human_frame && qualifies(tele_context::Label::Human)) {
            decision_.tentative_human_frame = frame;
        }
        if (qualifies(tele_context::Label::Postal)) {
            commit(tele_context::Label::Postal, frame);
        } else if (qualifies(tele_context::Label::Automation)) {
            commit(tele_context::Label::Automation, frame);
        } else if (decision_.tentative_human_frame &&
                   frame - decision_.tentative_human_frame >= policy_.wait_frames &&
                   qualifies(tele_context::Label::Human) && dialogue_after_greeting()) {
            commit(tele_context::Label::Human, frame);
        }
        return true;
    }

    const PracticalDecision& decision() const noexcept { return decision_; }
    double sustained_postal() const noexcept { return sustained_[size_t(tele_context::Label::Postal)]; }

    const PracticalDecision& finish_file() noexcept {
        if (!decision_.frame && policy_.file_fallback && decision_.tentative_human_frame &&
            qualifies(tele_context::Label::Human)) {
            commit(tele_context::Label::Human, evidence_.frames());
            decision_.file_only = true;
        }
        return decision_;
    }

private:
    bool qualifies(tele_context::Label label) const noexcept {
        const size_t i = size_t(label);
        return policy_.minimum[i] >= 0 && sustained_[i] >= policy_.minimum[i];
    }

    bool dialogue_after_greeting() const noexcept {
        const auto& words = evidence_.words();
        const auto& question = words[size_t(Role::Question)];
        const auto& reply = words[size_t(Role::HumanReply)];
        const auto& dialogue = reply.cost < question.cost ? reply : question;
        return dialogue && dialogue.end > words[size_t(Role::Greeting)].end &&
            1. / (1. + dialogue.cost) >= policy_.dialogue;
    }

    void commit(tele_context::Label label, uint32_t frame) noexcept {
        decision_.label = label;
        decision_.frame = frame;
        decision_.score = sustained_[size_t(label)];
    }

    const tele_context::Model& model_;
    const PracticalPolicy policy_;
#ifdef JOINT_PACKED
    EvidenceType evidence_;
#else
    Evidence evidence_;
#endif
    std::array<double, 3> previous_{-1, -1, -1};
    std::array<double, 3> sustained_{-1, -1, -1};
    PracticalDecision decision_{};
};

#ifdef JOINT_PACKED
class PracticalPredictor : public BasicPracticalPredictor<Evidence> {
public:
    PracticalPredictor(const Vocabulary& vocabulary, const tele_context::Model& model,
                       PracticalPolicy policy) noexcept
        : BasicPracticalPredictor(vocabulary, model, policy) {}
};

class PackedPracticalPredictor : public BasicPracticalPredictor<PackedEvidence> {
public:
    PackedPracticalPredictor(const Vocabulary& vocabulary, const tele_context::Model& model,
                             PracticalPolicy policy, const tele_ctc_keyword::PackedLayout& layout) noexcept
        : BasicPracticalPredictor(vocabulary, model, policy, layout) {}
};
#endif

} // namespace tele_open_context
