#pragma once

#include "bounded_front.hpp"

#include <iomanip>
#include <istream>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace tele {

enum Phone : int {
    silence_phone,
    a_phone, e_phone, i_phone, o_phone, u_phone,
    nasal_a_phone, nasal_e_phone, nasal_i_phone, nasal_o_phone, nasal_u_phone,
    p_phone, b_phone, t_phone, d_phone, k_phone, g_phone,
    f_phone, v_phone, s_phone, z_phone, sh_phone, zh_phone,
    m_phone, n_phone, nh_phone, l_phone, lh_phone, r_phone, rh_phone,
    j_phone, w_phone,
    phone_count
};

constexpr int phone_states(int phone) noexcept { return phone == silence_phone ? 1 : 3; }
constexpr int state_id(int phone, int phase) noexcept {
    return phone == silence_phone ? 0 : 1 + (phone - 1) * 3 + phase;
}
inline constexpr int state_count = 1 + (phone_count - 1) * 3;
using PhoneCosts = std::array<float, state_count>;

namespace phone_detail {

inline char32_t portuguese_lower(char32_t letter) noexcept {
    if (letter >= U'A' && letter <= U'Z') return letter + (U'a' - U'A');
    if (letter >= 0x00c0 && letter <= 0x00de && letter != 0x00d7) return letter + 32;
    return letter;
}

inline char32_t read_codepoint(std::string_view text, std::size_t& at) noexcept {
    const unsigned byte = static_cast<unsigned char>(text[at++]);
    if (byte < 0x80) return byte;
    if (byte >= 0xc2 && byte <= 0xc3 && at < text.size()) {
        const unsigned next = static_cast<unsigned char>(text[at]);
        if ((next & 0xc0) == 0x80) {
            ++at;
            return ((byte & 0x1f) << 6) | (next & 0x3f);
        }
    }
    return 0;
}

inline char32_t base_letter(char32_t letter) noexcept {
    switch (letter) {
    case U'á': case U'à': case U'â': case U'ã': case U'ä': return U'a';
    case U'é': case U'è': case U'ê': case U'ë': return U'e';
    case U'í': case U'ì': case U'î': case U'ï': return U'i';
    case U'ó': case U'ò': case U'ô': case U'õ': case U'ö': return U'o';
    case U'ú': case U'ù': case U'û': case U'ü': return U'u';
    case U'ç': return U'c';
    default: return letter;
    }
}

inline bool vowel(char32_t letter) noexcept {
    const char32_t base = base_letter(letter);
    return base == U'a' || base == U'e' || base == U'i' || base == U'o' || base == U'u';
}

inline bool soft_vowel(char32_t letter) noexcept {
    const char32_t base = base_letter(letter);
    return base == U'e' || base == U'i';
}

inline int vowel_phone(char32_t letter, bool nasal, bool unstressed_final) noexcept {
    switch (base_letter(letter)) {
    case U'a': return nasal ? nasal_a_phone : a_phone;
    case U'e': return nasal ? nasal_e_phone : unstressed_final ? i_phone : e_phone;
    case U'i': return nasal ? nasal_i_phone : i_phone;
    case U'o': return nasal ? nasal_o_phone : unstressed_final ? u_phone : o_phone;
    case U'u': return nasal ? nasal_u_phone : u_phone;
    default: return silence_phone;
    }
}

inline void pronounce_word(std::u32string_view word, std::vector<int>& out) {
    const auto at = [&](std::size_t i) { return i < word.size() ? word[i] : U'\0'; };
    for (std::size_t i = 0; i < word.size(); ++i) {
        const auto letter = word[i];
        const auto next = at(i + 1);
        const auto after = at(i + 2);
        const auto previous = i > 0 ? at(i - 1) : U'\0';

        if (vowel(letter)) {
            const bool coda = (next == U'm' || next == U'n') && !vowel(after) &&
                              (next != U'n' || after != U'h');
            const bool nasal = letter == U'ã' || letter == U'õ' || coda;
            const bool final = (next == U'\0' || (next == U's' && after == U'\0')) &&
                               letter == base_letter(letter);
            out.push_back(vowel_phone(letter, nasal, final));
            if (coda && after == U'\0' && next == U'm') {
                if (letter == U'a') out.push_back(w_phone);
                if (letter == U'e') out.push_back(j_phone);
            }
            if (coda) ++i;
            continue;
        }

        switch (letter) {
        case U'p': out.push_back(p_phone); break;
        case U'b': out.push_back(b_phone); break;
        case U't': out.push_back(t_phone); break;
        case U'd': out.push_back(d_phone); break;
        case U'k': out.push_back(k_phone); break;
        case U'f': out.push_back(f_phone); break;
        case U'v': out.push_back(v_phone); break;
        case U'm': out.push_back(m_phone); break;
        case U'w': out.push_back(w_phone); break;
        case U'y': out.push_back(i_phone); break;
        case U'j': out.push_back(zh_phone); break;
        case U'z': out.push_back(z_phone); break;
        case U'ç': out.push_back(s_phone); break;
        case U'q':
            out.push_back(k_phone);
            if (next == U'u' && soft_vowel(after)) ++i;
            break;
        case U'g':
            out.push_back(soft_vowel(next) ? zh_phone : g_phone);
            if (next == U'u' && soft_vowel(after)) ++i;
            break;
        case U'c':
            out.push_back(next == U'h' ? sh_phone : soft_vowel(next) ? s_phone : k_phone);
            if (next == U'h') ++i;
            break;
        case U's':
            out.push_back(vowel(previous) && vowel(next) ? z_phone : s_phone);
            if (next == U's' || (next == U'c' && soft_vowel(after))) ++i;
            break;
        case U'x':
            // Common native patterns. Loanwords and orthographic exceptions
            // need a pronunciation dictionary.
            if (i == 1 && base_letter(previous) == U'e' && vowel(next)) {
                out.push_back(z_phone);
            } else if (next == U'c' && soft_vowel(after)) {
                out.push_back(s_phone);
                ++i;
            } else {
                out.push_back(sh_phone);
            }
            break;
        case U'r':
            out.push_back(i == 0 || next == U'r' || previous == U'n' ||
                          previous == U'l' || previous == U's' ? rh_phone : r_phone);
            if (next == U'r') ++i;
            break;
        case U'l':
            out.push_back(next == U'h' ? lh_phone : vowel(next) ? l_phone : w_phone);
            if (next == U'h') ++i;
            break;
        case U'n':
            out.push_back(next == U'h' ? nh_phone : n_phone);
            if (next == U'h') ++i;
            break;
        default: break;
        }
    }
}

}  // namespace phone_detail

// Optional silence is a skippable state at word boundaries and clip edges.
inline std::vector<int> pronunciation(std::string_view text, bool optional_silence = false) {
    std::vector<int> phones;
    std::u32string word;
    auto append_word = [&] {
        if (word.empty()) return;
        if (optional_silence && (phones.empty() || phones.back() != silence_phone)) {
            phones.push_back(silence_phone);
        }
        phone_detail::pronounce_word(word, phones);
        word.clear();
    };
    for (std::size_t i = 0; i < text.size();) {
        const auto letter = phone_detail::portuguese_lower(phone_detail::read_codepoint(text, i));
        const auto base = phone_detail::base_letter(letter);
        if (base >= U'a' && base <= U'z') word.push_back(letter);
        else append_word();
    }
    append_word();
    if (optional_silence && !phones.empty() && phones.back() != silence_phone) {
        phones.push_back(silence_phone);
    }
    return phones;
}

struct PhoneTrainingExample {
    std::vector<Feature> frames;
    std::vector<int> phones;
};

struct PhoneAlignment {
    std::vector<int> states;
    float mean_cost = std::numeric_limits<float>::infinity();
};

struct PhoneFit {
    std::size_t examples = 0;
    std::size_t aligned = 0;
    std::size_t frames = 0;
    int iterations = 0;
};

class PhoneAcoustic {
public:
    float cost(int state, const Feature& feature) const noexcept {
        if (!trained_ || state < 0 || state >= state_count) {
            return std::numeric_limits<float>::infinity();
        }
        return emission(state, feature);
    }

    PhoneCosts costs(const Feature& feature) const noexcept {
        PhoneCosts out;
        if (!trained_) {
            out.fill(std::numeric_limits<float>::infinity());
            return out;
        }
        for (int state = 0; state < state_count; ++state) out[state] = emission(state, feature);
        return out;
    }

    PhoneAlignment align(const PhoneTrainingExample& example) const {
        if (!trained_ || example.frames.empty()) return {};
        const auto nodes = make_nodes(example.phones);
        if (nodes.empty() || nodes.size() >= no_predecessor ||
            example.frames.size() > std::vector<std::uint16_t>().max_size() / nodes.size()) return {};

        const auto unreachable = std::numeric_limits<float>::infinity();
        std::vector<float> previous(nodes.size(), unreachable);
        std::vector<float> current(nodes.size(), unreachable);
        std::vector<std::uint16_t> back(nodes.size() * example.frames.size(), no_predecessor);

        const auto initial = costs(example.frames.front());
        previous[0] = initial[nodes.front().state];
        if (nodes.size() > 1 && nodes.front().phone == silence_phone) {
            previous[1] = initial[nodes[1].state];
        }
        for (std::size_t t = 1; t < example.frames.size(); ++t) {
            const auto observations = costs(example.frames[t]);
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                float best = previous[i];
                std::size_t winner = i;
                float skip_penalty = 0;
                for (std::size_t from = i; from > 0;) {
                    --from;
                    const float candidate = previous[from] + .025f + skip_penalty;
                    if (candidate < best) {
                        best = candidate;
                        winner = from;
                    }
                    const auto& skipped = nodes[from];
                    if (skipped.phone != silence_phone) {
                        if (skipped.phase == 0) break;
                        skip_penalty += .12f;
                    }
                }
                current[i] = best + observations[nodes[i].state];
                back[t * nodes.size() + i] = static_cast<std::uint16_t>(winner);
            }
            previous.swap(current);
        }

        float best = unreachable;
        std::size_t winner = nodes.size();
        float skip_penalty = 0;
        for (std::size_t i = nodes.size(); i > 0;) {
            --i;
            if (previous[i] + skip_penalty < best) {
                best = previous[i] + skip_penalty;
                winner = i;
            }
            if (nodes[i].phone != silence_phone) {
                if (nodes[i].phase == 0) break;
                skip_penalty += .12f;
            }
        }
        if (winner == nodes.size()) return {};
        PhoneAlignment out;
        out.states.resize(example.frames.size());
        out.mean_cost = best / example.frames.size();
        for (std::size_t t = example.frames.size(); t > 0;) {
            --t;
            out.states[t] = nodes[winner].state;
            if (t > 0) winner = back[t * nodes.size() + winner];
        }
        return out;
    }

    PhoneFit fit(const std::vector<PhoneTrainingExample>& examples, int iterations = 5) {
        if (iterations < 1) throw std::invalid_argument("expected positive fit iterations");
        Stats global;
        std::vector<std::vector<Node>> training_nodes;
        training_nodes.reserve(examples.size());
        for (const auto& example : examples) {
            auto nodes = make_nodes(example.phones);
            const auto lexical = std::count_if(nodes.begin(), nodes.end(), [](const Node& n) {
                return n.phone != silence_phone && n.phase == 0;
            });
            if (nodes.size() >= no_predecessor || example.frames.empty() ||
                example.frames.size() < static_cast<std::size_t>(lexical)) nodes.clear();
            if (!nodes.empty()) {
                for (const auto& frame : example.frames) {
                    for (float value : frame) {
                        if (!std::isfinite(value)) throw std::invalid_argument("nonfinite training feature");
                    }
                    global.add(frame);
                }
            }
            training_nodes.push_back(std::move(nodes));
        }
        if (!global.count) throw std::invalid_argument("no usable labeled training examples");

        for (int k = 0; k < dims; ++k) {
            const double mean = global.sum[k] / global.count;
            const double variance = global.square[k] / global.count - mean * mean;
            inverse_variance_[k] = float(1.0 / std::max(.04, variance));
        }
        std::array<Stats, state_count> stats{};
        for (std::size_t i = 0; i < examples.size(); ++i) {
            if (!training_nodes[i].empty()) seed(examples[i].frames, training_nodes[i], stats);
        }
        update(stats, global);
        trained_ = true;

        PhoneFit report{examples.size(), 0, 0, iterations};
        for (int iteration = 0; iteration < iterations; ++iteration) {
            stats = {};
            report.aligned = report.frames = 0;
            for (std::size_t i = 0; i < examples.size(); ++i) {
                if (training_nodes[i].empty()) continue;
                const auto& example = examples[i];
                const auto path = align(example);
                if (path.states.empty()) continue;
                ++report.aligned;
                report.frames += path.states.size();
                for (std::size_t t = 0; t < path.states.size(); ++t) {
                    stats[path.states[t]].add(example.frames[t]);
                }
            }
            if (!report.aligned) throw std::runtime_error("forced alignment failed");
            update(stats, global);
        }
        return report;
    }

    bool save(std::ostream& out) const {
        if (!trained_) return false;
        const auto precision = out.precision();
        const auto flags = out.flags();
        out << "TELE_PHONE_DIAG_V1 " << state_count << ' ' << dims << '\n';
        out << std::defaultfloat << std::setprecision(std::numeric_limits<float>::max_digits10);
        for (float value : inverse_variance_) out << value << ' ';
        out << '\n';
        for (int state = 0; state < state_count; ++state) {
            out << penalty_[state];
            for (float value : mean_[state]) out << ' ' << value;
            out << '\n';
        }
        out.flags(flags);
        out.precision(precision);
        return bool(out);
    }

    bool load(std::istream& in) {
        PhoneAcoustic candidate;
        std::string format;
        int states = 0, dimensions = 0;
        if (!(in >> format >> states >> dimensions) || format != "TELE_PHONE_DIAG_V1" ||
            states != state_count || dimensions != dims) return false;
        for (float& value : candidate.inverse_variance_) {
            if (!(in >> value) || !std::isfinite(value) || value <= 0 || value > 25) return false;
        }
        for (int state = 0; state < state_count; ++state) {
            auto& penalty = candidate.penalty_[state];
            if (!(in >> penalty) || !std::isfinite(penalty) || penalty < 0) return false;
            for (float& mean : candidate.mean_[state]) {
                if (!(in >> mean) || !std::isfinite(mean)) return false;
            }
        }
        candidate.trained_ = true;
        *this = candidate;
        return true;
    }

private:
    struct Node {
        int state;
        int phone;
        int phase;
    };

    struct Stats {
        std::size_t count = 0;
        std::array<double, dims> sum{};
        std::array<double, dims> square{};
        void add(const Feature& frame) noexcept {
            ++count;
            for (int k = 0; k < dims; ++k) {
                const double value = frame[k];
                sum[k] += value;
                square[k] += value * value;
            }
        }
    };

    static constexpr auto no_predecessor = std::numeric_limits<std::uint16_t>::max();

    static std::vector<Node> make_nodes(const std::vector<int>& phones) {
        std::vector<Node> nodes;
        for (int phone : phones) {
            if (phone < 0 || phone >= phone_count) return {};
            for (int phase = 0; phase < phone_states(phone); ++phase) {
                nodes.push_back(Node{state_id(phone, phase), phone, phase});
            }
        }
        return nodes;
    }

    static void seed(const std::vector<Feature>& frames, const std::vector<Node>& nodes,
                     std::array<Stats, state_count>& stats) {
        std::vector<double> end;
        end.reserve(nodes.size());
        double total = 0;
        for (const auto& node : nodes) {
            const bool vowel = node.phone >= a_phone && node.phone <= nasal_u_phone;
            total += node.phone == silence_phone ? 0.5 : vowel ? 1.3 : 0.85;
            end.push_back(total);
        }
        std::size_t node = 0;
        for (std::size_t t = 0; t < frames.size(); ++t) {
            const double relative = (t + 0.5) * total / frames.size();
            while (node + 1 < nodes.size() && relative >= end[node]) ++node;
            stats[nodes[node].state].add(frames[t]);
        }
    }

    void update(const std::array<Stats, state_count>& stats, const Stats& global) noexcept {
        for (int phone = 0; phone < phone_count; ++phone) {
            std::array<double, dims> sum{};
            std::size_t count = 0;
            for (int phase = 0; phase < phone_states(phone); ++phase) {
                const auto& stat = stats[state_id(phone, phase)];
                count += stat.count;
                for (int k = 0; k < dims; ++k) sum[k] += stat.sum[k];
            }
            for (int phase = 0; phase < phone_states(phone); ++phase) {
                const int state = state_id(phone, phase);
                const auto& stat = stats[state];
                for (int k = 0; k < dims; ++k) {
                    const double prior = count ? sum[k] / count : global.sum[k] / global.count;
                    mean_[state][k] = float((stat.sum[k] + 4 * prior) / (stat.count + 4));
                }
                penalty_[state] = count ? 0.f : .35f;
            }
        }
    }

    float emission(int state, const Feature& feature) const noexcept {
        float energy = 0;
        for (int k = 0; k < dims; ++k) {
            const float difference = feature[k] - mean_[state][k];
            energy += difference * difference * inverse_variance_[k];
        }
        return energy / dims + penalty_[state];
    }

    std::array<Feature, state_count> mean_{};
    Feature inverse_variance_{};
    PhoneCosts penalty_{};
    bool trained_ = false;
};

}  // namespace tele
