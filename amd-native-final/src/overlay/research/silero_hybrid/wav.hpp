#pragma once

#include "hybrid.hpp"
#include <cstring>
#include <filesystem>
#include <fstream>

namespace hybrid {
class Wav {
    std::ifstream input_;
    std::uint64_t samples_ = 0, remaining_ = 0;

    static unsigned le16(const unsigned char* p) noexcept {
        return unsigned(p[0]) | (unsigned(p[1]) << 8);
    }
    static std::uint32_t le32(const unsigned char* p) noexcept {
        return le16(p) | (std::uint32_t(le16(p + 2)) << 16);
    }
    void read_exact(unsigned char* output, unsigned bytes) {
        if (!input_.read(reinterpret_cast<char*>(output), bytes))
            throw std::runtime_error("WAV truncado");
    }

public:
    explicit Wav(const std::filesystem::path& file) : input_(file, std::ios::binary) {
        unsigned char header[16];
        read_exact(header, 12);
        if (std::memcmp(header, "RIFF", 4) || std::memcmp(header + 8, "WAVE", 4))
            throw std::runtime_error("esperado WAV RIFF");
        std::uint64_t container = le32(header + 4);
        if (container < 4) throw std::runtime_error("RIFF inválido");
        // Validate the declared RIFF extent without reading unconsumed audio.
        input_.seekg(0, std::ios::end);
        if (!input_ || input_.tellg() < static_cast<std::streamoff>(container + 8))
            throw std::runtime_error("WAV truncado");
        input_.seekg(12);
        container -= 4;
        bool format = false;
        while (container >= 8) {
            read_exact(header, 8);
            const auto length = le32(header + 4);
            const auto padded = std::uint64_t(length) + (length & 1);
            if (padded > container - 8) throw std::runtime_error("chunk WAV inválido");
            container -= padded + 8;
            if (!std::memcmp(header, "data", 4)) {
                if (!format || length % 2) throw std::runtime_error("dados PCM16 inválidos");
                samples_ = remaining_ = length / 2;
                return;
            }
            auto skip = padded;
            if (!std::memcmp(header, "fmt ", 4)) {
                if (length < 16) throw std::runtime_error("fmt WAV inválido");
                read_exact(header, 16);
                if (le16(header) != 1 || le16(header + 2) != 1 || le32(header + 4) != sample_rate ||
                    le16(header + 12) != 2 || le16(header + 14) != 16)
                    throw std::runtime_error("esperado WAV PCM16 mono 8 kHz");
                format = true;
                skip -= 16;
            }
            input_.seekg(static_cast<std::streamoff>(skip), std::ios::cur);
            if (!input_) throw std::runtime_error("WAV truncado");
        }
        throw std::runtime_error("WAV sem dados");
    }

    std::uint64_t samples() const noexcept { return samples_; }
    std::uint64_t remaining() const noexcept { return remaining_; }
    unsigned read(Packet& packet, std::uint64_t observation_remaining) {
        const auto n = static_cast<unsigned>(std::min({std::uint64_t(packet.size()), remaining_,
                                                       observation_remaining}));
        unsigned char bytes[2 * packet_samples];
        if (n) read_exact(bytes, 2*n);
        for (unsigned i = 0; i < n; ++i) packet[i] = static_cast<std::int16_t>(le16(bytes + 2*i));
        remaining_ -= n;
        return n;
    }
};
}
