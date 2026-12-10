#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>

namespace hybrid_phonetic {

using Block = std::array<std::int16_t, 160>;

enum class Kind : std::uint8_t { None, Postal, Menu };

struct Result {
    bool confirmed = false;
    Kind kind = Kind::None;
    std::string_view expression;  // Backed by Model, valid while it is alive.
    double score = 0;              // Logistic transform of the frozen lexical margin.
    double context_score = 0;      // Sustained score of the frozen context model.
    std::uint64_t begin_ms = 0;    // Estimated start of the accepted acoustic window.
    std::uint64_t end_ms = 0;      // End of the last active packet in that window.
    std::uint64_t ready_ms = 0;    // First packet at which both kinds of evidence were available.
    std::uint64_t context_ms = 0;  // Packet at which the context model committed.
};

class Model {
public:
    explicit Model(const std::filesystem::path& lab_root, int fold = 0);
    ~Model();
    Model(const Model&) = delete;
    Model& operator=(const Model&) = delete;

private:
    friend class Stream;
    struct Impl;
    const std::unique_ptr<const Impl> impl_;
};

class Stream {
public:
    explicit Stream(const Model& model);
    ~Stream();
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    // Feed consecutive 20 ms mono 8 kHz packets. The first packet ends at local 20 ms.
    // A confirmed result is returned only on the packet that creates it.
    Result push(const Block& pcm) noexcept;
    const Result& result() const noexcept;
    void reset() noexcept;
#ifdef HYBRID_RELEASE_FINISHED_PHONETIC
    bool finished() const noexcept;
#endif

private:
    struct Impl;
    const std::unique_ptr<Impl> impl_;
};

} // namespace hybrid_phonetic
