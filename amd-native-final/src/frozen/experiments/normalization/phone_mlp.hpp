#pragma once

#include "phone_acoustic.hpp"

#include <numeric>
#include <random>

namespace tele {

// A causal hybrid HMM/MLP. The frozen Gaussian model supplies frame labels
// only for training. One small State belongs to each live stream.
class PhoneMlp {
public:
    static constexpr int hidden = 40;
    static constexpr std::array<int, 4> lags{0, 1, 2, 4};
    static constexpr int inputs = int(lags.size()) * dims;

    struct State {
        std::array<Feature, 5> frames{};
        int cursor = 0;
    };

    struct Fit {
        std::size_t utterances = 0;
        std::size_t frames = 0;
        int epochs = 0;
        double initial_cross_entropy = 0;
        double final_cross_entropy = 0;
    };

    PhoneCosts costs(State& state, const Feature& packet, float prior_strength = .5f) const noexcept {
        PhoneCosts logits;
        if (!trained_) {
            logits.fill(std::numeric_limits<float>::infinity());
            return logits;
        }
        const auto input = gather(state, packet);
        std::array<float, hidden> activation;
        forward(input, activation, logits);
        float best = -std::numeric_limits<float>::infinity();
        for (int i = 0; i < state_count; ++i) {
            logits[i] = seen_[i] ? logits[i] - prior_strength * log_prior_[i] : -100.f;
            best = std::max(best, logits[i]);
        }
        // The temperature fixes the unit of the acoustic cost relative to
        // transition costs. The per-frame shift is independent of the path.
        for (auto& logit : logits) logit = (best - logit) / 3.f;
        return logits;
    }

    Fit fit(const std::vector<PhoneTrainingExample>& examples,
            const PhoneAcoustic& teacher, int epochs = 16) {
        if (epochs < 1) throw std::invalid_argument("expected positive MLP epochs");
        std::vector<std::vector<int>> labels;
        labels.reserve(examples.size());
        std::array<double, dims> sum{};
        std::array<double, dims> square{};
        std::array<std::size_t, state_count> counts{};
        Fit report;
        report.epochs = epochs;
        for (const auto& example : examples) {
            auto alignment = teacher.align(example);
            if (!alignment.states.empty()) {
                ++report.utterances;
                report.frames += alignment.states.size();
                for (std::size_t t = 0; t < alignment.states.size(); ++t) {
                    ++counts[alignment.states[t]];
                    for (int k = 0; k < dims; ++k) {
                        const double value = example.frames[t][k];
                        sum[k] += value;
                        square[k] += value * value;
                    }
                }
            }
            labels.push_back(std::move(alignment.states));
        }
        if (!report.frames) throw std::invalid_argument("no aligned training frames");
        for (int k = 0; k < dims; ++k) {
            const double mean = sum[k] / report.frames;
            mean_[k] = float(mean);
            inverse_scale_[k] = float(1.0 / std::sqrt(std::max(.04, square[k] / report.frames - mean * mean)));
        }
        for (int i = 0; i < state_count; ++i) {
            seen_[i] = counts[i] > 0;
            log_prior_[i] = float(std::log((counts[i] + 8.0) / (report.frames + 8.0 * state_count)));
        }

        std::vector<Labeled> data;
        data.reserve(report.frames);
        for (std::size_t i = 0; i < examples.size(); ++i) {
            State state;
            for (std::size_t t = 0; t < labels[i].size(); ++t) {
                data.push_back({gather(state, examples[i].frames[t]), labels[i][t]});
            }
        }
        std::mt19937 random(0x769bafd2);
        initialize(random);
        std::vector<std::size_t> order(data.size());
        std::iota(order.begin(), order.end(), 0);
        Weights first_moment{}, second_moment{}, gradient{};
        constexpr std::size_t batch = 64;
        float b1_step = 1, b2_step = 1;

        for (int epoch = 0; epoch < epochs; ++epoch) {
            std::shuffle(order.begin(), order.end(), random);
            double objective = 0;
            const float rate = .0018f / (1.f + .05f * epoch);
            for (std::size_t begin = 0; begin < order.size(); begin += batch) {
                const auto end = std::min(begin + batch, order.size());
                gradient.fill(0);
                for (std::size_t i = begin; i < end; ++i) {
                    objective += backprop(data[order[i]], gradient);
                }
                b1_step *= .9f;
                b2_step *= .999f;
                const float gradient_scale = 1.f / (end - begin);
                const float adam_rate = rate * std::sqrt(1.f - b2_step) / (1.f - b1_step);
                for (std::size_t i = 0; i < weights_.size(); ++i) {
                    const float g = gradient[i] * gradient_scale + .00015f * weights_[i];
                    first_moment[i] = .9f * first_moment[i] + .1f * g;
                    second_moment[i] = .999f * second_moment[i] + .001f * g * g;
                    weights_[i] -= adam_rate * first_moment[i] / (std::sqrt(second_moment[i]) + 1e-8f);
                }
            }
            if (epoch == 0) report.initial_cross_entropy = objective / data.size();
            report.final_cross_entropy = objective / data.size();
        }
        trained_ = true;
        return report;
    }

    bool save(std::ostream& out) const {
        if (!trained_) return false;
        const auto flags = out.flags();
        const auto precision = out.precision();
        out << "TELE_PHONE_MLP_V1 " << dims << ' ' << hidden << ' ' << inputs << ' ' << state_count << '\n';
        out << std::defaultfloat << std::setprecision(std::numeric_limits<float>::max_digits10);
        for (float value : mean_) out << value << ' ';
        out << '\n';
        for (float value : inverse_scale_) out << value << ' ';
        out << '\n';
        for (float value : log_prior_) out << value << ' ';
        out << '\n';
        for (bool observed : seen_) out << int(observed) << ' ';
        out << '\n';
        for (float value : weights_) out << value << '\n';
        out.flags(flags);
        out.precision(precision);
        return bool(out);
    }

    bool load(std::istream& in) {
        std::string magic;
        int width = 0, layer = 0, context = 0, states = 0;
        if (!(in >> magic >> width >> layer >> context >> states) ||
            magic != "TELE_PHONE_MLP_V1" || width != dims || layer != hidden ||
            context != inputs || states != state_count) return false;
        PhoneMlp candidate;
        for (float& value : candidate.mean_) if (!read_float(in, value)) return false;
        for (float& value : candidate.inverse_scale_) {
            if (!read_float(in, value) || value <= 0 || value > 5) return false;
        }
        for (float& value : candidate.log_prior_) {
            if (!read_float(in, value) || value > 0) return false;
        }
        for (bool& seen : candidate.seen_) {
            int value = -1;
            if (!(in >> value) || (value != 0 && value != 1)) return false;
            seen = value != 0;
        }
        if (std::none_of(candidate.seen_.begin(), candidate.seen_.end(), [](bool value) { return value; })) {
            return false;
        }
        for (float& value : candidate.weights_) if (!read_float(in, value)) return false;
        candidate.trained_ = true;
        *this = candidate;
        return true;
    }

private:
    static constexpr int hidden_bias = hidden * inputs;
    static constexpr int output_weights = hidden_bias + hidden;
    static constexpr int output_bias = output_weights + hidden * state_count;
    using Weights = std::array<float, output_bias + state_count>;
    using Input = std::array<float, inputs>;

    struct Labeled {
        Input input;
        int state;
    };

    static bool read_float(std::istream& in, float& value) {
        return bool(in >> value) && std::isfinite(value);
    }

    Input gather(State& state, const Feature& packet) const noexcept {
        state.frames[state.cursor] = packet;
        Input context;
        for (std::size_t i = 0; i < lags.size(); ++i) {
            const auto& frame = state.frames[(state.cursor + 5 - lags[i]) % 5];
            for (int k = 0; k < dims; ++k) {
                context[i * dims + k] = std::clamp((frame[k] - mean_[k]) * inverse_scale_[k], -7.f, 7.f);
            }
        }
        state.cursor = (state.cursor + 1) % 5;
        return context;
    }

    void initialize(std::mt19937& random) {
        weights_.fill(0);
        std::uniform_real_distribution<float> layer1(-std::sqrt(6.f / inputs), std::sqrt(6.f / inputs));
        std::uniform_real_distribution<float> layer2(-std::sqrt(6.f / (hidden + state_count)),
                                                     std::sqrt(6.f / (hidden + state_count)));
        for (int i = 0; i < hidden_bias; ++i) weights_[i] = layer1(random);
        for (int i = output_weights; i < output_bias; ++i) weights_[i] = layer2(random);
        for (int i = 0; i < state_count; ++i) weights_[output_bias + i] = log_prior_[i];
    }

    void forward(const Input& input, std::array<float, hidden>& activation,
                 PhoneCosts& logits) const noexcept {
        for (int h = 0; h < hidden; ++h) {
            float value = weights_[hidden_bias + h];
            const float* row = weights_.data() + h * inputs;
            for (int i = 0; i < inputs; ++i) value += row[i] * input[i];
            activation[h] = std::max(0.f, value);
        }
        for (int state = 0; state < state_count; ++state) {
            float value = weights_[output_bias + state];
            const float* row = weights_.data() + output_weights + state * hidden;
            for (int h = 0; h < hidden; ++h) value += row[h] * activation[h];
            logits[state] = value;
        }
    }

    double backprop(const Labeled& sample, Weights& gradient) const noexcept {
        std::array<float, hidden> activation;
        PhoneCosts logits;
        forward(sample.input, activation, logits);
        const float max_logit = *std::max_element(logits.begin(), logits.end());
        const float truth = logits[sample.state];
        float sum = 0;
        for (float& value : logits) {
            value = std::exp(value - max_logit);
            sum += value;
        }
        const float inverse = 1 / sum;
        std::array<float, hidden> delta{};
        for (int state = 0; state < state_count; ++state) {
            const float error = logits[state] * inverse - float(state == sample.state);
            gradient[output_bias + state] += error;
            const int start = output_weights + state * hidden;
            for (int h = 0; h < hidden; ++h) {
                gradient[start + h] += error * activation[h];
                delta[h] += error * weights_[start + h];
            }
        }
        for (int h = 0; h < hidden; ++h) {
            if (activation[h] <= 0) continue;
            const float error = delta[h];
            gradient[hidden_bias + h] += error;
            for (int i = 0; i < inputs; ++i) gradient[h * inputs + i] += error * sample.input[i];
        }
        return max_logit - truth + std::log(double(sum));
    }

    Weights weights_{};
    Feature mean_{};
    Feature inverse_scale_{};
    PhoneCosts log_prior_{};
    std::array<bool, state_count> seen_{};
    bool trained_ = false;
};

}  // namespace tele
