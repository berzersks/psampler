#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <iomanip>
#include <istream>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace tele_context {

inline constexpr size_t max_frames = 400;
inline constexpr size_t min_frames = 12;
inline constexpr size_t cepstra = 12;
inline constexpr size_t deltas = 4;
inline constexpr size_t regions = 3;
inline constexpr size_t dimensions = (2 + regions) * cepstra + (1 + regions) * deltas + 1;
inline constexpr size_t classes = 4;
using Frame = std::array<float, cepstra + deltas>;
using Features = std::array<double, dimensions>;

enum class Label : size_t { Postal, Human, Automation, Abstain };

struct Cuts {
    std::array<float, 3> minimum{.5f, .5f, .5f};
    std::array<float, 3> margin{.10f, .10f, .10f};
};

struct Scores {
    std::array<float, classes> probability{0, 0, 0, 1};

    Label decide(const Cuts& cuts = {}) const noexcept {
        const size_t winner = std::max_element(probability.begin(), probability.end()) - probability.begin();
        if (winner == size_t(Label::Abstain) || probability[winner] < cuts.minimum[winner]) {
            return Label::Abstain;
        }
        for (size_t other = 0; other < classes; ++other) {
            if (other != winner && probability[winner] - probability[other] <= cuts.margin[winner]) {
                return Label::Abstain;
            }
        }
        return Label(winner);
    }
};

// Uses bounded complete-clip context. Fits and predicts on the same MFCC layout.
inline Features summarize(const Frame* frames, size_t n) noexcept {
    Features values{};
    if (!frames || n < min_frames || n > max_frames) return values;
    std::array<double, cepstra> sums{}, squares{};
    std::array<std::array<double, cepstra>, regions> regional{};
    std::array<std::array<double, deltas>, regions> delta_squares{};
    std::array<size_t, regions> counts{};
    for (size_t i = 0; i < n; ++i) {
        const size_t region = i * regions / n;
        ++counts[region];
        for (size_t k = 0; k < cepstra; ++k) {
            const double value = frames[i][k];
            sums[k] += value;
            squares[k] += value * value;
            regional[region][k] += value;
        }
        for (size_t k = 0; k < deltas; ++k) {
            const double value = frames[i][cepstra + k];
            delta_squares[region][k] += value * value;
        }
    }
    size_t next = 0;
    for (double value : sums) values[next++] = value / n;
    for (size_t k = 0; k < cepstra; ++k) {
        values[next++] = std::sqrt(std::max(0.0, squares[k] / n - values[k] * values[k]));
    }
    for (size_t region = 0; region < regions; ++region) {
        for (size_t k = 0; k < cepstra; ++k) {
            values[next++] = regional[region][k] / counts[region] - values[k];
        }
    }
    for (size_t k = 0; k < deltas; ++k) {
        double sum = 0;
        for (const auto& group : delta_squares) sum += group[k];
        values[next++] = std::sqrt(sum / n);
    }
    for (size_t region = 0; region < regions; ++region) {
        for (double value : delta_squares[region]) {
            values[next++] = std::sqrt(value / counts[region]);
        }
    }
    values[next] = std::log1p(n);
    return values;
}

struct Example {
    Features features;
    Label label;
    double weight = 1;
};

class Model {
public:
    Scores predict(const Frame* frames, size_t n) const noexcept {
        if (!frames || n < min_frames || n > max_frames) return {};
        return score(summarize(frames, n));
    }

    Scores score(Features values) const noexcept {
        if (!ready_ || !finite(values)) return {};
        standardize(values);
        Scores result;
        const auto probabilities = posterior(values);
        for (size_t group = 0; group < classes; ++group) {
            result.probability[group] = float(probabilities[group]);
        }
        return result;
    }

    static Model train(const std::vector<Example>& data) {
        constexpr double penalty = .15;
        Model model;
        std::array<double, classes> totals{};
        for (const auto& example : data) {
            const size_t label = size_t(example.label);
            if (label >= classes || !finite(example.features) || !std::isfinite(example.weight) || example.weight <= 0) {
                throw std::invalid_argument("invalid context training example");
            }
            totals[label] += example.weight;
        }
        for (double total : totals) {
            if (!std::isfinite(total) || total <= 0) throw std::invalid_argument("all four context classes required");
        }

        // Equal class mass softens the small-class bias in the family-disjoint split.
        auto train_data = data;
        for (auto& example : train_data) {
            example.weight /= classes * totals[size_t(example.label)];
            for (size_t k = 0; k < dimensions; ++k) {
                model.center_[k] += example.weight * example.features[k];
            }
        }
        for (const auto& example : train_data) {
            for (size_t k = 0; k < dimensions; ++k) {
                const double centered = example.features[k] - model.center_[k];
                model.scale_[k] += example.weight * centered * centered;
            }
        }
        for (double& scale : model.scale_) scale = std::max(1e-4, std::sqrt(scale));

        double curvature_bound = penalty;
        for (auto& example : train_data) {
            model.standardize(example.features);
            double squared_norm = 1;
            for (double value : example.features) squared_norm += value * value;
            curvature_bound += .5 * example.weight * squared_norm;
        }
        const double step = 1 / curvature_bound;
        for (int iteration = 0; iteration < 2400; ++iteration) {
            std::array<Features, classes> gradient{};
            std::array<double, classes> bias_gradient{};
            for (size_t group = 0; group < classes; ++group) {
                for (size_t k = 0; k < dimensions; ++k) {
                    gradient[group][k] = penalty * model.weights_[group][k];
                }
            }
            for (const auto& example : train_data) {
                const auto probabilities = model.posterior(example.features);
                for (size_t group = 0; group < classes; ++group) {
                    const double residual = example.weight * (probabilities[group] - (size_t(example.label) == group));
                    bias_gradient[group] += residual;
                    for (size_t k = 0; k < dimensions; ++k) {
                        gradient[group][k] += residual * example.features[k];
                    }
                }
            }
            double squared_gradient = 0;
            for (size_t group = 0; group < classes; ++group) {
                model.bias_[group] -= step * bias_gradient[group];
                squared_gradient += bias_gradient[group] * bias_gradient[group];
                for (size_t k = 0; k < dimensions; ++k) {
                    model.weights_[group][k] -= step * gradient[group][k];
                    squared_gradient += gradient[group][k] * gradient[group][k];
                }
            }
            if (squared_gradient < 1e-12) break;
        }
        model.ready_ = true;
        return model;
    }

    void save(std::ostream& out) const {
        if (!ready_) throw std::logic_error("context model has not been trained");
        out << "phonetic-amd-context-v1 " << dimensions << ' ' << classes << '\n'
            << std::setprecision(std::numeric_limits<double>::max_digits10);
        auto emit = [&out](const auto& values) {
            for (double value : values) out << value << ' ';
            out << '\n';
        };
        emit(center_);
        emit(scale_);
        emit(bias_);
        for (const auto& group : weights_) emit(group);
        if (!out) throw std::runtime_error("failed to write context model");
    }

    static Model load(std::istream& in) {
        std::string format;
        size_t width = 0, groups = 0;
        if (!(in >> format >> width >> groups) || format != "phonetic-amd-context-v1" ||
            width != dimensions || groups != classes) {
            throw std::runtime_error("invalid context model format");
        }
        Model model;
        auto read = [&in](auto& values) {
            for (double& value : values) {
                if (!(in >> value) || !std::isfinite(value)) throw std::runtime_error("invalid context model values");
            }
        };
        read(model.center_);
        read(model.scale_);
        read(model.bias_);
        for (auto& group : model.weights_) read(group);
        if (std::any_of(model.scale_.begin(), model.scale_.end(), [](double value) { return value <= 0; })) {
            throw std::runtime_error("invalid context model scale");
        }
        model.ready_ = true;
        return model;
    }

private:
    static bool finite(const Features& values) noexcept {
        return std::all_of(values.begin(), values.end(), [](double value) { return std::isfinite(value); });
    }

    void standardize(Features& values) const noexcept {
        for (size_t k = 0; k < dimensions; ++k) {
            values[k] = std::clamp((values[k] - center_[k]) / scale_[k], -6.0, 6.0);
        }
    }

    std::array<double, classes> posterior(const Features& values) const noexcept {
        auto probabilities = bias_;
        for (size_t group = 0; group < classes; ++group) {
            for (size_t k = 0; k < dimensions; ++k) {
                probabilities[group] += weights_[group][k] * values[k];
            }
        }
        const double peak = *std::max_element(probabilities.begin(), probabilities.end());
        double total = 0;
        for (double& value : probabilities) {
            value = std::exp(value - peak);
            total += value;
        }
        for (double& value : probabilities) value /= total;
        return probabilities;
    }

    Features center_{};
    Features scale_{};
    std::array<Features, classes> weights_{};
    std::array<double, classes> bias_{};
    bool ready_ = false;
};

} // namespace tele_context
