#include "amd_native_plc.h"
#include "ingress.hpp"

#ifdef SILERO_EXPERIMENT_BATCH
#include "amd_native_batch.h"
#include <functional>
#endif
#include <atomic>
#include <memory>
#include <optional>

#ifdef AMD_PROFILE_STAGES
#include "cpu_stages.hpp"
#endif

namespace {
struct Assets {
    silero::Model vad;
    hybrid_phonetic::Model words;

    Assets(const char* root, const char* model, const char* runtime)
        : vad(model, runtime ? runtime : ""), words(root) {}
};

static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);

unsigned source(hybrid::Reason reason) noexcept {
    switch (reason) {
        case hybrid::Reason::LongSpeech: return AMD_REASON_LONG_SPEECH;
        case hybrid::Reason::Expression: return AMD_REASON_EXPRESSION;
        case hybrid::Reason::PeriodicTone: return AMD_REASON_PERIODIC_TONE;
        case hybrid::Reason::WindowEnded: return AMD_REASON_WINDOW_END;
        default: return AMD_REASON_NONE;
    }
}
}

struct amd_model {
    std::shared_ptr<const Assets> assets;
};

struct amd_session {
    const std::shared_ptr<const Assets> assets;
    std::optional<hybrid::Flow> flow;
    hybrid::Ingress input;
    std::atomic<std::uint64_t> verdict{0};
    std::atomic<std::uint32_t> submitted{0}, consumed{0}, rejected{0}, closing{0};

    explicit amd_session(const amd_model& model) : assets(model.assets) { prepare(); }

    void prepare() {
        flow.emplace(hybrid::Config{}, &assets->vad, &assets->words);
    }

    void decide(unsigned kind, unsigned reason, std::uint32_t samples) noexcept {
        const auto packed = (std::uint64_t(kind) << 40) | (std::uint64_t(reason) << 32) | samples;
        std::uint64_t pending = 0;
        verdict.compare_exchange_strong(pending, packed, std::memory_order_release, std::memory_order_relaxed);
    }

    bool done() const noexcept { return verdict.load(std::memory_order_acquire) != 0; }

    bool at_end() const noexcept {
        return !flow->remaining() || (closing.load(std::memory_order_acquire) && !input.pending());
    }

    void publish() noexcept {
        const auto decision = flow->decision();
        if (decision.label != hybrid::Label::Unknown) {
            decide(decision.label == hybrid::Label::Machine ? AMD_MACHINE : AMD_HUMAN,
                   source(decision.reason), static_cast<uint32_t>(decision.at));
        }
    }

    int input_failure(unsigned reason, int status) noexcept {
        decide(AMD_HUMAN, reason, submitted.load(std::memory_order_acquire));
        return status;
    }

    int put(const std::int16_t* pcm, unsigned samples, bool substituted = false) noexcept {
        if (done() || closing.load(std::memory_order_relaxed)) return AMD_DONE;
        const auto count = submitted.load(std::memory_order_relaxed);
        if (samples > AMD_WINDOW_SAMPLES - count) return AMD_DONE;
        if (!input.submit(pcm, samples, substituted)) {
            rejected.fetch_add(1, std::memory_order_relaxed);
            return input_failure(AMD_REASON_OVERLOAD, AMD_OVERLOAD);
        }
        submitted.store(count + samples, std::memory_order_release);
        return AMD_OK;
    }
};

extern "C" uint32_t amd_abi_version(void) { return AMD_ABI_VERSION; }

extern "C" int amd_model_create(const char* root, const char* file, const char* runtime, amd_model** out) {
    if (!out) return AMD_INVALID;
    *out = nullptr;
    if (!root || !*root || !file || !*file) return AMD_INVALID;
    try {
        *out = new amd_model{std::make_shared<const Assets>(root, file, runtime)};
        return AMD_OK;
    } catch (...) {
        return AMD_RUNTIME;
    }
}

extern "C" void amd_model_destroy(amd_model* model) { delete model; }

extern "C" int amd_session_create(amd_model* model, amd_session** out) {
    if (!out) return AMD_INVALID;
    *out = nullptr;
    if (!model) return AMD_INVALID;
    try {
        *out = new amd_session(*model);
        return AMD_OK;
    } catch (...) {
        return AMD_RUNTIME;
    }
}

extern "C" void amd_session_destroy(amd_session* session) { delete session; }
extern "C" uint32_t amd_session_inline_bytes(void) { return sizeof(amd_session); }

extern "C" int amd_session_reset(amd_session* session) {
    if (!session) return AMD_INVALID;
    session->input.clear_quiescent();
    session->submitted.store(0, std::memory_order_relaxed);
    session->consumed.store(0, std::memory_order_relaxed);
    session->rejected.store(0, std::memory_order_relaxed);
    session->closing.store(0, std::memory_order_relaxed);
    session->verdict.store(0, std::memory_order_relaxed);
#ifdef AMD_EXPERIMENT_REUSE_SESSION
    session->flow->reset();
    return AMD_OK;
#else
    try {
        session->prepare();
        return AMD_OK;
    } catch (...) {
        return session->input_failure(AMD_REASON_RUNTIME, AMD_RUNTIME);
    }
#endif
}

extern "C" int amd_session_submit(amd_session* session, const int16_t* pcm) {
    if (!session || !pcm) return AMD_INVALID;
    return session->put(pcm, AMD_PACKET_SAMPLES);
}

extern "C" int amd_session_submit_tagged(amd_session* session, const int16_t* pcm,
                                          unsigned flags) {
    if (!session || !pcm || (flags & ~unsigned(AMD_PCM_SUBSTITUTED))) return AMD_INVALID;
    return session->put(pcm, AMD_PACKET_SAMPLES, flags != 0);
}

extern "C" int amd_session_finish(amd_session* session, const int16_t* tail, unsigned samples) {
    if (!session || samples >= AMD_PACKET_SAMPLES || (samples && !tail)) return AMD_INVALID;
    if (session->done() || session->closing.load(std::memory_order_relaxed)) return AMD_DONE;
    if (samples) {
        const auto status = session->put(tail, samples);
        if (status != AMD_OK) return status;
    }
    session->closing.store(1, std::memory_order_release);
    return AMD_OK;
}

extern "C" int amd_session_discontinuity(amd_session* session) {
    if (!session) return AMD_INVALID;
    if (session->done()) return AMD_DONE;
    return session->input_failure(AMD_REASON_DISCONTINUITY, AMD_DONE);
}

extern "C" int amd_session_work(amd_session* session, unsigned* budget_tokens) {
    if (!session) return AMD_INVALID;
    if (session->done()) return AMD_DONE;
    try {
        auto& flow = *session->flow;
        hybrid::Ingress::Entry entry;
        const bool took = session->input.take(entry);
        if (took) {
            flow.push(entry.pcm, entry.samples, entry.substituted);
            session->consumed.fetch_add(1, std::memory_order_release);
        }
        if (session->done()) return AMD_DONE;
        const bool at_end = session->at_end();
        if (at_end) flow.seal();
        if (took || at_end) {
            hybrid::TickBudget budget(budget_tokens ? *budget_tokens : 8);
            flow.service(budget, 8);
            if (budget_tokens) *budget_tokens = budget.remaining();
        }
        if (at_end) flow.finalize();
        session->publish();
        if (session->done()) return AMD_DONE;
        return took ? AMD_OK : AMD_BUSY;
    } catch (...) {
        return session->input_failure(AMD_REASON_RUNTIME, AMD_RUNTIME);
    }
}

#ifdef SILERO_EXPERIMENT_BATCH
static_assert(AMD_BATCH_MAX_SESSIONS == silero::Batch::capacity);

struct amd_batch {
    const std::shared_ptr<const Assets> assets;
    const unsigned capacity;
    silero::Batch inference;
    std::array<hybrid::Ingress::Entry, AMD_BATCH_MAX_SESSIONS> packets;

    amd_batch(const amd_model& model, unsigned capacity)
        : assets(model.assets), capacity(capacity), inference(assets->vad) {}
};

extern "C" amd_batch* amd_batch_create(const amd_model* model, unsigned capacity) {
    if (!model || !capacity || capacity > AMD_BATCH_MAX_SESSIONS) return nullptr;
    try {
        return new amd_batch(*model, capacity);
    } catch (...) {
        return nullptr;
    }
}

extern "C" void amd_batch_destroy(amd_batch* batch) { delete batch; }

extern "C" int amd_batch_tick(amd_batch* batch, amd_session* const* sessions, unsigned count,
                              unsigned* budget_tokens) {
    if (!batch || count > batch->capacity || (count && !sessions)) return AMD_INVALID;
    if (!count) return AMD_BUSY;
#ifdef AMD_PROFILE_STAGES
    amd_cpu_stages::Tick stages;
#endif
    std::array<amd_session*, AMD_BATCH_MAX_SESSIONS> unique;
    for (unsigned i = 0; i < count; ++i) {
        auto* session = sessions[i];
        if (!session || session->assets.get() != batch->assets.get()) return AMD_INVALID;
        unique[i] = session;
    }
    std::sort(unique.begin(), unique.begin() + count, std::less<amd_session*>{});
    if (std::adjacent_find(unique.begin(), unique.begin() + count) != unique.begin() + count) return AMD_INVALID;

    std::array<silero::Stream*, AMD_BATCH_MAX_SESSIONS> lanes;
    std::array<bool, AMD_BATCH_MAX_SESSIONS> took{}, closing{};
    unsigned pending = 0;
    bool progressed = false;
    hybrid::TickBudget budget(budget_tokens ? *budget_tokens : 8);
    try {
        for (unsigned i = 0; i < count; ++i) {
            auto& session = *sessions[i];
            if (session.done()) continue;
            auto& packet = batch->packets[i];
            took[i] = session.input.take(packet);
            if (!took[i]) continue;
            if (auto* lane = session.flow->defer_packet(packet.pcm, packet.samples)) lanes[pending++] = lane;
        }
#ifdef AMD_PROFILE_STAGES
        stages.mark(amd_cpu_stages::Admit, count);
#endif
        batch->inference.run(lanes.data(), pending);
#ifdef AMD_PROFILE_STAGES
        stages.mark(amd_cpu_stages::Inference, pending);
#endif
        pending = 0;
        for (unsigned i = 0; i < count; ++i) {
            auto& session = *sessions[i];
            if (took[i]) {
                const auto& packet = batch->packets[i];
                session.flow->complete_packet(packet.pcm, packet.samples, packet.substituted);
                session.consumed.fetch_add(1, std::memory_order_release);
                progressed = true;
            }
            closing[i] = !session.done() && session.at_end();
            if (closing[i]) {
                if (auto* lane = session.flow->defer_seal()) lanes[pending++] = lane;
            }
        }
#ifdef AMD_PROFILE_STAGES
        stages.mark(amd_cpu_stages::Evidence, count);
#endif
        batch->inference.run(lanes.data(), pending);
#ifdef AMD_PROFILE_STAGES
        stages.mark(amd_cpu_stages::CloseInference, pending);
#endif
        bool all_done = true;
        for (unsigned i = 0; i < count; ++i) {
            auto& session = *sessions[i];
            if (session.done()) continue;
            if (closing[i]) session.flow->complete_seal();
            if (took[i] || closing[i]) {
                session.flow->service(budget, 8);
                if (closing[i]) session.flow->finalize();
                session.publish();
                progressed = true;
            }
            all_done &= session.done();
        }
#ifdef AMD_PROFILE_STAGES
        stages.mark(amd_cpu_stages::Publish, count);
#endif
        if (budget_tokens) *budget_tokens = budget.remaining();
        if (all_done) return AMD_DONE;
        return progressed ? AMD_OK : AMD_BUSY;
    } catch (...) {
        for (unsigned i = 0; i < count; ++i) {
            if (took[i] || closing[i]) sessions[i]->input_failure(AMD_REASON_RUNTIME, AMD_RUNTIME);
        }
        if (budget_tokens) *budget_tokens = budget.remaining();
        return AMD_RUNTIME;
    }
}
#endif

extern "C" int amd_session_snapshot(const amd_session* session, amd_snapshot* out) {
    if (!session || !out) return AMD_INVALID;
    const auto verdict = session->verdict.load(std::memory_order_acquire);
    *out = amd_snapshot{session->submitted.load(std::memory_order_acquire),
                        session->consumed.load(std::memory_order_acquire),
                        session->input.pending(), session->rejected.load(std::memory_order_relaxed),
                        static_cast<uint32_t>(verdict), static_cast<uint8_t>(verdict >> 40),
                        static_cast<uint8_t>(verdict >> 32), static_cast<uint8_t>(verdict != 0), 0};
    return AMD_OK;
}
