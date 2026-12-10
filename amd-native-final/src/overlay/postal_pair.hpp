#pragma once

#include "screening.hpp"

namespace postal_pair {

constexpr unsigned maximum_references = 15;
constexpr unsigned families = 5;
constexpr unsigned short_family = 4;
constexpr std::array<unsigned, families> route_frames{5000 / 40, 5000 / 40, 10000 / 40, 5000 / 40, 3000 / 40};
constexpr unsigned short_gap_frames = 160 / 40;
constexpr unsigned short_first_start = 1000 / 40;
constexpr unsigned maximum_gap = 19; // 760 ms
constexpr unsigned ring = maximum_gap + (3 * screening::max_frames + 1) / 2 + 1;
constexpr unsigned interval_ms = 40;
constexpr unsigned deadline = 10000 / interval_ms;

struct Reference {
    screening::Template first{}, second{};
    unsigned family = 0;
    unsigned source = 0;
};

struct Bank {
    unsigned count = 0;
    std::array<Reference, maximum_references> entries{};
};

struct Hit {
    float score = screening::infinity;
    unsigned a_start = 0, a_end = 0, b_start = 0, b_end = 0;
    unsigned source = 0;
};

class Front {
    tele::Feature previous_{};
    bool pending_ = false, first_valid_ = false;

public:
    enum class Step { Pending, Complete, Missing };

    Step observe(const tele::Feature& next, bool substituted, tele::Feature& output) noexcept {
        if (!pending_) {
            pending_ = true;
            previous_ = next;
            first_valid_ = !substituted;
            return Step::Pending;
        }
        pending_ = false;
        if (substituted || !first_valid_) return Step::Missing;
        for (unsigned d = 0; d < tele::dims; ++d) output[d] = (next[d] + previous_[d]) * .5f;
        return Step::Complete;
    }

};

class Stream {
    struct EntryState {
        screening::Matcher first, second;
        std::array<screening::Match, ring> completed{};
    };

    const Bank& bank_;
    unsigned omit_source_;
    Front front_{};
    std::array<EntryState, maximum_references> states_{};
    std::array<std::array<float, 2>, maximum_references> bounds_{};
    unsigned at_ = 0;

public:
    Stream(const Bank& bank, const float (&limits)[families], unsigned omit_source = 0) noexcept
        : bank_(bank), omit_source_(omit_source) {
        for (unsigned i = 0; i < bank_.count; ++i) {
            const auto& ref = bank_.entries[i];
            // Preserve a margin for both the float product and the final division.
            const float cut = std::nextafter(limits[ref.family], screening::infinity);
            bounds_[i][0] = std::nextafter(cut * ref.first.count, screening::infinity);
            bounds_[i][1] = std::nextafter(cut * ref.second.count, screening::infinity);
        }
    }

    std::array<Hit, families> push(const tele::Feature& feature, bool substituted) noexcept {
        std::array<Hit, families> result{};
        if (at_ >= deadline) return result;
        tele::Feature frame{};
        const auto step = front_.observe(feature, substituted, frame);
        if (step == Front::Step::Pending) return result;
        if (step == Front::Step::Missing) {
            for (unsigned i = 0; i < bank_.count; ++i) {
                if (at_ >= route_frames[bank_.entries[i].family]) continue;
                auto& state = states_[i];
                state.first.erase(at_);
                state.second.erase(at_);
                state.completed[(at_ + 1) % ring] = {};
            }
            ++at_;
            return result;
        }
        for (unsigned i = 0; i < bank_.count; ++i) {
            const auto& ref = bank_.entries[i];
            const bool short_prompt = ref.family == short_family;
            if (ref.source == omit_source_ || at_ >= route_frames[ref.family]) continue;
            auto& state = states_[i];
            const auto a = state.first.push(ref.first, frame, at_, bounds_[i][0]);
            const auto b = state.second.push(ref.second, frame, at_, bounds_[i][1]);
            state.completed[(at_ + 1) % ring] = a;
            if (!std::isfinite(b.score)) continue;
            const unsigned gap = short_prompt ? short_gap_frames : maximum_gap;
            const unsigned earliest = b.start > gap ? b.start - gap : 0;
            auto& winner = result[ref.family];
            if (b.score >= winner.score) continue;
            for (unsigned end = earliest; end <= b.start; ++end) {
                const auto& previous = state.completed[end % ring];
                if (previous.end != end) continue;
                if (short_prompt) {
                    if (previous.start > short_first_start) continue;
                    // Match both halves at comparable relative speaking rates.
                    const unsigned left = (end - previous.start) * ref.second.count;
                    const unsigned right = (at_ + 1 - b.start) * ref.first.count;
                    if (5 * std::min(left, right) < 4 * std::max(left, right)) continue;
                }
                const float score = std::max(previous.score, b.score);
                if (score < winner.score)
                    winner = {score, previous.start, end, b.start, at_ + 1, ref.source};
            }
        }
        ++at_;
        return result;
    }
};

}  // namespace postal_pair
