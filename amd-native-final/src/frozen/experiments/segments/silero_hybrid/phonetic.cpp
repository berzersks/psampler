#include "phonetic.hpp"

#include <cmath>
#include <optional>
#include <stdexcept>

// Keep macro-configured implementation types private to this translation unit's
// engine so a caller can link a differently configured detector alongside it.
#define joint hybrid_phonetic_joint
#define offline hybrid_phonetic_offline
#define tele hybrid_phonetic_tele
#define tele_context hybrid_phonetic_context
#define tele_open_context hybrid_phonetic_open_context
#define tele_ctc_keyword hybrid_phonetic_keyword
#define ctc_kws hybrid_phonetic_ctc
#define AMD_HYBRID
#define AMD_NOISE
#define JOINT_CONSERVATIVE
#define JOINT_FAST
#include "../../../research/sequence/joint.hpp"
#undef JOINT_FAST
#undef JOINT_CONSERVATIVE
#undef AMD_NOISE
#undef AMD_HYBRID
#undef ctc_kws
#undef tele_ctc_keyword
#undef tele_open_context
#undef tele_context
#undef tele
#undef offline
#undef joint

#include "../../discriminative/e16_context/context.hpp"

namespace hybrid_phonetic {
namespace {

constexpr std::uint64_t packet_ms = 20;
constexpr auto window_frames = e16_context::Gate::window_frames;

int checked_fold(int fold) {
    if (fold < 0 || fold > 4) throw std::invalid_argument("phonetic fold must be in 0..4");
    return fold;
}

Kind context_kind(hybrid_phonetic_context::Label label) noexcept {
    using Label = hybrid_phonetic_context::Label;
    if (label == Label::Postal) return Kind::Postal;
    if (label == Label::Automation) return Kind::Menu;
    return Kind::None;
}

Kind expression_kind(std::string_view expression) noexcept {
    using Lexical = e16_context::Kind;
    const auto label = e16_context::qualify(expression);
    if (label == Lexical::Postal) return Kind::Postal;
    if (label == Lexical::Automation) return Kind::Menu;
    return Kind::None;
}

auto qualify_catalog(const hybrid_phonetic_ctc::Trie<>& trie) {
    std::array<Kind, hybrid_phonetic_ctc::fusion_phrases> kinds{};
    for (std::uint16_t id = 0; id < trie.phrases(); ++id) {
        kinds[id] = expression_kind(trie.phrase(id).text);
    }
    return kinds;
}

bool close(std::uint64_t a, std::uint64_t b) noexcept {
    return (a > b ? a - b : b - a) <= window_frames;
}

} // namespace

struct Model::Impl {
    const hybrid_phonetic_joint::Models model;
    const std::array<Kind, hybrid_phonetic_ctc::fusion_phrases> kinds;

    Impl(const std::filesystem::path& root, int fold)
        : model(root, checked_fold(fold)), kinds(qualify_catalog(model.trie)) {}
};

struct Stream::Impl {
    const Model::Impl& shared;
    std::optional<hybrid_phonetic_joint::Stream> engine;
    std::uint64_t received = 0;
    Result confirmed{};
    bool done = false;

    explicit Impl(const Model::Impl& assets) : shared(assets), engine(std::in_place, shared.model) {}

    Result push(const Block& pcm) noexcept {
        if (done) return {};
        ++received;
        engine->push(pcm);
        const auto decision = engine->decision();
        const auto& context = decision.intent;
#ifdef HYBRID_EXPERIMENT_POSTAL_EXPRESSION
        const auto& postal = decision.last;
        // Only a full qualifying phrase, at its first available packet. A prior
        // human decision still vetoes this experimental route.
        if (postal && postal.phrase < shared.kinds.size() && shared.kinds[postal.phrase] == Kind::Postal
            && postal.begin < postal.end && postal.end <= postal.ready && postal.ready == received
            && !(context.frame && context.frame <= received &&
                 context.label == hybrid_phonetic_context::Label::Human)) {
            confirmed = {true, Kind::Postal, postal.text, 1. / (1. + std::exp(-postal.margin)),
                         0., postal.begin * packet_ms, postal.end * packet_ms, received * packet_ms, 0};
            done = true;
            return confirmed;
        }
#endif
        if (!context.frame || context.frame > received || context.file_only) return {};
        const auto kind = context_kind(context.label);
        if (kind == Kind::None || received - context.frame > window_frames) {
            done = true;
            return {};
        }
        const auto& hit = decision.last;
        if (!hit || hit.phrase >= shared.kinds.size() || hit.begin >= hit.end
            || hit.end > hit.ready || hit.ready > received
            || !close(context.frame, hit.ready) || !close(context.frame, hit.end)
            || shared.kinds[hit.phrase] != kind) return {};

        confirmed = {
            true, kind, hit.text, 1. / (1. + std::exp(-hit.margin)), context.score,
            hit.begin * packet_ms, hit.end * packet_ms, received * packet_ms,
            context.frame * packet_ms,
        };
        done = true;
        return confirmed;
    }

    void reset() noexcept {
        engine.emplace(shared.model);
        received = 0;
        confirmed = {};
        done = false;
    }
};

Model::Model(const std::filesystem::path& lab_root, int fold)
    : impl_(std::make_unique<const Impl>(lab_root, fold)) {}
Model::~Model() = default;

Stream::Stream(const Model& model) : impl_(std::make_unique<Impl>(*model.impl_)) {}
Stream::~Stream() = default;

Result Stream::push(const Block& pcm) noexcept { return impl_->push(pcm); }
const Result& Stream::result() const noexcept { return impl_->confirmed; }
void Stream::reset() noexcept { impl_->reset(); }
#ifdef HYBRID_RELEASE_FINISHED_PHONETIC
bool Stream::finished() const noexcept { return impl_->done; }
#endif

} // namespace hybrid_phonetic
