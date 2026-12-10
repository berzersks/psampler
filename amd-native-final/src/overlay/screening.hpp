#pragma once

#include "/lab/research/operational_calibration/terminal-and-plc/build/matcher/normalization/bounded_front.hpp"

#include <array>
#include <limits>

namespace screening {

constexpr unsigned max_templates = 12;
constexpr unsigned max_frames = 110;
constexpr unsigned largest_gap = 75;
constexpr unsigned min_frames = 12;
constexpr float infinity = std::numeric_limits<float>::infinity();

enum class Anchor : unsigned { Name, Reason, Availability };
enum class PairPolicy : unsigned { Worst, Balanced };

struct Template {
    Anchor anchor{};
    unsigned count = 0;
    std::array<tele::Feature, max_frames> frames{};
};

struct Bank {
    unsigned count = 0;
    std::array<Template, max_templates> templates{};
};

struct Match {
    float score = infinity;
    unsigned start = 0, end = 0;
};

struct Pair {
    float score = infinity;
    Match first, second;
    explicit operator bool() const { return std::isfinite(score); }
};

struct Evidence {
    Pair name_reason, reason_availability;
};

inline float distance(const tele::Feature& query, const tele::Feature& ref) noexcept {
    float sum = 0;
    for (unsigned k = 1; k < 12; ++k) {
        const float d = query[k] - ref[k];
        sum += d * d;
    }
    return sum / 11.f;
}

class Matcher {
    struct Cell { float cost = infinity; unsigned start = 0, observed = 0; };
    std::array<Cell, max_frames + 1> cells_{};
    unsigned frontier_ = 0;

public:
    Match push(const Template& entry, const tele::Feature& sample, unsigned at, float bound = infinity) noexcept {
        constexpr float step_cost = .035f;

        unsigned last_live = 0;
        // The furthest live predecessor can move by at most two template frames.
        // Any column beyond both of those steps remains unreachable.
        for (unsigned j = std::min(entry.count, frontier_ + 2); j > 0; --j) {
            auto winner = cells_[j - 1];
            const auto hold = cells_[j];
            if (hold.cost + step_cost < winner.cost) {
                winner = {hold.cost + step_cost, hold.start, hold.observed};
            }
            if (j > 2) {
                const auto skip = cells_[j - 2];
                const float predecessor = skip.cost + step_cost;
                if (predecessor < winner.cost && predecessor <= bound) {
                    const float two_frames = predecessor + distance(sample, entry.frames[j - 2]);
                    if (two_frames < winner.cost) winner = {two_frames, skip.start, skip.observed};
                }
            }
            if (winner.cost <= bound) winner.cost += distance(sample, entry.frames[j - 1]);
            if (winner.cost > bound) winner = {};
            ++winner.observed;
            if (at + 1 - winner.start > (3 * j + 1) / 2) winner = {};
            cells_[j] = winner;
            if (!last_live && std::isfinite(winner.cost)) last_live = j;
        }
        frontier_ = last_live;
        cells_[0] = {0.f, at + 1};
        const auto candidate = cells_[entry.count];
        const unsigned length = candidate.observed;
        if (length * 5 < entry.count * 3) return {};
        return {candidate.cost / float(entry.count), candidate.start, at + 1};
    }

    void erase(unsigned at) noexcept { cells_[0] = {0.f, at + 1}; }

    Matcher() noexcept { cells_[0] = {0, 0}; }
};

class Sequence {
    const Bank& bank_;
    PairPolicy policy_;
    std::array<Matcher, max_templates> state_{};
    std::array<float, max_templates> bounds_{};
    std::array<Match, largest_gap + (3 * max_frames + 1) / 2 + 1> names_{}, reasons_{};
    unsigned at_ = 0;

    template<class Ring>
    static Pair ordered(const Ring& earlier, const Match& later,
                        unsigned min_gap, unsigned max_gap, PairPolicy policy) noexcept {
        Pair result;
        if (!std::isfinite(later.score) || later.start < min_gap) return result;
        const unsigned latest = later.start - min_gap;
        const unsigned first = latest > max_gap - min_gap ? latest - (max_gap - min_gap) : 0;
        for (unsigned end = first; end <= latest; ++end) {
            const auto& possible = earlier[end % earlier.size()];
            if (possible.end != end) continue;
            float score = std::max(possible.score, later.score);
            if (policy == PairPolicy::Balanced) {
                const float mean = (possible.score + later.score) * .5f;
                score = std::max(mean, score / 1.27f);
            }
            if (score < result.score) result = {score, possible, later};
        }
        return result;
    }

public:
    explicit Sequence(const Bank& bank, PairPolicy policy = PairPolicy::Worst) noexcept

        : Sequence(bank, {infinity, infinity, infinity}, policy) {}

    Sequence(const Bank& bank, const std::array<float, 3>& caps,
             PairPolicy policy = PairPolicy::Worst) noexcept : bank_(bank), policy_(policy) {
        for (unsigned i = 0; i < bank_.count; ++i) {
            const auto& item = bank_.templates[i];
            const auto cap = std::nextafter(caps[static_cast<unsigned>(item.anchor)], infinity);
            bounds_[i] = std::nextafter(cap * item.count, infinity);
        }
    }

    void erase() noexcept {
        for (auto& matcher : state_) matcher.erase(at_);
        const auto end = ++at_;
        names_[end % names_.size()] = {};
        reasons_[end % reasons_.size()] = {};
    }

    Evidence push(const tele::Feature& feature) noexcept {
        std::array<Match, 3> best;
        for (unsigned i = 0; i < bank_.count; ++i) {
            const auto& entry = bank_.templates[i];
            auto& winner = best[static_cast<unsigned>(entry.anchor)];
            const auto candidate = state_[i].push(entry, feature, at_, bounds_[i]);
            if (candidate.score < winner.score) winner = candidate;
        }
        const auto end = ++at_;
        const auto name = best[0];
        const auto reason = best[1];
        const auto availability = best[2];
        names_[end % names_.size()] = name;
        reasons_[end % reasons_.size()] = reason;
        return {ordered(names_, reason, 1, 54, policy_),
                ordered(reasons_, availability, 6, largest_gap, policy_)};
    }
};

}  // namespace screening
