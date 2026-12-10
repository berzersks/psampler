#pragma once

#include "hybrid.hpp"
#include <atomic>

namespace hybrid {
// Single RTP producer and detector worker. The producer never waits for
// inference. A rejected block is explicit, so the caller can end a
// discontinuous stream instead of joining speech across missing audio.
class Ingress {
public:
    struct Entry {
        Packet pcm{};
        unsigned samples = 0;
        bool substituted = false;
    };
    static constexpr unsigned capacity = 8;

private:
    static_assert(std::atomic<unsigned>::is_always_lock_free);
    std::array<Entry, capacity> ring_{};
    alignas(64) std::atomic<unsigned> written_{0};
    alignas(64) std::atomic<unsigned> read_{0};

public:
    bool submit(const std::int16_t* pcm, unsigned samples, bool substituted = false) noexcept {
        if (!pcm || !samples || samples > packet_samples) return false;
        const unsigned pos = written_.load(std::memory_order_relaxed);
        if (pos - read_.load(std::memory_order_acquire) == capacity) return false;
        auto& entry = ring_[pos % capacity];
        std::copy_n(pcm, samples, entry.pcm.begin());
        entry.samples = samples;
        entry.substituted = substituted;
        written_.store(pos + 1, std::memory_order_release);
        return true;
    }

    bool take(Entry& entry) noexcept {
        const unsigned pos = read_.load(std::memory_order_relaxed);
        if (pos == written_.load(std::memory_order_acquire)) return false;
        entry = ring_[pos % capacity];
        read_.store(pos + 1, std::memory_order_release);
        return true;
    }

    unsigned pending() const noexcept {
        const auto first = read_.load(std::memory_order_acquire);
        const auto last = written_.load(std::memory_order_acquire);
        return std::min(last - first, capacity);
    }

    void clear_quiescent() noexcept {
        read_.store(0, std::memory_order_relaxed);
        written_.store(0, std::memory_order_relaxed);
    }
};
}
