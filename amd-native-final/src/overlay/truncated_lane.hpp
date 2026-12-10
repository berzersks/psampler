#pragma once

#include "truncation_bank.hpp"
#include "screening_asset.hpp"
#include <utility>

namespace screening::truncated {

class Donor {
    const Bank& bank_;
    Matcher conditional_, available_;
    static constexpr unsigned gap_ = 20;
    std::array<Match, gap_ + (3 * max_frames + 1) / 2 + 1> history_{};
    unsigned at_ = 0;
    float conditional_bound_;
    float available_bound_;

    static float bound(unsigned frames) noexcept {
        const float cut = std::nextafter(operational::reason_availability_ceiling, infinity);
        return std::nextafter(cut * frames, infinity);
    }

public:
    explicit Donor(const Bank& bank) noexcept
        : bank_(bank), conditional_bound_(bound(bank.templates[0].count)), available_bound_(bound(bank.templates[1].count)) {}

    void reset() noexcept {
        conditional_ = {};
        available_ = {};
        history_ = {};
        at_ = 0;
    }

    float push(const tele::Feature& f) noexcept {
        const auto d = conditional_.push(bank_.templates[0], f, at_, conditional_bound_);
        const auto c = available_.push(bank_.templates[1], f, at_, available_bound_);
        ++at_;
        history_[at_ % history_.size()] = d;
        float score = infinity;
        if (c.score > operational::reason_availability_ceiling) return score;
        const auto from = c.start > gap_ ? c.start - gap_ : 0;
        for (auto end = from; end <= c.start; ++end) {
            const auto& prior = history_[end % history_.size()];
            if (prior.end != end || prior.score > operational::reason_availability_ceiling) continue;
            score = std::min(score, std::max(c.score, prior.score));
        }
        return score / operational::reason_availability_ceiling;
    }
};

class FeatureLane {
    template <std::size_t... Indices>
    static std::array<Donor, sizeof...(Indices)> make(std::index_sequence<Indices...>) noexcept {
        return std::array<Donor, sizeof...(Indices)>{{Donor{*truncated_banks::banks[Indices]}...}};
    }

    std::array<Donor, truncated_banks::banks.size()> states_ =
        make(std::make_index_sequence<truncated_banks::banks.size()>{});
    bool washout_ = false;

public:
    void reset() noexcept {
        for (auto& donor : states_) donor.reset();
        washout_ = false;
    }

    void substituted() noexcept {
        reset();
        washout_ = true;
    }

    float cost(const tele::Feature& sample, unsigned omit = unsigned(-1)) noexcept {
        if (washout_) {
            washout_ = false;
            return infinity;
        }
        float score = infinity;
        for (unsigned n = 0; n < states_.size(); ++n) {
            if (n != omit) score = std::min(score, states_[n].push(sample));
        }
        return score;
    }
};
}
