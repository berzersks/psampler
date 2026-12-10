#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace silero {

inline constexpr std::size_t sample_rate = 8000;
inline constexpr std::size_t packet_samples = 160;
inline constexpr std::size_t window_samples = 256;

struct Config {
    bool no_normalize = false;
    std::optional<double> max_gain_db = 20.0;
    double classify_threshold = .50;
    double classify_window = 10.0;  // seconds
    double max_speech_ms = 2000.0;
    double min_speech_ms = 250.0;
    double min_silence_ms = 100.0;
    double pad_ms = 30.0;
};

struct Candidate {
    std::uint64_t start;  // Inclusive sample offset, without padding.
    std::uint64_t end;    // Exclusive confirmed end, without padding.
};

struct Result {
    std::uint64_t received = 0;
    std::uint64_t processed = 0;
    std::uint64_t longest = 0;
    std::uint64_t frames = 0;
    std::uint64_t inference_ns = 0;
    std::optional<std::uint64_t> first_machine;
    std::optional<float> probability;
    std::optional<Candidate> active_candidate;
    std::optional<Candidate> closed_candidate;
    bool finished = false;
};

struct Frame {
    std::uint64_t index;  // One-based inference frame.
    std::uint64_t start;
    std::uint64_t end;
    std::uint64_t received;
    float probability;
    float gain;
    bool zero_padded;
    std::uint64_t longest;
    std::optional<std::uint64_t> first_machine;
    std::optional<Candidate> active_candidate;
    std::optional<Candidate> closed_candidate;
};

using Trace = void (*)(void*, const Frame&) noexcept;

class Model {
public:
    Model(const std::string& model_path, const std::string& runtime_library,
          unsigned threads = 1);
    ~Model();
    Model(const Model&) = delete;
    Model& operator=(const Model&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    friend class Stream;
#ifdef SILERO_EXPERIMENT_BATCH
    friend class Batch;
#endif
};

class Stream {
public:
    // The model must outlive its streams. A Stream is used by one caller at a time.
    explicit Stream(const Model& model, Config config = {});
    ~Stream();
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    // Returns true if this call produces the first MACHINE event.
    // An accepted packet of at most 160 PCM samples is observable as a whole.
    // closed_candidate is the raw closure, if any, from the most recent
    // push or first finish; short raw segments can close before qualifying.
    bool push(const std::int16_t* pcm, std::size_t count);
    bool finish();
    const Result& result() const noexcept;
    void set_trace(Trace trace, void* context = nullptr) noexcept;
#ifdef AMD_EXPERIMENT_REUSE_SESSION
    // Quiescent reset retains the model, tensor bindings and trace callback.
    void reset() noexcept;
#endif

#ifdef SILERO_EXPERIMENT_BATCH
    // Drain a staged frame through Batch before accepting another packet.
    // Start EOF with defer_finish, drain the optional frame, then close.
    // A completed close is idempotent; no more input is accepted after EOF starts.
    void defer_packet(const std::int16_t* pcm, std::size_t count);
    void defer_finish();
    void close_deferred();
    bool frame_pending() const noexcept;
#endif

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
#ifdef SILERO_EXPERIMENT_BATCH
    friend class Batch;
#endif
};

#ifdef SILERO_EXPERIMENT_BATCH
// Single worker. Owner prepares all tensor bindings before serving any stream.
class Batch {
public:
    static constexpr unsigned capacity = 32;
    explicit Batch(const Model& model);
    ~Batch();
    // Accepts distinct pending streams of this model. Invalid lanes are left
    // pending. A runtime error closes all lanes in the submitted batch.
    void run(Stream* const* streams, unsigned count);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
#endif

}  // namespace silero
