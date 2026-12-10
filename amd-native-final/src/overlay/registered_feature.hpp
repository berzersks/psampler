#pragma once

#include "registration_bank.hpp"
#include "truncated_lane.hpp"

#include <array>
#include <cmath>
#include <optional>

namespace screening::registered {
inline constexpr float registered_cut = 0.940187f;

class Session {
    Sequence base_{operational::reference_bank,
                   {operational::name_reason_ceiling,
                    std::max(operational::name_reason_ceiling, operational::reason_availability_ceiling),
                    operational::reason_availability_ceiling}};
    std::optional<std::array<Sequence, 3>> known_;
    bool washout_ = false;
    truncated::FeatureLane truncated_;
    static constexpr unsigned supplement_packets = 6500 / 20;
    unsigned packet_clock_ = 0;

    bool supplement_active() noexcept {
        if (packet_clock_ >= supplement_packets) return false;
        ++packet_clock_;
        return true;
    }

    static float ceiling(float base) noexcept {
        return std::nextafter(base * std::nextafter(registered_cut, infinity), infinity);
    }

    void fresh() noexcept {
        using namespace registered_banks;
        const auto ab = ceiling(operational::name_reason_ceiling);
        const auto bc = ceiling(operational::reason_availability_ceiling);
        const std::array<float, 3> caps{ab, std::max(ab, bc), bc};
        known_.emplace(std::array<Sequence, 3>{Sequence{bank_0, caps}, Sequence{bank_1, caps}, Sequence{bank_2, caps}});
    }

public:
    Session() noexcept { fresh(); }

    void substituted() noexcept {
        base_.erase();
        if (!supplement_active()) return;
        fresh();
        washout_ = true;
        truncated_.substituted();
    }

    bool push_feature(const tele::Feature& feature) noexcept {
        const bool enable_supplement = supplement_active();
        const auto old = base_.push(feature);
        if (old.name_reason.score <= operational::name_reason_ceiling ||
            old.reason_availability.score <= operational::reason_availability_ceiling) return true;
        if (!enable_supplement) return false;
        const bool accepts_truncated = truncated_.cost(feature) <= 1.f;
        if (washout_) {
            washout_ = false;
            return false;
        }
        if (accepts_truncated) return true;
        for (auto& bank : *known_) {
            const auto hit = bank.push(feature);
            if (hit.name_reason.score / operational::name_reason_ceiling <= registered_cut ||
                hit.reason_availability.score / operational::reason_availability_ceiling <= registered_cut) return true;
        }
        return false;
    }
};

}  // namespace screening::registered
