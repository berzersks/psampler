#pragma once

#include "phone_acoustic.hpp"

#include <numeric>
#include <random>

namespace tele {

inline constexpr int ctc_blank = 0;
inline constexpr int ctc_symbols = phone_count;
static_assert(silence_phone == ctc_blank, "blank must reuse the silence ID");
using CtcLogProbs = std::array<float, ctc_symbols>;

struct CtcExample {
    std::vector<Feature> frames;
    std::vector<int> phones;
    std::vector<int> auxiliary;
};

namespace ctc_detail {

inline constexpr float impossible = -std::numeric_limits<float>::infinity();

inline float log_add(float a, float b) noexcept {
    if (a < b) std::swap(a, b);
    if (b == impossible || b - a < -24.f) return a;
    return a + std::log1p(std::exp(b - a));
}

inline std::size_t minimum_frames(const std::vector<int>& phones) noexcept {
    std::size_t count = phones.size();
    for (std::size_t i = 1; i < phones.size(); ++i) count += phones[i] == phones[i - 1];
    return count;
}

// Log-domain forward/backward, with the usual doubled sequence of blank and
// label states. The returned derivative is with respect to pre-softmax logits.
// The caller keeps this offline; the live path does not construct a lattice.
inline float ctc_gradient(const std::vector<CtcLogProbs>& probabilities,
                          const std::vector<int>& target,
                          std::vector<CtcLogProbs>& gradient) {
    const auto frames = probabilities.size();
    if (!frames || minimum_frames(target) > frames) throw std::invalid_argument("impossible CTC alignment");
    const auto states = 2 * target.size() + 1;
    std::vector<int> label(states, ctc_blank);
    for (std::size_t i = 0; i < target.size(); ++i) {
        if (target[i] <= ctc_blank || target[i] >= ctc_symbols) {
            throw std::invalid_argument("blank or invalid phone in CTC transcript");
        }
        label[2 * i + 1] = target[i];
    }
    std::vector<std::uint8_t> skip(states, 0);
    for (std::size_t s = 2; s < states; ++s) {
        skip[s] = label[s] != ctc_blank && label[s] != label[s - 2];
    }

    std::vector<float> alpha(frames * states, impossible);
    alpha[0] = probabilities.front()[ctc_blank];
    if (states > 1) alpha[1] = probabilities.front()[label[1]];
    for (std::size_t t = 1; t < frames; ++t) {
        const float* previous = alpha.data() + (t - 1) * states;
        float* current = alpha.data() + t * states;
        for (std::size_t s = 0; s < states; ++s) {
            float score = previous[s];
            if (s > 0) score = log_add(score, previous[s - 1]);
            if (skip[s]) score = log_add(score, previous[s - 2]);
            current[s] = score + probabilities[t][label[s]];
        }
    }
    const auto terminal = alpha.back();
    const float likelihood = states > 1 ? log_add(terminal, alpha[alpha.size() - 2]) : terminal;
    if (!std::isfinite(likelihood)) throw std::runtime_error("nonfinite CTC likelihood");

    std::vector<float> next(states, impossible), current(states, impossible);
    current.back() = 0;
    if (states > 1) current[states - 2] = 0;
    gradient.resize(frames);
    for (std::size_t t = frames; t-- > 0;) {
        if (t + 1 < frames) {
            next.swap(current);
            for (std::size_t s = 0; s < states; ++s) {
                float score = next[s] + probabilities[t + 1][label[s]];
                if (s + 1 < states) {
                    score = log_add(score, next[s + 1] + probabilities[t + 1][label[s + 1]]);
                }
                if (s + 2 < states && skip[s + 2]) {
                    score = log_add(score, next[s + 2] + probabilities[t + 1][label[s + 2]]);
                }
                current[s] = score;
            }
        }
        auto& out = gradient[t];
        CtcLogProbs mass{};
        float total = 0;
        for (std::size_t s = 0; s < states; ++s) {
            const float posterior = std::exp(alpha[t * states + s] + current[s] - likelihood);
            mass[label[s]] += posterior;
            total += posterior;
        }
        if (!(total > 0)) throw std::runtime_error("empty CTC state posterior");
        const float inverse = 1.f / total;
        for (int id = 0; id < ctc_symbols; ++id) {
            out[id] = std::exp(probabilities[t][id]) - mass[id] * inverse;
        }
    }
    return -likelihood;
}

}  // namespace ctc_detail

// Fixed causal acoustic emitter. The caller owns one State per flow.
class PhoneCtc {
public:
    static constexpr int hidden = 48;
    static constexpr std::array<int, 4> lags{0, 1, 2, 4};
    static constexpr int inputs = int(lags.size()) * dims;

    struct State {
        std::array<Feature, 5> frames{};
        unsigned used = 0;
        unsigned cursor = 0;
    };

    struct Config {
        int epochs = 14;
        int auxiliary_warmup = 3;
        float auxiliary_weight = .15f;
        float learning_rate = .002f;
        std::uint32_t seed = 0x5ca92ae5;
        bool initialize = true;
    };

    struct Epoch {
        double auxiliary_ce = 0;
        double ctc_loss_per_phone = 0;
        std::size_t utterances = 0;
        bool warmup = false;
    };

    CtcLogProbs push(State& state, const Feature& frame) const noexcept {
        CtcLogProbs logp{};
        if (!trained_) {
            logp.fill(ctc_detail::impossible);
            logp[ctc_blank] = 0;
            return logp;
        }
        const auto input = gather(state, frame);
        Activation hidden_values;
        forward(input, hidden_values, logp);
        return logp;
    }

    std::vector<Epoch> fit(const std::vector<CtcExample>& data, Config config) {
        if (config.epochs < 1 || config.auxiliary_warmup < 0 ||
            config.auxiliary_warmup > config.epochs || config.auxiliary_weight < 0 ||
            !(config.learning_rate > 0)) throw std::invalid_argument("invalid CTC configuration");
        if (!config.initialize && !trained_) throw std::invalid_argument("no CTC model to continue");
        std::vector<std::size_t> order;
        order.reserve(data.size());
        for (std::size_t i = 0; i < data.size(); ++i) {
            const auto& utterance = data[i];
            if (utterance.frames.empty() || utterance.frames.size() < ctc_detail::minimum_frames(utterance.phones)) {
                continue;
            }
            if (utterance.frames.size() != utterance.auxiliary.size()) {
                throw std::invalid_argument("missing CTC auxiliary label");
            }
            for (int token : utterance.auxiliary) {
                if (token < 0 || token >= ctc_symbols) throw std::invalid_argument("invalid auxiliary label");
            }
            order.push_back(i);
        }
        if (order.empty()) throw std::invalid_argument("no usable CTC training utterances");
        std::mt19937 random(config.seed);
        if (config.initialize) {
            fit_normalization(data, order);
            initialize(random);
        }

        Weights first_moment{}, second_moment{}, gradient{};
        float first_bias = 1.f, second_bias = 1.f;
        std::vector<Epoch> epochs;
        epochs.reserve(config.epochs);
        constexpr std::size_t batch = 8;
        for (int epoch = 0; epoch < config.epochs; ++epoch) {
            const bool warmup = epoch < config.auxiliary_warmup;
            const float rate = config.learning_rate / (1 + .07f * epoch);
            std::shuffle(order.begin(), order.end(), random);
            double ce = 0, ctc = 0;
            std::size_t frame_count = 0, phone_count_total = 0;
            for (std::size_t start = 0; start < order.size(); start += batch) {
                const auto end = std::min(order.size(), start + batch);
                gradient.fill(0);
                for (std::size_t i = start; i < end; ++i) {
                    const auto& utterance = data[order[i]];
                    add_gradient(utterance, warmup, config.auxiliary_weight,
                                 gradient, ce, ctc);
                    frame_count += utterance.frames.size();
                    phone_count_total += std::max(std::size_t(1), utterance.phones.size());
                }
                first_bias *= .9f;
                second_bias *= .999f;
                const float step = rate * std::sqrt(1.f - second_bias) / (1.f - first_bias);
                const float inverse = 1.f / (end - start);
                for (std::size_t j = 0; j < weights_.size(); ++j) {
                    const float g = gradient[j] * inverse + .0001f * weights_[j];
                    first_moment[j] = .9f * first_moment[j] + .1f * g;
                    second_moment[j] = .999f * second_moment[j] + .001f * g * g;
                    weights_[j] -= step * first_moment[j] / (std::sqrt(second_moment[j]) + 1e-8f);
                }
            }
            epochs.push_back({ce / frame_count, ctc / phone_count_total, order.size(), warmup});
        }
        trained_ = true;
        return epochs;
    }

    bool save(std::ostream& out) const {
        if (!trained_) return false;
        const auto flags = out.flags();
        const auto precision = out.precision();
        out << std::dec << "TELE_PHONE_CTC_V1 " << dims << ' ' << inputs << ' ' << hidden << ' ' << ctc_symbols << '\n';
        out << std::defaultfloat << std::setprecision(std::numeric_limits<float>::max_digits10);
        for (float x : mean_) out << x << ' ';
        out << '\n';
        for (float x : scale_) out << x << ' ';
        out << '\n';
        for (float x : weights_) out << x << '\n';
        out.flags(flags);
        out.precision(precision);
        return bool(out);
    }

    bool load(std::istream& in) {
        PhoneCtc model;
        std::string magic;
        int width = 0, context = 0, units = 0, labels = 0;
        if (!(in >> magic >> width >> context >> units >> labels) ||
            magic != "TELE_PHONE_CTC_V1" || width != dims || context != inputs ||
            units != hidden || labels != ctc_symbols) return false;
        for (float& x : model.mean_) {
            if (!(in >> x) || !std::isfinite(x)) return false;
        }
        for (float& x : model.scale_) {
            if (!(in >> x) || !std::isfinite(x) || x <= 0 || x > 5) return false;
        }
        for (float& x : model.weights_) {
            if (!(in >> x) || !std::isfinite(x) || std::abs(x) > 100.f) return false;
        }
        model.trained_ = true;
        *this = model;
        return true;
    }

private:
    static constexpr int hidden_bias = hidden * inputs;
    static constexpr int output_weights = hidden_bias + hidden;
    static constexpr int output_bias = output_weights + ctc_symbols * hidden;
    using Weights = std::array<float, output_bias + ctc_symbols>;
    using Input = std::array<float, inputs>;
    using Activation = std::array<float, hidden>;

    Input gather(State& state, const Feature& frame) const noexcept {
        state.frames[state.cursor] = frame;
        Input values;
        for (std::size_t i = 0; i < lags.size(); ++i) {
            const auto lag = std::min(static_cast<unsigned>(lags[i]), state.used);
            const auto& previous = state.frames[(state.cursor + 5 - lag) % 5];
            for (int k = 0; k < dims; ++k) {
                values[i * dims + k] = std::clamp((previous[k] - mean_[k]) * scale_[k], -7.f, 7.f);
            }
        }
        state.cursor = (state.cursor + 1) % 5;
        state.used = std::min(4u, state.used + 1);
        return values;
    }

    void fit_normalization(const std::vector<CtcExample>& data, const std::vector<std::size_t>& order) {
        std::array<double, dims> sum{}, square{};
        std::size_t frames = 0;
        for (auto i : order) {
            for (const auto& frame : data[i].frames) {
                ++frames;
                for (int k = 0; k < dims; ++k) {
                    const double x = frame[k];
                    if (!std::isfinite(x)) throw std::invalid_argument("nonfinite CTC training feature");
                    sum[k] += x;
                    square[k] += x * x;
                }
            }
        }
        for (int k = 0; k < dims; ++k) {
            const double mean = sum[k] / frames;
            mean_[k] = static_cast<float>(mean);
            scale_[k] = static_cast<float>(1 / std::sqrt(std::max(.04, square[k] / frames - mean * mean)));
        }
    }

    void initialize(std::mt19937& random) {
        weights_.fill(0);
        std::uniform_real_distribution<float> first(-std::sqrt(6.f / inputs), std::sqrt(6.f / inputs));
        const float range = std::sqrt(6.f / (hidden + ctc_symbols));
        std::uniform_real_distribution<float> second(-range, range);
        for (int i = 0; i < hidden_bias; ++i) weights_[i] = first(random);
        for (int i = output_weights; i < output_bias; ++i) weights_[i] = second(random);
        weights_[output_bias] = .8f;
    }

    void forward(const Input& input, Activation& activation, CtcLogProbs& output) const noexcept {
        for (int h = 0; h < hidden; ++h) {
            float value = weights_[hidden_bias + h];
            const float* row = weights_.data() + h * inputs;
            for (int k = 0; k < inputs; ++k) value += row[k] * input[k];
            activation[h] = std::max(0.f, value);
        }
        float peak = ctc_detail::impossible;
        for (int id = 0; id < ctc_symbols; ++id) {
            float value = weights_[output_bias + id];
            const float* row = weights_.data() + output_weights + id * hidden;
            for (int h = 0; h < hidden; ++h) value += row[h] * activation[h];
            output[id] = value;
            peak = std::max(peak, value);
        }
        float sum = 0;
        for (auto& value : output) {
            value -= peak;
            sum += std::exp(value);
        }
        const float norm = std::log(sum);
        for (auto& value : output) value -= norm;
    }

    void backprop(const Input& input, const Activation& activation, const CtcLogProbs& error,
                  float scale, Weights& gradient) const noexcept {
        Activation delta{};
        for (int id = 0; id < ctc_symbols; ++id) {
            const float e = scale * error[id];
            gradient[output_bias + id] += e;
            const int offset = output_weights + id * hidden;
            for (int h = 0; h < hidden; ++h) {
                delta[h] += e * weights_[offset + h];
                gradient[offset + h] += e * activation[h];
            }
        }
        for (int h = 0; h < hidden; ++h) {
            if (activation[h] <= 0) continue;
            gradient[hidden_bias + h] += delta[h];
            for (int k = 0; k < inputs; ++k) gradient[h * inputs + k] += delta[h] * input[k];
        }
    }

    void add_gradient(const CtcExample& example, bool warmup, float auxiliary_weight,
                      Weights& gradient, double& ce, double& sequence_loss) const {
        const auto n = example.frames.size();
        std::vector<Input> input(n);
        std::vector<Activation> activation(n);
        std::vector<CtcLogProbs> emissions(n), delta(n);
        State ctx;
        for (std::size_t i = 0; i < n; ++i) {
            input[i] = gather(ctx, example.frames[i]);
            forward(input[i], activation[i], emissions[i]);
            ce -= emissions[i][example.auxiliary[i]];
        }
        if (!warmup) sequence_loss += ctc_detail::ctc_gradient(emissions, example.phones, delta);
        const float scale = warmup ? 1.f / n : 1.f / std::max(std::size_t(1), example.phones.size());
        const float auxiliary = warmup ? 1.f : auxiliary_weight;
        for (std::size_t i = 0; i < n; ++i) {
            for (int id = 0; id < ctc_symbols; ++id) {
                delta[i][id] += auxiliary * (std::exp(emissions[i][id]) - float(id == example.auxiliary[i]));
            }
            backprop(input[i], activation[i], delta[i], scale, gradient);
        }
    }

    Weights weights_{};
    Feature mean_{};
    Feature scale_{};
    bool trained_ = false;
};

}  // namespace tele
