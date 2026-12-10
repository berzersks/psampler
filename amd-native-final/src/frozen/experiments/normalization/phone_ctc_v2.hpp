#pragma once

#include "phone_ctc.hpp"

namespace tele {

// Two causal time-delay layers. The first layer sees 40 ms of history,
// the dilated second layer reaches another 220 ms into the past.
class PhoneCtcV2 {
public:
    static constexpr int units = 56;
    static constexpr std::array<int, 3> short_lags{0, 1, 2};
    static constexpr std::array<int, 5> long_lags{0, 2, 5, 8, 11};
    static constexpr int short_inputs = short_lags.size() * dims;
    static constexpr int long_inputs = long_lags.size() * units;
    using Activation = std::array<float, units>;

    struct State {
        std::array<Feature, 3> raw{};
        std::array<Activation, 12> encoded{};
        unsigned raw_at = 0;
        unsigned encoded_at = 0;
        unsigned observed = 0;
    };

    struct Config {
        int epochs = 48;
        int warmup = 8;
        float rate = .0022f;
        std::uint32_t seed = 0xa19cf45u;
    };

    struct Epoch {
        double ctc_loss = 0;
        double auxiliary_ce = 0;
        std::size_t utterances = 0;
        bool warmup = false;
    };

    CtcLogProbs push(State& state, const Feature& frame) const noexcept {
        CtcLogProbs output{};
        if (!trained_) {
            output.fill(ctc_detail::impossible);
            output[ctc_blank] = 0;
            return output;
        }

        state.raw[state.raw_at] = normalize(frame);
        ShortInput short_input;
        for (std::size_t i = 0; i < short_lags.size(); ++i) {
            const auto lag = std::min(unsigned(short_lags[i]), state.observed);
            const auto& earlier = state.raw[(state.raw_at + 3 - lag) % 3];
            std::copy(earlier.begin(), earlier.end(), short_input.begin() + i * dims);
        }
        Activation encoded;
        layer(short_input, encoded, weights_.data(), weights_.data() + bias1);
        state.encoded[state.encoded_at] = encoded;
        LongInput long_input;
        for (std::size_t i = 0; i < long_lags.size(); ++i) {
            const auto lag = std::min(unsigned(long_lags[i]), state.observed);
            const auto& earlier = state.encoded[(state.encoded_at + 12 - lag) % 12];
            std::copy(earlier.begin(), earlier.end(), long_input.begin() + i * units);
        }
        state.raw_at = (state.raw_at + 1) % 3;
        state.encoded_at = (state.encoded_at + 1) % 12;
        state.observed = std::min(11u, state.observed + 1);

        Activation second;
        layer(long_input, second, weights_.data() + weights2, weights_.data() + bias2);
        logits(second, output);
        output[ctc_blank] -= blank_penalty_;
        log_softmax(output);
        return output;
    }

    void set_blank_penalty(float penalty) {
        if (!std::isfinite(penalty) || std::abs(penalty) > 12) {
            throw std::invalid_argument("invalid blank penalty");
        }
        blank_penalty_ = penalty;
    }

    float blank_penalty() const noexcept { return blank_penalty_; }

    template <class Monitor>
    void fit(const std::vector<CtcExample>& clean, const std::vector<CtcExample>& distorted,
             Config config, Monitor monitor) {
        if (clean.empty() || clean.size() != distorted.size() || config.epochs < 1 ||
            config.warmup >= config.epochs || config.warmup < 0 || !(config.rate > 0)) {
            throw std::invalid_argument("invalid TDNN training options");
        }
        std::vector<std::size_t> order;
        for (std::size_t i = 0; i < clean.size(); ++i) {
            if (clean[i].frames.size() != distorted[i].frames.size() ||
                clean[i].phones != distorted[i].phones ||
                clean[i].auxiliary.size() != clean[i].frames.size() ||
                distorted[i].auxiliary.size() != clean[i].frames.size()) {
                throw std::invalid_argument("mixed TDNN examples differ in alignment");
            }
            if (!clean[i].frames.empty() &&
                clean[i].frames.size() >= ctc_detail::minimum_frames(clean[i].phones)) order.push_back(i);
        }
        if (order.empty()) throw std::invalid_argument("no usable TDNN training utterances");
        fit_normalization(clean, order);
        std::mt19937 random(config.seed);
        initialize(random);
        Weights first{}, second{}, grad{};
        float correction1 = 1, correction2 = 1;
        constexpr std::size_t batch = 8;
        blank_penalty_ = 0;
        trained_ = true;

        for (int epoch = 0; epoch < config.epochs; ++epoch) {
            const bool warm = epoch < config.warmup;
            const float rate = config.rate / (1.f + .035f * epoch);
            double total_ce = 0, total_ctc = 0;
            std::size_t frames = 0, phones = 0;
            std::shuffle(order.begin(), order.end(), random);
            for (std::size_t start = 0; start < order.size(); start += batch) {
                const auto end = std::min(start + batch, order.size());
                grad.fill(0);
                for (std::size_t i = start; i < end; ++i) {
                    const auto index = order[i];
                    const bool noise = epoch >= config.warmup + 4 && ((index + epoch) & 1) != 0;
                    const auto& example = noise ? distorted[index] : clean[index];
                    accumulate(example, warm, random, grad, total_ce, total_ctc);
                    frames += example.frames.size();
                    phones += std::max(std::size_t(1), example.phones.size());
                }
                correction1 *= .9f;
                correction2 *= .999f;
                const float step = rate * std::sqrt(1 - correction2) / (1 - correction1);
                const float normalization = 1.f / (end - start);
                float square = 0;
                for (float g : grad) square += g * g;
                const float clip = std::min(normalization, 6.f / std::sqrt(std::max(1e-12f, square)));
                for (std::size_t i = 0; i < weights_.size(); ++i) {
                    const float g = clip * grad[i] + .00025f * weights_[i];
                    first[i] = .9f * first[i] + .1f * g;
                    second[i] = .999f * second[i] + .001f * g * g;
                    weights_[i] -= step * first[i] / (std::sqrt(second[i]) + 1e-8f);
                }
            }
            if (!monitor(epoch + 1, *this, Epoch{total_ctc / phones, total_ce / frames, order.size(), warm})) {
                break;
            }
        }
    }

    bool save(std::ostream& out) const {
        if (!trained_) return false;
        const auto flags = out.flags();
        const auto precision = out.precision();
        out << std::dec << "TELE_PHONE_CTC_V2 " << dims << ' ' << units << ' ' << ctc_symbols << '\n';
        out << std::defaultfloat << std::setprecision(std::numeric_limits<float>::max_digits10);
        out << blank_penalty_ << '\n';
        for (const float x : center_) out << x << ' ';
        out << '\n';
        for (const float x : inverse_) out << x << ' ';
        out << '\n';
        for (const float x : weights_) out << x << '\n';
        out.flags(flags);
        out.precision(precision);
        return bool(out);
    }

    bool load(std::istream& in) {
        PhoneCtcV2 model;
        std::string tag;
        int coefficients = 0, width = 0, symbols = 0;
        if (!(in >> tag >> coefficients >> width >> symbols) || tag != "TELE_PHONE_CTC_V2" ||
            coefficients != dims || width != units || symbols != ctc_symbols) return false;
        if (!(in >> model.blank_penalty_) || !std::isfinite(model.blank_penalty_) ||
            std::abs(model.blank_penalty_) > 12.f) return false;
        for (float& x : model.center_) if (!(in >> x) || !std::isfinite(x)) return false;
        for (float& x : model.inverse_) if (!(in >> x) || !(x > 0) || x > 5) return false;
        for (float& x : model.weights_) if (!(in >> x) || !std::isfinite(x) || std::abs(x) > 100) return false;
        model.trained_ = true;
        *this = model;
        return true;
    }

private:
    static constexpr int bias1 = units * short_inputs;
    static constexpr int weights2 = bias1 + units;
    static constexpr int bias2 = weights2 + units * long_inputs;
    static constexpr int weights3 = bias2 + units;
    static constexpr int bias3 = weights3 + ctc_symbols * units;
    using ShortInput = std::array<float, short_inputs>;
    using LongInput = std::array<float, long_inputs>;
    using Weights = std::array<float, bias3 + ctc_symbols>;

    template <std::size_t n>
    static float dot(const float* weights, const std::array<float, n>& x) noexcept {
        static_assert(n % 4 == 0);
        std::array<float, 4> lane{};
        for (std::size_t i = 0; i < n; i += 4) {
            for (std::size_t l = 0; l < lane.size(); ++l) lane[l] += weights[i + l] * x[i + l];
        }
        return (lane[0] + lane[1]) + (lane[2] + lane[3]);
    }

    template <std::size_t n>
    static void layer(const std::array<float, n>& input, Activation& output,
                      const float* weights, const float* bias) noexcept {
        for (int h = 0; h < units; ++h) {
            output[h] = std::max(0.f, bias[h] + dot(weights + h * n, input));
        }
    }

    void logits(const Activation& input, CtcLogProbs& output) const noexcept {
        for (int p = 0; p < ctc_symbols; ++p) {
            output[p] = weights_[bias3 + p] + dot(weights_.data() + weights3 + p * units, input);
        }
    }

    static void log_softmax(CtcLogProbs& output) noexcept {
        const float peak = *std::max_element(output.begin(), output.end());
        float sum = 0;
        for (float& x : output) {
            x -= peak;
            sum += std::exp(x);
        }
        const float norm = std::log(sum);
        for (float& x : output) x -= norm;
    }

    Feature normalize(const Feature& frame) const noexcept {
        Feature out;
        for (int k = 0; k < dims; ++k) out[k] = std::clamp((frame[k] - center_[k]) * inverse_[k], -7.f, 7.f);
        return out;
    }

    void fit_normalization(const std::vector<CtcExample>& data, const std::vector<std::size_t>& order) {
        std::array<double, dims> sum{}, square{};
        std::size_t count = 0;
        for (const auto i : order) {
            for (const auto& f : data[i].frames) {
                ++count;
                for (int k = 0; k < dims; ++k) {
                    const double value = f[k];
                    if (!std::isfinite(value)) throw std::invalid_argument("nonfinite TDNN training input");
                    sum[k] += value;
                    square[k] += value * value;
                }
            }
        }
        for (int k = 0; k < dims; ++k) {
            const double mean = sum[k] / count;
            center_[k] = float(mean);
            inverse_[k] = float(1 / std::sqrt(std::max(.04, square[k] / count - mean * mean)));
        }
    }

    void initialize(std::mt19937& random) {
        weights_.fill(0);
        auto matrix = [&](int first, int end, int in, int out) {
            const float limit = std::sqrt(6.f / (in + out));
            std::uniform_real_distribution<float> uniform(-limit, limit);
            for (int i = first; i < end; ++i) weights_[i] = uniform(random);
        };
        matrix(0, bias1, short_inputs, units);
        matrix(weights2, bias2, long_inputs, units);
        matrix(weights3, bias3, units, ctc_symbols);
        weights_[bias3] = .6f;
    }

    static std::size_t past(std::size_t frame, int lag) noexcept {
        return frame - std::min(frame, std::size_t(lag));
    }

    void accumulate(const CtcExample& example, bool warm, std::mt19937& random,
                    Weights& grad, double& ce, double& ctc) const {
        constexpr float dropout = .10f;
        constexpr float keep_scale = 1.f / (1.f - dropout);
        std::bernoulli_distribution keep(1 - dropout);
        Activation mask1, mask2;
        for (int h = 0; h < units; ++h) {
            mask1[h] = keep(random) ? keep_scale : 0;
            mask2[h] = keep(random) ? keep_scale : 0;
        }
        const auto n = example.frames.size();
        std::vector<Feature> normalized(n);
        std::vector<ShortInput> input1(n);
        std::vector<LongInput> input2(n);
        std::vector<Activation> hidden1(n), hidden2(n), error1(n);
        std::vector<CtcLogProbs> emissions(n), errors(n);
        for (std::size_t t = 0; t < n; ++t) {
            normalized[t] = normalize(example.frames[t]);
            for (std::size_t j = 0; j < short_lags.size(); ++j) {
                const auto& earlier = normalized[past(t, short_lags[j])];
                std::copy(earlier.begin(), earlier.end(), input1[t].begin() + j * dims);
            }
            layer(input1[t], hidden1[t], weights_.data(), weights_.data() + bias1);
            for (int h = 0; h < units; ++h) hidden1[t][h] *= mask1[h];
            for (std::size_t j = 0; j < long_lags.size(); ++j) {
                const auto& earlier = hidden1[past(t, long_lags[j])];
                std::copy(earlier.begin(), earlier.end(), input2[t].begin() + j * units);
            }
            layer(input2[t], hidden2[t], weights_.data() + weights2, weights_.data() + bias2);
            for (int h = 0; h < units; ++h) hidden2[t][h] *= mask2[h];
            logits(hidden2[t], emissions[t]);
            log_softmax(emissions[t]);
            ce -= emissions[t][example.auxiliary[t]];
        }
        if (!warm) ctc += ctc_detail::ctc_gradient(emissions, example.phones, errors);
        const float scale = warm ? 1.f / n : 1.f / std::max(std::size_t(1), example.phones.size());

        for (std::size_t t = 0; t < n; ++t) {
            const int label = example.auxiliary[t];
            const float guidance = (warm ? 1.f : .12f) * (label == ctc_blank ? .6f : 1.f);
            Activation error2{};
            for (int p = 0; p < ctc_symbols; ++p) {
                const float guide = std::exp(emissions[t][p]) - float(label == p);
                const float error = scale * (errors[t][p] + guidance * guide);
                grad[bias3 + p] += error;
                const int offset = weights3 + p * units;
                for (int h = 0; h < units; ++h) {
                    grad[offset + h] += error * hidden2[t][h];
                    error2[h] += error * weights_[offset + h];
                }
            }
            LongInput input_error{};
            for (int h = 0; h < units; ++h) {
                if (hidden2[t][h] <= 0) continue;
                const float error = error2[h] * mask2[h];
                grad[bias2 + h] += error;
                const int offset = weights2 + h * long_inputs;
                for (int j = 0; j < long_inputs; ++j) {
                    grad[offset + j] += error * input2[t][j];
                    input_error[j] += error * weights_[offset + j];
                }
            }
            for (std::size_t j = 0; j < long_lags.size(); ++j) {
                auto& target = error1[past(t, long_lags[j])];
                for (int h = 0; h < units; ++h) target[h] += input_error[j * units + h];
            }
        }
        for (std::size_t t = 0; t < n; ++t) {
            for (int h = 0; h < units; ++h) {
                if (hidden1[t][h] <= 0) continue;
                const float error = error1[t][h] * mask1[h];
                grad[bias1 + h] += error;
                for (int i = 0; i < short_inputs; ++i) grad[h * short_inputs + i] += error * input1[t][i];
            }
        }
    }

    Weights weights_{};
    Feature center_{};
    Feature inverse_{};
    float blank_penalty_ = 0;
    bool trained_ = false;
};

}  // namespace tele
