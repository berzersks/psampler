#pragma once

#include "amd_native_plc.h"
#include <bitset>
#include <fstream>
#include <stdexcept>
#include <string>

class ReplayFlags {
    std::bitset<AMD_WINDOW_SAMPLES / AMD_PACKET_SAMPLES> flags_;

public:
    explicit ReplayFlags(const char* path) {
        std::ifstream input(std::string(path) + ".plc");
        if (!input) throw std::runtime_error("mapa PLC ausente");
        unsigned index;
        while (input >> index) {
            if (index >= flags_.size() || flags_[index]) throw std::runtime_error("mapa PLC inválido");
            flags_.set(index);
        }
        if (!input.eof()) throw std::runtime_error("mapa PLC ilegível");
    }

    int submit(amd_session* session, const std::int16_t* pcm, unsigned index) const {
        // Untagged input still uses the frozen public entry point.
        return flags_.test(index) ? amd_session_submit_tagged(session, pcm, AMD_PCM_SUBSTITUTED)
                                  : amd_session_submit(session, pcm);
    }
};
