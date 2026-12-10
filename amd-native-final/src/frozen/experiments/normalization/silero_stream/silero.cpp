#include "silero.hpp"
#ifdef AMD_PROFILE_STAGES
#include "cpu_stages.hpp"
#endif
#ifdef SILERO_EXPERIMENT_DIRECT_DECODER
#include "../silero_direct_8k/recurrent.hpp"
#ifdef SILERO_EXPERIMENT_DIRECT_STFT
#include "../silero_encoder_8k/profile/stft/simd/amd_stft8k.hpp"
#endif
#ifdef SILERO_EXPERIMENT_NATIVE_ENCODER
#include "../silero_encoder_8k/profile/tail/amd_encoder8k.hpp"
#else
#define SILERO_EXPERIMENT_ORT_ENCODER
#endif

#include <cstring>
#include <fstream>
#endif

#ifndef SILERO_NATIVE_ONLY
#include <onnxruntime_c_api.h>
#ifndef SILERO_LINKED_ORT
#include <dlfcn.h>
#endif
#elif !defined(SILERO_EXPERIMENT_NATIVE_ENCODER) || !defined(SILERO_EXPERIMENT_DIRECT_STFT) || \
      !defined(SILERO_EXPERIMENT_DIRECT_DECODER) || defined(SILERO_EXPERIMENT_DIRECT_DECODER_ORACLE)
#error The native-only Silero build requires the complete native path without the runtime oracle.
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace silero {
namespace {

using Sample = std::uint64_t;
constexpr std::size_t context_samples = 32;
constexpr std::size_t state_elements = 2 * 128;
#ifndef SILERO_NATIVE_ONLY
constexpr std::array<std::int64_t, 2> input_shape{1, context_samples + window_samples};
constexpr std::array<std::int64_t, 3> state_shape{2, 1, 128};
constexpr std::array<std::int64_t, 2> score_shape{1, 1};
constexpr std::array<std::int64_t, 0> rate_shape{};
constexpr std::array<const char*, 3> input_names{"input", "state", "sr"};
constexpr std::array<const char*, 2> output_names{"output", "stateN"};
#ifdef SILERO_EXPERIMENT_ORT_ENCODER
constexpr std::array<std::int64_t, 2> encoder_shape{1, direct8k::units};
constexpr const char* encoder_output = "8k//Gather_output_0";
#ifdef SILERO_EXPERIMENT_DIRECT_STFT
constexpr std::array<std::int64_t, 3> encoder_input_shape{1, 65, 4};
constexpr const char* encoder_input_name = "8k//stft/Sqrt_output_0";
constexpr const char* encoder_suffix = ".encoder-tail.onnx";
#else
constexpr auto encoder_input_shape = input_shape;
constexpr const char* encoder_input_name = input_names[0];
constexpr const char* encoder_suffix = ".encoder.onnx";
#endif
#endif
#endif

#ifdef SILERO_EXPERIMENT_DIRECT_DECODER
template<typename T>
void read_float_data(std::istream& file, T& value) {
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
    if (!file.read(reinterpret_cast<char*>(&value), sizeof(value))) {
        throw std::runtime_error("truncated Silero parameters");
    }
}

direct8k::Weights read_projection(std::istream& file) {
    direct8k::Weights result;
    read_float_data(file, result.rows);
    read_float_data(file, result.bias);
    return result;
}

struct DecoderWeights {
    const direct8k::PackedProjection hh, ih;
    direct8k::Vector head;
    float bias;

    explicit DecoderWeights(std::istream& file) : hh(read_projection(file)), ih(read_projection(file)) {
        read_float_data(file, head);
        read_float_data(file, bias);
        if (file.peek() != std::char_traits<char>::eof()) {
            throw std::runtime_error("unexpected bytes in Silero decoder parameters");
        }
    }
};
#endif
constexpr double target_peak = 0x1.6a77deae8ab8ap-1;

// scipy.signal.butter(2, 300/(8000/2), btype="highpass") and lfilter_zi,
// exported as exact doubles from the vendored reference's SciPy 1.18.1.
constexpr double b0 = 0x1.b1631b7b9688bp-1;
constexpr double b1 = -0x1.b1631b7b9688bp+0;
constexpr double b2 = b0;
constexpr double a1 = -0x1.ab50e5ad45175p+0;
constexpr double a2 = 0x1.6eeaa293cff3ep-1;
constexpr double initial_z0 = -0x1.b1631b7b9688bp-1;
constexpr double initial_z1 = 0x1.b1631b7b9688bp-1;

#ifndef SILERO_NATIVE_ONLY
struct Library {
#ifdef SILERO_LINKED_ORT
    explicit Library(const std::string&) noexcept {}
#else
    explicit Library(const std::string& path) {
        handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            const char* error = dlerror();
            throw std::runtime_error(error ? error : "failed to load ONNX Runtime");
        }
    }

    ~Library() { dlclose(handle); }
    Library(const Library&) = delete;
    Library& operator=(const Library&) = delete;

    void* handle = nullptr;
#endif
};

const OrtApi& runtime_api(const Library& library) {
#ifdef SILERO_LINKED_ORT
    (void)library;
    const OrtApiBase* base = ::OrtGetApiBase();
#else
    using GetBase = decltype(&OrtGetApiBase);
    const auto get_base = reinterpret_cast<GetBase>(dlsym(library.handle, "OrtGetApiBase"));
    if (!get_base) throw std::runtime_error("missing OrtGetApiBase");
    const OrtApiBase* base = get_base();
#endif
    const OrtApi* api = base ? base->GetApi(ORT_API_VERSION) : nullptr;
    if (!api) throw std::runtime_error("ONNX Runtime C API version mismatch");
    return *api;
}

template<typename T>
class OrtOwner {
public:
    using Release = void (ORT_API_CALL *)(T*);

    explicit OrtOwner(Release release = nullptr) noexcept : release_(release) {}
    ~OrtOwner() { if (value_) release_(value_); }
    OrtOwner(const OrtOwner&) = delete;
    OrtOwner& operator=(const OrtOwner&) = delete;

    T* get() const noexcept { return value_; }
    T** out() noexcept { return &value_; }

private:
    Release release_;
    T* value_ = nullptr;
};

void check(const OrtApi& api, OrtStatus* status) {
    if (!status) return;
    OrtOwner<OrtStatus> owner(api.ReleaseStatus);
    *owner.out() = status;
    throw std::runtime_error(api.GetErrorMessage(status));
}

struct AllocatedName {
    OrtAllocator& allocator;
    char* value = nullptr;
    ~AllocatedName() { if (value) allocator.Free(&allocator, value); }
};

template<std::size_t N>
void validate_port(const OrtApi& api, OrtSession* session, OrtAllocator& allocator,
                   bool input, std::size_t index, std::string_view name,
                   ONNXTensorElementDataType element, const std::array<std::int64_t, N>& shape) {
    AllocatedName actual_name{allocator};
    OrtOwner<OrtTypeInfo> type(api.ReleaseTypeInfo);
    if (input) {
        check(api, api.SessionGetInputName(session, index, &allocator, &actual_name.value));
        check(api, api.SessionGetInputTypeInfo(session, index, type.out()));
    } else {
        check(api, api.SessionGetOutputName(session, index, &allocator, &actual_name.value));
        check(api, api.SessionGetOutputTypeInfo(session, index, type.out()));
    }
    if (!actual_name.value || actual_name.value != name) {
        throw std::runtime_error("unexpected Silero model port name");
    }
    const OrtTensorTypeAndShapeInfo* info = nullptr;
    check(api, api.CastTypeInfoToTensorInfo(type.get(), &info));
    if (!info) throw std::runtime_error("Silero model port is not a tensor");
    ONNXTensorElementDataType actual;
    std::size_t dimensions;
    check(api, api.GetTensorElementType(info, &actual));
    check(api, api.GetDimensionsCount(info, &dimensions));
    if (actual != element || dimensions != N) {
        throw std::runtime_error("unexpected Silero tensor type or rank");
    }
    if constexpr (N > 0) {
        std::array<std::int64_t, N> actual_shape;
        check(api, api.GetDimensions(info, actual_shape.data(), N));
        for (std::size_t i = 0; i < N; ++i) {
            if (actual_shape[i] >= 0 && actual_shape[i] != shape[i]) {
                throw std::runtime_error("unexpected Silero tensor dimension");
            }
        }
    }
}

template<std::size_t N>
void tensor(const OrtApi& api, const OrtMemoryInfo* memory, OrtOwner<OrtValue>& result,
            void* data, std::size_t bytes, const std::array<std::int64_t, N>& shape,
            ONNXTensorElementDataType element) {
    check(api, api.CreateTensorWithDataAsOrtValue(
        memory, data, bytes, shape.data(), N, element, result.out()));
}
#endif

Sample checked_integer(double value) {
    if (!(value >= 0 && value < 0x1p64)) {
        throw std::invalid_argument("Silero sample duration out of range");
    }
    return static_cast<Sample>(value);
}

Sample round_even(double value) {
    const double whole = std::floor(value);
    const Sample lower = checked_integer(whole);
    const double fraction = value - whole;
    return lower + (fraction > .5 || (fraction == .5 && (lower & 1)));
}

struct Parameters {
    explicit Parameters(const Config& c)
        : threshold(c.classify_threshold), negative(std::max(threshold - .15, .01)),
          normalize(!c.no_normalize) {
        if (!(threshold > 0 && threshold <= 1) || !std::isfinite(c.classify_window) ||
            c.classify_window < .032 || !std::isfinite(c.max_speech_ms) || c.max_speech_ms <= 0 ||
            !std::isfinite(c.min_speech_ms) || c.min_speech_ms < 0 ||
            !std::isfinite(c.min_silence_ms) || c.min_silence_ms < 0 ||
            !std::isfinite(c.pad_ms) || c.pad_ms < 0) {
            throw std::invalid_argument("invalid Silero configuration");
        }
        if (c.max_gain_db && !(*c.max_gain_db >= 0 && *c.max_gain_db <= 100)) {
            throw std::invalid_argument("invalid Silero gain cap");
        }
        max_gain = c.max_gain_db ? std::pow(10., *c.max_gain_db / 20) :
                                   std::numeric_limits<double>::infinity();
        limit = round_even(c.classify_window * sample_rate);
        machine = checked_integer(std::ceil(c.max_speech_ms * sample_rate / 1000));
        min_speech = round_even(c.min_speech_ms * sample_rate / 1000);
        min_silence = round_even(c.min_silence_ms * sample_rate / 1000);
        pad = round_even(c.pad_ms * sample_rate / 1000);
    }

    double threshold;
    double negative;
    bool normalize;
    double max_gain;
    Sample limit;
    Sample machine;
    Sample min_speech;
    Sample min_silence;
    Sample pad;
};

}  // namespace

struct Model::Impl {
    Impl(const std::string& model_path, const std::string& runtime_library, unsigned threads)
#ifndef SILERO_NATIVE_ONLY
        : library(runtime_library), api(runtime_api(library)), env(api.ReleaseEnv),
          session(api.ReleaseSession), memory(api.ReleaseMemoryInfo)
#ifdef SILERO_EXPERIMENT_ORT_ENCODER
          , encoder(api.ReleaseSession)
#endif
#endif
    {
        if (!threads || threads > unsigned(std::numeric_limits<int>::max())) {
            throw std::invalid_argument("invalid Silero thread count");
        }
#ifdef SILERO_NATIVE_ONLY
        (void)runtime_library;
#else
        check(api, api.CreateEnv(ORT_LOGGING_LEVEL_ERROR, "silero", env.out()));
        check(api, api.DisableTelemetryEvents(env.get()));
        OrtOwner<OrtSessionOptions> options(api.ReleaseSessionOptions);
        check(api, api.CreateSessionOptions(options.out()));
        check(api, api.SetInterOpNumThreads(options.get(), 1));
        check(api, api.SetIntraOpNumThreads(options.get(), static_cast<int>(threads)));
        check(api, api.SetSessionLogSeverityLevel(options.get(), 3));
        check(api, api.CreateSession(env.get(), model_path.c_str(), options.get(), session.out()));
        check(api, api.CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, memory.out()));

        OrtAllocator* allocator = nullptr;
        check(api, api.GetAllocatorWithDefaultOptions(&allocator));
        std::size_t inputs, outputs;
        check(api, api.SessionGetInputCount(session.get(), &inputs));
        check(api, api.SessionGetOutputCount(session.get(), &outputs));
        if (inputs != input_names.size() || outputs != output_names.size()) {
            throw std::runtime_error("unexpected Silero port count");
        }
        auto* s = session.get();
        constexpr auto fp = ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
        validate_port(api, s, *allocator, true, 0, input_names[0], fp, input_shape);
        validate_port(api, s, *allocator, true, 1, input_names[1], fp, state_shape);
        validate_port(api, s, *allocator, true, 2, input_names[2],
                      ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, rate_shape);
        validate_port(api, s, *allocator, false, 0, output_names[0], fp, score_shape);
        validate_port(api, s, *allocator, false, 1, output_names[1], fp, state_shape);
#endif
#ifdef SILERO_EXPERIMENT_DIRECT_DECODER
        if (!__builtin_cpu_supports("avx2") || !__builtin_cpu_supports("fma")) {
            throw std::runtime_error("the experimental Silero decoder requires AVX2 and FMA");
        }
#ifdef SILERO_EXPERIMENT_ORT_ENCODER
        const auto encoder_path = model_path + encoder_suffix;
        check(api, api.CreateSession(env.get(), encoder_path.c_str(), options.get(), encoder.out()));
        check(api, api.SessionGetInputCount(encoder.get(), &inputs));
        check(api, api.SessionGetOutputCount(encoder.get(), &outputs));
        if (inputs != 1 || outputs != 1) throw std::runtime_error("unexpected Silero encoder port count");
        validate_port(api, encoder.get(), *allocator, true, 0, encoder_input_name, fp, encoder_input_shape);
        validate_port(api, encoder.get(), *allocator, false, 0, encoder_output, fp, encoder_shape);
#else
        std::ifstream encoder_file(model_path + ".encoder.bin", std::ios::binary);
        if (!encoder_file) throw std::runtime_error("missing Silero encoder parameters");
        auto parameters = std::make_unique<amd_encoder8k::Parameters>();
        read_float_data(encoder_file, *parameters);
        if (encoder_file.peek() != std::char_traits<char>::eof()) {
            throw std::runtime_error("unexpected bytes in Silero encoder parameters");
        }
        native_encoder = std::make_unique<const amd_encoder8k::Packed>(*parameters);
#endif
        std::ifstream weights(model_path + ".decoder.bin", std::ios::binary);
        if (!weights) throw std::runtime_error("missing Silero decoder parameters");
        decoder = std::make_unique<const DecoderWeights>(weights);
#ifdef SILERO_EXPERIMENT_DIRECT_STFT
        std::ifstream basis_file(model_path + ".stft.bin", std::ios::binary);
        if (!basis_file) throw std::runtime_error("missing Silero STFT basis");
        amd_stft8k::Basis basis;
        read_float_data(basis_file, basis);
        if (basis_file.peek() != std::char_traits<char>::eof()) {
            throw std::runtime_error("unexpected bytes in Silero STFT basis");
        }
        stft = std::make_unique<const amd_stft8k::Packed>(basis);
#endif
#endif
    }

#ifndef SILERO_NATIVE_ONLY
    Library library;
    const OrtApi& api;
    OrtOwner<OrtEnv> env;
    OrtOwner<OrtSession> session;
    OrtOwner<OrtMemoryInfo> memory;
#endif
#ifdef SILERO_EXPERIMENT_DIRECT_DECODER
#ifdef SILERO_EXPERIMENT_ORT_ENCODER
    OrtOwner<OrtSession> encoder;
#else
    std::unique_ptr<const amd_encoder8k::Packed> native_encoder;
#endif
    std::unique_ptr<const DecoderWeights> decoder;
#ifdef SILERO_EXPERIMENT_DIRECT_STFT
    std::unique_ptr<const amd_stft8k::Packed> stft;
#endif
#endif
};

struct Stream::Impl {
    Impl(const Model::Impl& model, const Config& config)
        : model(model), params(config)
#ifndef SILERO_NATIVE_ONLY
          , input_value(model.api.ReleaseValue),
          rate_value(model.api.ReleaseValue), score_value(model.api.ReleaseValue),
          state_a_value(model.api.ReleaseValue), state_b_value(model.api.ReleaseValue)
#ifdef SILERO_EXPERIMENT_ORT_ENCODER
          , encoded_value(model.api.ReleaseValue)
#ifdef SILERO_EXPERIMENT_DIRECT_STFT
          , magnitude_value(model.api.ReleaseValue)
#endif
#endif
#endif
    {
#ifndef SILERO_NATIVE_ONLY
        const auto& api = model.api;
        const auto* memory = model.memory.get();
        constexpr auto fp = ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
        tensor(api, memory, input_value, input.data(), sizeof(input), input_shape, fp);
        tensor(api, memory, rate_value, &rate, sizeof(rate), rate_shape,
               ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64);
        tensor(api, memory, score_value, &score, sizeof(score), score_shape, fp);
        tensor(api, memory, state_a_value, state_a.data(), sizeof(state_a), state_shape, fp);
        tensor(api, memory, state_b_value, state_b.data(), sizeof(state_b), state_shape, fp);
#ifdef SILERO_EXPERIMENT_ORT_ENCODER
        tensor(api, memory, encoded_value, encoded.data(), sizeof(encoded), encoder_shape, fp);
#ifdef SILERO_EXPERIMENT_DIRECT_STFT
        tensor(api, memory, magnitude_value, magnitude.data(), sizeof(magnitude), encoder_input_shape, fp);
#endif
#endif
        state_in = state_a_value.get();
        state_out = state_b_value.get();
#endif
    }

    void candidate(Sample begin, Sample end, Sample now, bool closed) noexcept {
        if (closed) summary.closed_candidate = Candidate{begin, end};
        if (end - begin < params.min_speech) return;
        Sample lo = begin > params.pad ? begin - params.pad : 0;
        Sample hi = end + (closed ? std::min(params.pad, now - end) : 0);
        if (last_segment && lo <= last_segment->end) {
            lo = last_segment->start;
            hi = std::max(hi, last_segment->end);
        }
        summary.longest = std::max(summary.longest, hi - lo);
        if (closed) last_segment = Candidate{lo, hi};
        if (!summary.first_machine && summary.longest >= params.machine) {
            summary.first_machine = summary.received;
        }
    }

    void segment(float probability, Sample begin, Sample end) noexcept {
        if (!start) {
            if (probability >= params.threshold) {
                start = begin;
                gap.reset();
            }
        } else if (probability >= params.threshold) {
            gap.reset();
        } else if (probability < params.negative) {
            if (!gap) gap = begin;
            if (begin - *gap >= params.min_silence) {
                candidate(*start, *gap, end, true);
                start.reset();
                gap.reset();
            }
        }
        if (start) {
            const Sample confirmed_end = gap.value_or(end);
            summary.active_candidate = Candidate{*start, confirmed_end};
            candidate(*start, confirmed_end, end, false);
        } else {
            summary.active_candidate.reset();
        }
    }

    float prepare(std::size_t count) noexcept {
        std::copy(context.begin(), context.end(), input.begin());
        std::copy(buffer.begin(), buffer.end(), input.begin() + context_samples);
        float gain = 1.f;
        if (params.normalize) {
            float chunk_peak = 0.f;
            for (std::size_t j = 0; j < count; ++j) {
                chunk_peak = std::max(chunk_peak, std::abs(buffer[j]));
            }
            if (chunk_peak > .005) {
                peak = std::max(peak, double(chunk_peak));
                if (peak > 1e-9 && peak < target_peak) {
                    gain = static_cast<float>(std::min(params.max_gain, target_peak / peak));
                    for (auto i = input.begin() + context_samples; i != input.end(); ++i) {
                        *i *= gain;
                    }
                }
            }
        }

        return gain;
    }

    void commit(std::size_t count, float gain, std::uint64_t inference_ns) noexcept {
        const Sample begin = summary.processed;
        const Sample end = begin + count;
        summary.inference_ns += inference_ns;
#ifdef SILERO_NATIVE_ONLY
        state_a_active = !state_a_active;
#else
        std::swap(state_in, state_out);
#endif
        std::copy(input.end() - context_samples, input.end(), context.begin());
        ++summary.frames;
        summary.processed = end;
        summary.probability = score;
        segment(score, begin, end);
        if (trace) {
            const Frame frame{summary.frames, begin, end, summary.received, score, gain,
                              count != window_samples, summary.longest, summary.first_machine,
                              summary.active_candidate, summary.closed_candidate};
            trace(trace_context, frame);
        }
    }

    void infer(std::size_t count) {
        const float gain = prepare(count);
#ifdef SILERO_EXPERIMENT_DIRECT_DECODER
        infer_width_one(count, gain);
#else
        const OrtValue* inputs[] = {input_value.get(), state_in, rate_value.get()};
        OrtValue* outputs[] = {score_value.get(), state_out};
        const auto start_time = std::chrono::steady_clock::now();
        check(model.api, model.api.Run(model.session.get(), nullptr, input_names.data(),
                                       inputs, input_names.size(), output_names.data(),
                                       output_names.size(), outputs));
        const auto elapsed = std::chrono::steady_clock::now() - start_time;
        commit(count, gain, std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
#endif
    }

#ifdef SILERO_EXPERIMENT_DIRECT_DECODER
    struct DirectOutput {
        direct8k::State state;
        float probability;
    };

    DirectOutput compute_direct() {
#ifdef AMD_PROFILE_STAGES
        amd_cpu_stages::Span cpu(amd_cpu_stages::Direct);
#endif
#ifdef SILERO_EXPERIMENT_DIRECT_STFT
        model.stft->magnitude(input, magnitude);
#endif
#ifdef SILERO_EXPERIMENT_NATIVE_ENCODER
        model.native_encoder->encode(magnitude, encoded);
#else
#ifdef SILERO_EXPERIMENT_DIRECT_STFT
        const OrtValue* input_tensor = magnitude_value.get();
#else
        const OrtValue* input_tensor = input_value.get();
#endif
        OrtValue* encoded_tensor = encoded_value.get();
        check(model.api, model.api.Run(model.encoder.get(), nullptr, &encoder_input_name, &input_tensor, 1,
                                      &encoder_output, 1, &encoded_tensor));
#endif
#ifdef SILERO_NATIVE_ONLY
        const auto& old_values = state_a_active ? state_a : state_b;
#else
        const auto& old_values = state_in == state_a_value.get() ? state_a : state_b;
#endif
        direct8k::State old;
        std::copy_n(old_values.begin(), direct8k::units, old.h.begin());
        std::copy_n(old_values.begin() + direct8k::units, direct8k::units, old.c.begin());
        const auto& weights = *model.decoder;
        const auto next = direct8k::recurrent(weights.hh, weights.ih, encoded, old);
        return {next, direct8k::head_score(direct8k::head_logit(next.h, weights.head, weights.bias))};
    }

    void store_direct(const DirectOutput& result) noexcept {
#ifdef SILERO_NATIVE_ONLY
        auto& next_values = state_a_active ? state_b : state_a;
#else
        auto& next_values = state_out == state_a_value.get() ? state_a : state_b;
#endif
        score = result.probability;
        std::copy(result.state.h.begin(), result.state.h.end(), next_values.begin());
        std::copy(result.state.c.begin(), result.state.c.end(), next_values.begin() + direct8k::units);
    }

#ifdef SILERO_EXPERIMENT_DIRECT_DECODER_ORACLE
    static bool same_direct(const DirectOutput& actual, float expected_probability,
                            const float* expected_h, const float* expected_c) noexcept {
        return !std::memcmp(&actual.probability, &expected_probability, sizeof(float)) &&
               !std::memcmp(actual.state.h.data(), expected_h, sizeof(actual.state.h)) &&
               !std::memcmp(actual.state.c.data(), expected_c, sizeof(actual.state.c));
    }
#endif

    void infer_width_one(std::size_t count, float gain) {
        const auto start_time = std::chrono::steady_clock::now();
        const auto result = compute_direct();
#ifdef SILERO_EXPERIMENT_DIRECT_DECODER_ORACLE
        const OrtValue* inputs[] = {input_value.get(), state_in, rate_value.get()};
        OrtValue* outputs[] = {score_value.get(), state_out};
        check(model.api, model.api.Run(model.session.get(), nullptr, input_names.data(), inputs, input_names.size(),
                                      output_names.data(), output_names.size(), outputs));
        const auto& next_values = state_out == state_a_value.get() ? state_a : state_b;
        if (!same_direct(result, score, next_values.data(), next_values.data() + direct8k::units)) {
            throw std::runtime_error("Silero decoder or encoder differs from the complete model");
        }
#endif
        store_direct(result);
        const auto elapsed = std::chrono::steady_clock::now() - start_time;
        commit(count, gain, std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
    }
#endif

#ifdef SILERO_EXPERIMENT_BATCH
    void stage(std::size_t count) {
        if (pending_count) throw std::logic_error("Silero already has a pending window");
        pending_gain = prepare(count);
        pending_count = count;
    }
#endif

    void append(const std::int16_t* pcm, std::size_t count
#ifdef SILERO_EXPERIMENT_BATCH
                , bool deferred = false
#endif
    ) {
        if (!count) return;
        constexpr double to_float = 1.0 / 32768.0;
        if (!hp_started) {
            const double x = pcm[0] * to_float;
            z0 = initial_z0 * x;
            z1 = initial_z1 * x;
            hp_started = true;
        }
        summary.received += count;
        for (std::size_t j = 0; j < count; ++j) {
            const double x = pcm[j] * to_float;
            const double y = b0 * x + z0;
            z0 = z1 + b1 * x - a1 * y;
            z1 = b2 * x - a2 * y;
            buffer[fill++] = static_cast<float>(y);
            if (fill == window_samples) {
#ifdef SILERO_EXPERIMENT_BATCH
                if (deferred) stage(window_samples);
                else
#endif
                infer(window_samples);
                fill = 0;
            }
        }
    }

    const Model::Impl& model;
    const Parameters params;
    Result summary;
    std::array<float, context_samples> context{};
    std::array<float, context_samples + window_samples> input{};
    std::array<float, window_samples> buffer{};
    std::array<float, state_elements> state_a{}, state_b{};
#ifndef SILERO_NATIVE_ONLY
    std::int64_t rate = sample_rate;
#endif
    float score = 0.f;
#ifdef SILERO_NATIVE_ONLY
    bool state_a_active = true;
#else
    OrtOwner<OrtValue> input_value, rate_value, score_value, state_a_value, state_b_value;
#endif
#ifdef SILERO_EXPERIMENT_DIRECT_DECODER
    direct8k::Vector encoded{};
#ifdef SILERO_EXPERIMENT_ORT_ENCODER
    OrtOwner<OrtValue> encoded_value;
#endif
#ifdef SILERO_EXPERIMENT_DIRECT_STFT
    amd_stft8k::Magnitude magnitude{};
#ifdef SILERO_EXPERIMENT_ORT_ENCODER
    OrtOwner<OrtValue> magnitude_value;
#endif
#endif
#endif
#ifndef SILERO_NATIVE_ONLY
    OrtValue* state_in = nullptr;
    OrtValue* state_out = nullptr;
#endif
    std::size_t fill = 0;
#ifdef SILERO_EXPERIMENT_BATCH
    std::size_t pending_count = 0;
    float pending_gain = 1.f;
    bool awaiting_close = false;
#endif
    double peak = 0, z0 = 0, z1 = 0;
    bool hp_started = false;
    bool failed = false;
    std::optional<Sample> start, gap;
    std::optional<Candidate> last_segment;
    Trace trace = nullptr;
    void* trace_context = nullptr;
};

Model::Model(const std::string& model_path, const std::string& runtime_library, unsigned threads)
    : impl_(std::make_unique<Impl>(model_path, runtime_library, threads)) {}

Model::~Model() = default;

Stream::Stream(const Model& model, Config config)
    : impl_(std::make_unique<Impl>(*model.impl_, config)) {}

Stream::~Stream() = default;

#ifdef AMD_EXPERIMENT_REUSE_SESSION
void Stream::reset() noexcept {
    auto& s = *impl_;
    s.summary = {};
    s.context.fill(0.f);
    s.input.fill(0.f);
    s.buffer.fill(0.f);
    s.state_a.fill(0.f);
    s.state_b.fill(0.f);
    s.score = 0.f;
#ifdef SILERO_NATIVE_ONLY
    s.state_a_active = true;
#else
    s.state_in = s.state_a_value.get();
    s.state_out = s.state_b_value.get();
#endif
    s.fill = 0;
#ifdef SILERO_EXPERIMENT_BATCH
    s.pending_count = 0;
    s.pending_gain = 1.f;
    s.awaiting_close = false;
#endif
    s.peak = s.z0 = s.z1 = 0;
    s.hp_started = s.failed = false;
    s.start.reset();
    s.gap.reset();
    s.last_segment.reset();
}
#endif

bool Stream::push(const std::int16_t* pcm, std::size_t count) {
    auto& s = *impl_;
    if (s.summary.finished || s.failed) throw std::logic_error("Silero stream is closed");
#ifdef SILERO_EXPERIMENT_BATCH
    if (s.pending_count || s.awaiting_close) throw std::logic_error("Silero has pending deferred work");
#endif
    if (count > packet_samples || (!pcm && count)) throw std::invalid_argument("invalid Silero packet");
    const bool decided = s.summary.first_machine.has_value();
    const auto accepted = std::min<Sample>(count, s.params.limit - s.summary.received);
    s.summary.closed_candidate.reset();
    try {
        s.append(pcm, accepted);
    } catch (...) {
        s.failed = true;
        throw;
    }
    return !decided && s.summary.first_machine.has_value();
}

bool Stream::finish() {
    auto& s = *impl_;
    if (s.failed) throw std::logic_error("Silero stream is closed");
    if (s.summary.finished) return false;
#ifdef SILERO_EXPERIMENT_BATCH
    if (s.pending_count || s.awaiting_close) throw std::logic_error("Silero has pending deferred work");
#endif
    const bool decided = s.summary.first_machine.has_value();
    s.summary.closed_candidate.reset();
    try {
        if (s.fill) {
            std::fill(s.buffer.begin() + s.fill, s.buffer.end(), 0.f);
            s.infer(s.fill);
            s.fill = 0;
        }
        if (s.start) {
            const Sample end = s.gap.value_or(s.summary.processed);
            s.candidate(*s.start, end, s.summary.processed, true);
            s.summary.active_candidate.reset();
        }
        s.summary.finished = true;
    } catch (...) {
        s.failed = true;
        throw;
    }
    return !decided && s.summary.first_machine.has_value();
}

const Result& Stream::result() const noexcept { return impl_->summary; }

void Stream::set_trace(Trace hook, void* context) noexcept {
    impl_->trace = hook;
    impl_->trace_context = context;
}

#ifdef SILERO_EXPERIMENT_BATCH
void Stream::defer_packet(const std::int16_t* pcm, std::size_t count) {
    auto& s = *impl_;
    if (s.summary.finished || s.failed || s.pending_count || s.awaiting_close)
        throw std::logic_error("Silero stream unavailable");
    if (count > packet_samples || (!pcm && count)) throw std::invalid_argument("invalid Silero packet");
    s.summary.closed_candidate.reset();
    s.append(pcm, std::min<Sample>(count, s.params.limit - s.summary.received), true);
}

void Stream::defer_finish() {
    auto& s = *impl_;
    if (s.summary.finished || s.failed || s.pending_count || s.awaiting_close)
        throw std::logic_error("Silero stream unavailable");
    s.awaiting_close = true;
    s.summary.closed_candidate.reset();
    if (s.fill) {
        std::fill(s.buffer.begin() + s.fill, s.buffer.end(), 0.f);
        s.stage(s.fill);
        s.fill = 0;
    }
}

void Stream::close_deferred() {
    auto& s = *impl_;
    if (s.failed) throw std::logic_error("Silero stream is closed");
    if (s.summary.finished) return;
    if (!s.awaiting_close || s.pending_count || s.fill)
        throw std::logic_error("Silero EOF has not been prepared or drained");
    if (s.start) {
        const auto end = s.gap.value_or(s.summary.processed);
        s.candidate(*s.start, end, s.summary.processed, true);
        s.summary.active_candidate.reset();
    }
    s.summary.finished = true;
}

bool Stream::frame_pending() const noexcept { return impl_->pending_count != 0; }

struct Batch::Impl {
    const Model::Impl& model;
#ifdef SILERO_NATIVE_ONLY
    explicit Impl(const Model& shared) noexcept : model(*shared.impl_) {}
#else
    std::int64_t rate = sample_rate;
    std::array<float, capacity * input_shape[1]> input{};
    std::array<float, capacity * state_elements> previous{}, next{};
    std::array<float, capacity> scores{};
    OrtOwner<OrtValue> rate_value;
    struct Binding {
        OrtOwner<OrtValue> input, previous, next, scores;
        Binding(Impl& self, unsigned count)
            : input(self.model.api.ReleaseValue), previous(self.model.api.ReleaseValue),
              next(self.model.api.ReleaseValue), scores(self.model.api.ReleaseValue) {
            const auto& api = self.model.api;
            const auto* memory = self.model.memory.get();
            constexpr auto fp = ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
            const std::array<std::int64_t, 2> batch_input{count, input_shape[1]}, batch_scores{count, 1};
            const std::array<std::int64_t, 3> batch_state{2, count, 128};
            tensor(api, memory, input, self.input.data(), count * input_shape[1] * sizeof(float), batch_input, fp);
            tensor(api, memory, scores, self.scores.data(), count * sizeof(float), batch_scores, fp);
            tensor(api, memory, previous, self.previous.data(), count * state_elements * sizeof(float), batch_state, fp);
            tensor(api, memory, next, self.next.data(), count * state_elements * sizeof(float), batch_state, fp);
        }
    };
    std::array<std::optional<Binding>, capacity> bindings{};

    explicit Impl(const Model& shared) : model(*shared.impl_), rate_value(model.api.ReleaseValue) {
        tensor(model.api, model.memory.get(), rate_value, &rate, sizeof(rate), rate_shape,
               ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64);
        for (unsigned i = 0; i < capacity; ++i) bindings[i].emplace(*this, i + 1);
    }
#endif
};

Batch::Batch(const Model& model) : impl_(std::make_unique<Impl>(model)) {}
Batch::~Batch() = default;

void Batch::run(Stream* const* streams, unsigned count) {
    if (!count) return;
    if (!streams || count > capacity) throw std::invalid_argument("invalid Silero batch size");
    auto& batch = *impl_;
    const auto validate_lane = [&](unsigned i) {
        if (!streams[i] || &streams[i]->impl_->model != &batch.model || !streams[i]->frame_pending() ||
            std::find(streams, streams + i, streams[i]) != streams + i)
            throw std::invalid_argument("invalid or repeated Silero batch lane");
    };
    const auto mark_failed = [&] {
        for (unsigned i = 0; i < count; ++i) {
            auto& lane = *streams[i]->impl_;
            lane.failed = true;
            lane.pending_count = 0;
        }
    };
#ifdef SILERO_EXPERIMENT_DIRECT_DECODER
    if (count == 1) {
        validate_lane(0);
        auto& lane = *streams[0]->impl_;
        try {
            lane.infer_width_one(lane.pending_count, lane.pending_gain);
            lane.pending_count = 0;
        } catch (...) {
            mark_failed();
            throw;
        }
        return;
    }
#endif
#ifdef SILERO_EXPERIMENT_DIRECT_BATCH_LIMIT
    constexpr unsigned direct_limit = SILERO_EXPERIMENT_DIRECT_BATCH_LIMIT;
#ifdef SILERO_NATIVE_ONLY
    static_assert(direct_limit == capacity, "The native path must support every allowed batch width");
#endif
    const bool direct_batch = count <= direct_limit;
#ifndef SILERO_EXPERIMENT_DIRECT_DECODER_ORACLE
    if (direct_batch) {
        for (unsigned i = 0; i < count; ++i) validate_lane(i);
        const auto start = std::chrono::steady_clock::now();
        try {
            for (unsigned i = 0; i < count; ++i) {
                auto& lane = *streams[i]->impl_;
                lane.store_direct(lane.compute_direct());
            }
        } catch (...) {
            mark_failed();
            throw;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start);
        for (unsigned i = 0; i < count; ++i) {
            auto& lane = *streams[i]->impl_;
            lane.commit(lane.pending_count, lane.pending_gain, elapsed.count() / count);
            lane.pending_count = 0;
        }
        return;
    }
#endif
#endif
#ifndef SILERO_NATIVE_ONLY
    const auto& binding = *batch.bindings[count - 1];
    for (unsigned i = 0; i < count; ++i) {
        validate_lane(i);
        const auto& lane = *streams[i]->impl_;
        const auto& state = lane.state_in == lane.state_a_value.get() ? lane.state_a : lane.state_b;
        std::copy(lane.input.begin(), lane.input.end(), batch.input.begin() + i * input_shape[1]);
        for (unsigned h = 0; h < 2; ++h)
            std::copy_n(state.data() + h * 128, 128, batch.previous.data() + (h * count + i) * 128);
    }
    const OrtValue* inputs[] = {binding.input.get(), binding.previous.get(), batch.rate_value.get()};
    OrtValue* outputs[] = {binding.scores.get(), binding.next.get()};
    const auto start_time = std::chrono::steady_clock::now();
#ifdef AMD_PROFILE_STAGES
    const auto run = [&] {
        amd_cpu_stages::Span cpu(amd_cpu_stages::Runtime, count);
        return batch.model.api.Run(batch.model.session.get(), nullptr, input_names.data(), inputs, input_names.size(),
                                   output_names.data(), output_names.size(), outputs);
    };
    if (auto* error = run()) {
#else
    if (auto* error = batch.model.api.Run(batch.model.session.get(), nullptr, input_names.data(),
            inputs, input_names.size(), output_names.data(), output_names.size(), outputs)) {
#endif
        mark_failed();
        check(batch.model.api, error);
    }
#if defined(SILERO_EXPERIMENT_DIRECT_BATCH_LIMIT) && defined(SILERO_EXPERIMENT_DIRECT_DECODER_ORACLE)
    if (direct_batch) {
        try {
            for (unsigned i = 0; i < count; ++i) {
                auto& lane = *streams[i]->impl_;
                const auto direct = lane.compute_direct();
                const auto* h = batch.next.data() + i * direct8k::units;
                const auto* c = h + count * direct8k::units;
                if (!Stream::Impl::same_direct(direct, batch.scores[i], h, c)) {
                    throw std::runtime_error("Silero native batch differs from the complete model");
                }
            }
        } catch (...) {
            mark_failed();
            throw;
        }
    }
#endif
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start_time);
    for (unsigned i = 0; i < count; ++i) {
        auto& lane = *streams[i]->impl_;
        auto& state = lane.state_out == lane.state_a_value.get() ? lane.state_a : lane.state_b;
        for (unsigned h = 0; h < 2; ++h)
            std::copy_n(batch.next.data() + (h * count + i) * 128, 128, state.data() + h * 128);
        lane.score = batch.scores[i];
        lane.commit(lane.pending_count, lane.pending_gain, elapsed.count() / count);
        lane.pending_count = 0;
    }
#endif
}
#endif

}  // namespace silero
