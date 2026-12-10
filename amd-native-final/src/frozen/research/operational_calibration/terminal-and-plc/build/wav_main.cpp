#include "replay_flags.hpp"
#include "wav.hpp"

#include <iostream>
#include <memory>

#ifdef SILERO_EXPERIMENT_BATCH
#include "amd_native_batch.h"
#include <vector>
#endif

namespace {
using Session = std::unique_ptr<amd_session, decltype(&amd_session_destroy)>;

Session open(amd_model* model) {
    amd_session* raw = nullptr;
    if (amd_session_create(model, &raw) != AMD_OK) throw std::runtime_error("Falha ao preparar sessão AMD.");
    return Session(raw, amd_session_destroy);
}

void print(std::string_view file, const amd_snapshot& state, int status) {
    std::cout << '"';
    for (char c : file) {
        if (c == '"') std::cout << '"';
        std::cout << c;
    }
    std::cout << "\"," << unsigned(state.label) << ',' << unsigned(state.reason) << ','
              << state.decision_samples << ',' << state.packets_processed << ',' << state.rejected
              << ',' << status << '\n';
}

#ifdef SILERO_EXPERIMENT_BATCH
int run_batched(amd_model* model, char** files, int count
#ifdef AMD_EXPERIMENT_REUSE_SESSION
                , bool reset_check, unsigned width_limit = AMD_BATCH_MAX_SESSIONS
#endif
) {
    if (count < 1) return 2;
#ifdef AMD_EXPERIMENT_REUSE_SESSION
    const unsigned width = std::min<unsigned>(width_limit, count);
#else
    const unsigned width = std::min<unsigned>(AMD_BATCH_MAX_SESSIONS, count);
#endif
    const std::unique_ptr<amd_batch, decltype(&amd_batch_destroy)> batch(amd_batch_create(model, width), amd_batch_destroy);
    if (!batch) return 1;
#ifdef AMD_EXPERIMENT_REUSE_SESSION
    std::vector<Session> pool;
    pool.reserve(width);
    std::vector<char*> input_order;
    if (reset_check) {
        if (width != 1 && count > static_cast<int>(width)) return 2;
        input_order.assign(files + 1, files + count);
        input_order.push_back(files[0]);
        input_order.insert(input_order.end(), files, files + count);
        files = input_order.data();
    }
    const int skip = reset_check ? count : 0;
    count += skip;
#endif
    struct Call {
        hybrid::Wav audio;
        ReplayFlags flags;
#ifdef AMD_EXPERIMENT_REUSE_SESSION
        amd_session* session;
        amd_snapshot state{};
        Call(const char* path, amd_session* ready) : audio(path), flags(path), session(ready) {}
        amd_session* handle() const noexcept { return session; }
#else
        Session session;
        amd_snapshot state{};
        Call(const char* path, amd_model* model) : audio(path), flags(path), session(open(model)) {}
        amd_session* handle() const noexcept { return session.get(); }
#endif
    };
    std::vector<Call> calls;
    calls.reserve(width);
    for (int begin = 0; begin < count;) {
        const auto size = std::min<unsigned>(width, count - begin);
        calls.clear();
        for (unsigned i = 0; i < size; ++i) {
#ifdef AMD_EXPERIMENT_REUSE_SESSION
            if (pool.size() == i) pool.push_back(open(model));
            else if (amd_session_reset(pool[i].get()) != AMD_OK) return 1;
            calls.emplace_back(files[begin+i], pool[i].get());
#else
            calls.emplace_back(files[begin+i], model);
#endif
        }
        while (true) {
            std::array<amd_session*, AMD_BATCH_MAX_SESSIONS> active;
            unsigned active_count = 0;
            for (auto& call : calls) {
                if (call.state.complete) continue;
                hybrid::Packet packet;
                const auto index = (call.audio.samples() - call.audio.remaining()) / AMD_PACKET_SAMPLES;
                const auto n = call.audio.read(packet, packet.size());
                auto* session = call.handle();
                const auto status = n == packet.size() ? call.flags.submit(session, packet.data(), index)
                                                       : amd_session_finish(session, packet.data(), n);
                if (status != AMD_OK) return 1;
                active[active_count++] = session;
            }
            if (!active_count) break;
            // Match independently drained sessions for regression. The cadenced bench shares 16 tokens.
            unsigned budget = active_count * 8;
            const auto status = amd_batch_tick(batch.get(), active.data(), active_count, &budget);
            if (status != AMD_OK && status != AMD_DONE) return 1;
            for (auto& call : calls) amd_session_snapshot(call.handle(), &call.state);
        }
#ifdef AMD_EXPERIMENT_REUSE_SESSION
        if (begin < skip) {
            begin += size;
            continue;
        }
#endif
        for (unsigned i = 0; i < size; ++i) print(files[begin+i], calls[i].state, AMD_DONE);
        begin += size;
    }
    return 0;
}
#endif
}

int main(int argc, char** argv) {
    if (argc < 5) {
        std::cerr << "amd-wav LAB_ROOT MODELO_ONNX RUNTIME_OU_HIFEN "
#ifdef SILERO_EXPERIMENT_BATCH
                     "[--batch] "
#endif
                     "CHAMADA.wav [CHAMADA.wav ...]\n";
        return 2;
    }
    amd_model* raw_model = nullptr;
    const auto runtime = std::string_view(argv[3]) == "-" ? nullptr : argv[3];
    if (amd_model_create(argv[1], argv[2], runtime, &raw_model) != AMD_OK) {
        std::cerr << "Falha ao preparar modelo AMD.\n";
        return 1;
    }
    const std::unique_ptr<amd_model, decltype(&amd_model_destroy)> model(raw_model, amd_model_destroy);
    std::cout << "file,label,reason,decision_samples,packets_processed,rejected,status\n";
    try {
#ifdef SILERO_EXPERIMENT_BATCH
#ifdef AMD_EXPERIMENT_REUSE_SESSION
        const auto mode = std::string_view(argv[4]);
        if (mode == "--batch" || mode == "--batch-reset-check")
            return run_batched(model.get(), argv + 5, argc - 5, mode == "--batch-reset-check");
        if (mode == "--batch-one-reset-check")
            return run_batched(model.get(), argv + 5, argc - 5, true, 1);
#else
        if (std::string_view(argv[4]) == "--batch") return run_batched(model.get(), argv + 5, argc - 5);
#endif
#endif
        for (int i = 4; i < argc; ++i) {
            hybrid::Wav audio(argv[i]);
            const ReplayFlags flags(argv[i]);
            auto session = open(model.get());
            amd_snapshot state{};
            hybrid::Packet packet{};
            int status = AMD_OK;
            while (!state.complete) {
                const auto index = (audio.samples() - audio.remaining()) / AMD_PACKET_SAMPLES;
                const auto samples = audio.read(packet, packet.size());
                status = samples == packet.size() ? flags.submit(session.get(), packet.data(), index)
                         : amd_session_finish(session.get(), packet.data(), samples);
                if (status >= AMD_OK) status = amd_session_work(session.get(), nullptr);
                amd_session_snapshot(session.get(), &state);
                if (status < AMD_OK || (!samples && !state.complete)) break;
            }
            print(argv[i], state, status);
            if (!state.complete || status < AMD_OK) return 1;
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
