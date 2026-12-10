#pragma once

#include "pause.hpp"
#ifdef AMD_PROFILE_STAGES
#include "cpu_stages.hpp"
#endif

namespace reliability {
using silero::Candidate;
constexpr Sample ms(Sample n) { return n * 8; }

// Use periodicity, rather than purity at one Fourier bin, so a signal
// composed of harmonics of a fixed waveform is still measurable.
struct Periodic {
    unsigned lag = 0;
    double correlation = 0;
};

inline Periodic periodic(const std::array<std::int16_t, 160>& pcm) {
#ifdef AMD_PROFILE_STAGES
    amd_cpu_stages::Span cpu(amd_cpu_stages::Periodicity);
#endif
    double mean = 0;
    for (auto x : pcm) mean += x;
    mean /= pcm.size();
    std::array<double, 160> centered;
    double energy = 0;
    for (unsigned i = 0; i < pcm.size(); ++i) {
        centered[i] = pcm[i] - mean;
        energy += centered[i]*centered[i];
    }
    if (energy < 140.*140.*pcm.size()) return {};
    Periodic best;
    for (unsigned lag = 12; lag <= 54; ++lag) {
        double aa = 0, bb = 0, ab = 0;
        for (unsigned i = lag; i < pcm.size(); ++i) {
            const auto a = centered[i], b = centered[i-lag];
            aa += a*a;
            bb += b*b;
            ab += a*b;
        }
        const double correlation = aa*bb > 0 ? ab/std::sqrt(aa*bb) : 0;
        if (correlation > best.correlation + .002)
            best = {lag, correlation};
    }
    return best;
}

struct Probe {
    reliability::HighPassLevel level;
    reliability::PauseVote pause;
    std::optional<Candidate> last, before_last;
    unsigned completed = 0, run = 0, lag = 0, terminal_lag = 0;
    bool early_pause_started = false;
#ifdef RELIABILITY_REFINED
    bool early_contact = false, pause_after_contact = false;
#endif
    bool turned = false, separate_turns = false;
#ifdef RELIABILITY_REFINED
    bool stable_turns = false;
#endif
    std::optional<Sample> baseline, terminal, terminal_start;
    std::optional<Candidate> decisive;

    void observe(const std::optional<Candidate>& closed, const std::optional<Candidate>& active,
                 std::optional<Sample> machine) {
        // Inspect the vote against only turns finished before its own candidate.
        if (!baseline && machine) {
            baseline = machine;
            decisive = closed ? closed : active;
            if (decisive && last && decisive->start >= last->end) {
                const auto early = [](const Candidate& c) {
                    return c.start <= ms(1200) && c.end - c.start <= ms(1200);
                };
                const bool direct_gap = early(*last) && decisive->start - last->end >= ms(800);
                // First short contact, a pause, another completed turn, then a
                // separate stretch. Use the existing 250-ms speech minimum as separation.
                separate_turns = early_pause_started && before_last &&
                                 decisive->start - last->end >= ms(250);
#ifdef RELIABILITY_REFINED
                stable_turns = pause_after_contact && before_last &&
                               decisive->start - last->end >= ms(250);
#endif
                turned = direct_gap || early_pause_started;
            }
        }
        if (closed && closed->end - closed->start >= ms(250) &&
            (!last || closed->start >= last->end)) {
#ifdef RELIABILITY_REFINED
            if (early_contact && last && closed->start - last->end >= ms(800))
                pause_after_contact = true;
            if (closed->start <= ms(1200) && closed->end - closed->start <= ms(1200))
                early_contact = true;
#endif
            if (last && last->start <= ms(1200) && last->end - last->start <= ms(1200) &&
                closed->start - last->end >= ms(800))
                early_pause_started = true;
            before_last = last;
            last = closed;
            ++completed;
        }
    }

    void packet(const std::array<std::int16_t, 160>& pcm, Sample received, const silero::Result& state) {
        if (terminal || !last || !state.probability || *state.probability >= .20f ||
            last->end - last->start >= ms(2000) || received < last->end + ms(60) ||
            received > last->end + ms(4000)) {
            run = 0;
            return;
        }
        const auto repeat = periodic(pcm);
        if (repeat.correlation < .98) {
            run = 0;
            return;
        }
        if (run && repeat.lag != lag) run = 0;
        lag = repeat.lag;
        if (++run >= 10) {
            terminal = received;
            terminal_start = received - ms(200);
            terminal_lag = lag;
        }
    }
};

} // namespace reliability
