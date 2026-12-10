#pragma once

#include "silero.hpp"
#include "phonetic.hpp"
#include "ending_tone.hpp"
#ifdef AMD_OPERATIONAL_SCREENING
#include "screening_asset.hpp"
#include "postal_enrolled.hpp"
#include "registered_feature.hpp"
#endif
#ifdef HYBRID_EXPERIMENT_REFINED_ACOUSTIC
#include "../silero_reliability/acoustic_probe.hpp"
#endif
#ifdef HYBRID_EXPERIMENT_CONTINUOUS_EVIDENCE
#include "../silero_reliability/continuity.hpp"
#endif
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <stdexcept>

namespace hybrid {
constexpr unsigned sample_rate = 8000;
constexpr unsigned packet_samples = 160;
constexpr unsigned history_packets = 128;
using Packet = std::array<std::int16_t, packet_samples>;

enum class Mode { Silero, Phonetic, Hybrid };
enum class Label { Unknown, Human, Machine };
enum class Reason { None, LongSpeech, Expression, WindowEnded, NoExpression, PeriodicTone };

struct Config {
    Mode mode = Mode::Hybrid;
    silero::Config vad;
    std::uint64_t limit = 10 * sample_rate;
    std::uint64_t gray_min = 1200 * sample_rate / 1000;
    std::uint64_t gray_max = 2000 * sample_rate / 1000;
    unsigned preroll_packets = 8;
    bool require_machine_expression = true;
    Config() { vad.classify_threshold = .35; }
};

struct Decision {
    Label label = Label::Unknown;
    Reason reason = Reason::None;
    std::uint64_t at = 0;
};

struct ReplayStats {
    std::optional<std::uint64_t> requested_at;
    std::optional<std::uint64_t> activated_at;
    std::uint64_t audio_offset = 0;
    unsigned packets = 0;
    unsigned max_backlog = 0;
    unsigned dropped = 0;
    unsigned unread_at_close = 0;
    bool history_lost = false;
};

class TickBudget {
    unsigned available_;
public:
    explicit TickBudget(unsigned packets) noexcept : available_(packets) {}
    bool take() noexcept {
        if (!available_) return false;
        --available_;
        return true;
    }
    unsigned remaining() const noexcept { return available_; }
};

// One owner/worker per stream. Construct and destroy off the media path.
// The scheduler shares the same TickBudget between simultaneous streams.
class Flow {
    Config config_;
    ending_tone::Gate ending_tone_;
    bool pending_ending_tone_ = false;
    std::optional<silero::Stream> vad_;
    std::optional<hybrid_phonetic::Stream> words_;
#ifdef AMD_OPERATIONAL_SCREENING
    std::optional<screening::registered::Session> screening_;
    std::optional<postal_pair::Stream> postal_;
    tele::Front shared_front_;
#endif
    std::array<Packet, history_packets> history_{};
    Decision decision_;
    ReplayStats replay_;
    hybrid_phonetic::Result hit_{};
    std::uint64_t received_ = 0;
    std::uint64_t write_ = 0, read_ = 0;
    float max_vad_probability_ = 0;
    bool sealed_ = false, complete_ = false;
#ifdef HYBRID_EXPERIMENT_REFINED_ACOUSTIC
    reliability::Probe acoustic_;
#ifdef HYBRID_EXPERIMENT_CONTINUOUS_EVIDENCE
    reliability::ContinuousSpeech continuity_{config_.vad};
#endif
    silero::Trace client_trace_ = nullptr;
    void* client_trace_context_ = nullptr;

    static void trace_frame(void* context, const silero::Frame& frame) noexcept {
        auto& self = *static_cast<Flow*>(context);
        if (self.config_.require_machine_expression) self.ending_tone_.observe(frame.closed_candidate);
        if (!self.config_.require_machine_expression) {
            self.acoustic_.observe(frame.closed_candidate, frame.active_candidate, frame.first_machine);
#ifdef HYBRID_EXPERIMENT_CONTINUOUS_EVIDENCE
            self.continuity_.observe(frame);
#endif
        }
        if (self.client_trace_) self.client_trace_(self.client_trace_context_, frame);
    }
#endif

    void latch(Label label, Reason reason) noexcept {
        if (decision_.reason == Reason::None) decision_ = {label, reason, received_};
    }

    bool publish_expression(bool confirmed) noexcept {
        if (!confirmed) return false;
        latch(Label::Machine, Reason::Expression);
        return true;
    }

    bool phonetic_pending() const noexcept {
        if (!replay_.requested_at || decision_.reason != Reason::None) return false;
#ifdef HYBRID_RELEASE_FINISHED_PHONETIC
        if (!words_ || words_->finished()) return false;
#endif
#ifdef HYBRID_EXPERIMENT_REFINED_ACOUSTIC
        // The measured lexical route stopped servicing at the raw VAD vote.
        if (!config_.require_machine_expression && vad_ && vad_->result().first_machine) return false;
#endif
        return true;
    }

    void protect_history() noexcept {
        if (!phonetic_pending() || replay_.history_lost || write_ - read_ <= history_packets)
            return;
        const auto lost = write_ - read_ - history_packets;
        replay_.dropped = static_cast<unsigned>(lost);
        replay_.history_lost = true;
        read_ += lost;
        // Discard this activation instead of joining discontinuous speech.
    }

    void advance_vad() noexcept {
        const auto& state = vad_->result();
        if (state.probability) max_vad_probability_ = std::max(max_vad_probability_, *state.probability);
        const bool lexical_only = config_.mode == Mode::Hybrid && config_.require_machine_expression;
        bool long_speech = bool(state.first_machine) && !lexical_only;
#ifdef HYBRID_EXPERIMENT_REFINED_ACOUSTIC
        if (config_.mode == Mode::Hybrid) {
            long_speech = long_speech && !acoustic_.stable_turns;
#ifdef HYBRID_EXPERIMENT_CONTINUOUS_EVIDENCE
            long_speech = long_speech && continuity_.reached();
#endif
            if (!lexical_only && !long_speech && acoustic_.terminal)
                latch(Label::Machine, Reason::PeriodicTone);
        }
#endif
        if (long_speech) {
            if (config_.mode == Mode::Silero && decision_.reason == Reason::None)
                decision_ = {Label::Machine, Reason::LongSpeech, *state.first_machine};
            else
                latch(Label::Machine, Reason::LongSpeech);
        }
        if (config_.mode != Mode::Hybrid || decision_.reason != Reason::None || replay_.requested_at ||
            (!lexical_only && state.first_machine)) return;
#ifdef HYBRID_NATIVE_ACOUSTIC_ONLY
        if (!words_) return;
#endif
        const auto eligible = [this](const auto& candidate) {
            return candidate && candidate->end - candidate->start >= config_.gray_min &&
                   (config_.require_machine_expression || candidate->end - candidate->start < config_.gray_max);
        };
        const auto candidate = eligible(state.active_candidate) ? state.active_candidate : state.closed_candidate;
        if (!eligible(candidate)) return;

        const auto onset = candidate->start / packet_samples;
        const auto earliest = write_ > history_packets ? write_ - history_packets : 0;
        const auto begin = onset > config_.preroll_packets ? onset - config_.preroll_packets : 0;
        read_ = std::max(begin, earliest);
        replay_.requested_at = received_;
        replay_.audio_offset = read_ * packet_samples;
        replay_.history_lost = earliest > onset;
        if (replay_.history_lost) replay_.dropped = static_cast<unsigned>(earliest - onset);
        replay_.max_backlog = static_cast<unsigned>(write_ - read_);
    }

public:
    Flow(const Config& config, const silero::Model* vad_model, const hybrid_phonetic::Model* word_model)
        : config_(config) {
        if (config_.limit < silero::window_samples ||
            (config_.mode == Mode::Hybrid && (config_.gray_min == 0 || config_.gray_min >= config_.gray_max ||
                                             config_.preroll_packets >= history_packets)))
            throw std::invalid_argument("janela de observação ou faixa cinzenta inválida");
        config_.vad.classify_window = static_cast<double>(config_.limit) / sample_rate;
        if (config_.mode != Mode::Phonetic) {
            if (!vad_model) throw std::invalid_argument("modelo Silero ausente");
            vad_.emplace(*vad_model, config_.vad);
#ifdef HYBRID_EXPERIMENT_REFINED_ACOUSTIC
            if (config_.mode == Mode::Hybrid) vad_->set_trace(trace_frame, this);
#endif
        }
#ifndef HYBRID_NATIVE_ACOUSTIC_ONLY
        if (config_.mode != Mode::Silero) {
            if (!word_model) throw std::invalid_argument("modelo fonético ausente");
            words_.emplace(*word_model);
        }
#else
        (void)word_model;
#endif
        if (config_.mode == Mode::Phonetic) replay_.requested_at = 0;
#ifdef AMD_OPERATIONAL_SCREENING
        if (config_.mode == Mode::Hybrid && config_.require_machine_expression) {
            screening_.emplace();
            postal_.emplace(postal_pair::enrolled, postal_pair::thresholds);
        }
#endif
    }

    Flow(const Flow&) = delete;
    Flow& operator=(const Flow&) = delete;

#ifdef AMD_EXPERIMENT_REUSE_SESSION
    void reset() noexcept {
        if (vad_) vad_->reset();
        if (words_) words_->reset();
#ifdef AMD_OPERATIONAL_SCREENING
        if (screening_) screening_.emplace();
        if (postal_) postal_.emplace(postal_pair::enrolled, postal_pair::thresholds);
        shared_front_ = {};
#endif
        ending_tone_ = {};
        pending_ending_tone_ = false;
        history_.fill(Packet{});
        decision_ = {};
        replay_ = {};
        if (config_.mode == Mode::Phonetic) replay_.requested_at = 0;
        hit_ = {};
        received_ = write_ = read_ = 0;
        max_vad_probability_ = 0;
        sealed_ = complete_ = false;
#ifdef HYBRID_EXPERIMENT_REFINED_ACOUSTIC
        acoustic_ = {};
        client_trace_ = nullptr;
        client_trace_context_ = nullptr;
#ifdef HYBRID_EXPERIMENT_CONTINUOUS_EVIDENCE
        continuity_.reset();
#endif
#endif
    }
#endif

    void set_trace(silero::Trace trace, void* context) noexcept {
#ifdef HYBRID_EXPERIMENT_REFINED_ACOUSTIC
        if (config_.mode == Mode::Hybrid) {
            client_trace_ = trace;
            client_trace_context_ = context;
            return;
        }
#endif
        if (vad_) vad_->set_trace(trace, context);
    }

    std::uint64_t remaining() const noexcept { return config_.limit - received_; }
    std::uint64_t received() const noexcept { return received_; }
    const Decision& decision() const noexcept { return decision_; }
    const ReplayStats& replay() const noexcept { return replay_; }
    const hybrid_phonetic::Result& expression() const noexcept { return hit_; }
    const silero::Result* vad() const noexcept { return vad_ ? &vad_->result() : nullptr; }
    float max_probability() const noexcept { return max_vad_probability_; }

private:
    void admit(const Packet& packet, unsigned n) {
        if (sealed_ || !n || n > packet_samples || n > remaining() || received_ % packet_samples)
            throw std::invalid_argument("pacote PCM fora dos limites do fluxo");
        if (words_ && n == packet_samples) {
            history_[write_ % history_packets] = packet;
            ++write_;
            protect_history();
        }
        received_ += n;
    }

    void after_packet(const Packet& packet, unsigned n, bool substituted) noexcept {
        pending_ending_tone_ = false;
#ifdef AMD_OPERATIONAL_SCREENING
        tele::Feature spectral_feature{};
        // The shared front consumes only full packets in transport order.
        if (screening_ && decision_.reason == Reason::None && n == packet_samples) {
            if (substituted) {
                shared_front_.clear_overlap();
#ifdef AMD_PLC_RESTART
                screening_.emplace();
#else
                screening_->substituted();
#endif
            } else {
                spectral_feature = shared_front_.push(packet.data());
                publish_expression(screening_->push_feature(spectral_feature));
            }
        }
#endif
        if (vad_) {
            if (config_.mode == Mode::Hybrid && config_.require_machine_expression &&
                decision_.reason == Reason::None && n == packet_samples) {
                if (substituted) ending_tone_.missing();
                else pending_ending_tone_ = ending_tone_.push(packet, received_, vad_->result());
            }
#ifdef HYBRID_EXPERIMENT_REFINED_ACOUSTIC
            if (config_.mode == Mode::Hybrid && !config_.require_machine_expression &&
                decision_.reason == Reason::None && n == packet_samples)
                acoustic_.packet(packet, received_, vad_->result());
#endif
            advance_vad();
        }
#ifdef AMD_OPERATIONAL_SCREENING
        if (postal_ && decision_.reason == Reason::None && n == packet_samples) {
            const auto hits = postal_->push(spectral_feature, substituted);
            for (unsigned family = 0; family < hits.size(); ++family) {
                if (hits[family].score <= postal_pair::thresholds[family]) {
                    publish_expression(true);
                    break;
                }
            }
        }
#endif
        if (phonetic_pending()) {
            const auto depth = static_cast<unsigned>(std::min<std::uint64_t>(write_ - read_, history_packets));
            replay_.max_backlog = std::max(replay_.max_backlog, depth);
        }
    }

    void after_seal() noexcept {
#ifdef HYBRID_EXPERIMENT_REFINED_ACOUSTIC
        if (config_.mode == Mode::Hybrid && !config_.require_machine_expression) {
            const auto& state = vad_->result();
            acoustic_.observe(state.closed_candidate, state.active_candidate, state.first_machine);
        }
#endif
        advance_vad();
    }

public:
    void push(const Packet& packet, unsigned n = packet_samples, bool substituted = false) {
        admit(packet, n);
        if (vad_) vad_->push(packet.data(), n);
        after_packet(packet, n, substituted);
    }

#ifdef SILERO_EXPERIMENT_BATCH
    // Each staged packet and seal must be completed before admitting more audio to this flow.
    silero::Stream* defer_packet(const Packet& packet, unsigned n) {
        admit(packet, n);
        if (!vad_) return nullptr;
        vad_->defer_packet(packet.data(), n);
        return vad_->frame_pending() ? &*vad_ : nullptr;
    }

    void complete_packet(const Packet& packet, unsigned n, bool substituted = false) noexcept { after_packet(packet, n, substituted); }

    silero::Stream* defer_seal() {
        sealed_ = true;
        if (!vad_) return nullptr;
        vad_->defer_finish();
        return vad_->frame_pending() ? &*vad_ : nullptr;
    }

    void complete_seal() {
        if (vad_) {
            vad_->close_deferred();
            after_seal();
        }
    }
#endif

    // Process a bounded number of phonetic packets, from the past up to the
    // newest received full packet. Decisions are published at the present clock.
    unsigned service_words(TickBudget& budget, unsigned per_flow) {
        if (!phonetic_pending() || complete_ || replay_.history_lost) return 0;
        unsigned used = 0;
        while (read_ < write_ && used < per_flow && budget.take()) {
            if (!replay_.activated_at) replay_.activated_at = received_;
            hit_ = words_->push(history_[read_ % history_packets]);
            ++read_;
            ++used;
            ++replay_.packets;
            if (publish_expression(hit_.confirmed)) break;
#ifdef HYBRID_RELEASE_FINISHED_PHONETIC
            if (words_->finished()) break;
#endif
        }
        return used;
    }

    unsigned service(TickBudget& budget, unsigned per_flow) {
        const auto used = service_words(budget, per_flow);
        if (pending_ending_tone_) {
            latch(Label::Machine, Reason::PeriodicTone);
            pending_ending_tone_ = false;
        }
        return used;
    }

    void seal() {
        if (sealed_) return;
        sealed_ = true;
        if (vad_) {
            vad_->finish();
            after_seal();
        }
    }

    void finalize(bool stop_on_machine = false) {
        if (complete_) return;
        if (!sealed_ && !(stop_on_machine && decision_.label == Label::Machine))
            throw std::logic_error("finalize exige fechamento do áudio");
        complete_ = sealed_ = true;
        if (phonetic_pending())
            replay_.unread_at_close = static_cast<unsigned>(std::min<std::uint64_t>(write_ - read_, history_packets));
        if (config_.mode == Mode::Phonetic) latch(Label::Unknown, Reason::NoExpression);
        else latch(Label::Human, Reason::WindowEnded);
    }
};
}
