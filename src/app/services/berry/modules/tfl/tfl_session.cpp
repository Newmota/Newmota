/*
  tfl_session.cpp - The TFL session behind the Berry module

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Adapted from Tasmota xdrv_52_3_berry_tf_lite_micro.ino,
  Copyright (C) 2022 Christian Baars & Stephan Hadinger, GPL version 3 or later.
*/
/** @file tfl_session.cpp
 * @brief After Tasmota's xdrv_52_3_berry_tf_lite_micro.ino.
 *
 * An inference task builds and runs the model. With the microphone, a capture task of higher
 * priority turns the sound into features, one slice per stride, and passes them on through a ring.
 * Both tasks are steps of platform::audio_worker, so joining them bounds every use of the session.
 */
#include "services/berry/modules/tfl/tfl_session.h"

#include "newmota/log.h"
#include "newmota/platform/audio_worker.h"
#include "newmota/platform/platform.h"
#include "services/berry/modules/tfl/slice_ring.h"
#include "services/berry/modules/tfl/tfl_model.h"
#if USE_I2S
#include "drivers/audio/audio_session.h"
#include "drivers/audio/audio_settings.h"
#include "drivers/audio/i2s_service.h"
#include "services/berry/modules/tfl/feature_extractor.h"
#include "services/berry/modules/tfl/sample_window.h"
#endif

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

namespace newmota::tfl {
namespace {
namespace audio_worker = platform::audio_worker;

constexpr std::size_t kInferenceStackBytes = 8192U;
constexpr std::size_t kCaptureStackBytes = 5120U;
/** @brief How often a task looks for work. */
constexpr std::uint32_t kPollMilliseconds = 5U;
constexpr std::uint32_t kSampleRate = 16000U;
constexpr std::size_t kSamplesPerMillisecond = kSampleRate / 1000U;

enum class State : std::uint8_t {
    preparing, ///< The inference task builds the interpreter.
    prepared,  ///< It has; the application task sets up what depends on the tensors.
    running,
    failed,
};

#if USE_I2S
/** @brief Tasmota's descriptor, byte for byte. */
struct Descriptor {
    std::uint8_t channel_format; ///< Unused.
    std::uint8_t preamplifier;   ///< Unused; the gain comes from the I2S settings.
    std::uint8_t slice_milliseconds, stride_milliseconds;
    std::uint8_t filters;
    std::uint8_t coefficients; ///< 0 selects MFE.
    std::uint8_t fft_bits;
    std::uint8_t maximum_invocations; ///< Per second.
    std::uint8_t noise_floor_db;
    std::uint8_t preemphasis_percent;
};

static_assert(sizeof(Descriptor) == kMicrophoneDescriptorBytes);

/** @brief DMA frames per block: with four blocks, 64 ms in which the capture task may be late. */
constexpr std::uint16_t kDmaFrames = 256U;
/** @brief Slices one capture step computes at most, so that a slow chip still runs the rest. */
constexpr int kMaximumSlicesPerStep = 8;

struct Microphone {
    Descriptor descriptor{};
    i2s::Handle handle{};
    audio_worker::Worker worker{};
    FeatureExtractor extractor{};
    SampleWindow window{};
    std::unique_ptr<float[]> values{};
    SliceRing features{};
    std::atomic<bool> failed{false};
    /** @brief Slices to wait for before the first run, and the count at the last run. */
    std::uint32_t warm_up{}, used{};
    std::uint32_t last_run{};
};
#endif

struct Session {
    std::atomic<State> state{State::preparing};
    bool loaded{};
    const std::uint8_t* model_data{};
    std::size_t model_size{};
    Model model{};
    LogRing log{};
    audio_worker::Worker worker{};
    /** @brief Set by input(), cleared by the inference task after the run. */
    std::atomic<bool> input_pending{false};
    SliceRing results{};
    std::uint32_t results_read{};
    std::atomic<std::uint32_t> run_milliseconds{0};
#if USE_I2S
    std::unique_ptr<Microphone> microphone{};
#endif
};

std::unique_ptr<Session> session{};

/** @brief Logs from the inference task; the application task uses AddLog(). */
void fail(Session& s, const char* const message) {
    s.log.push(message, std::strlen(message));
    s.state.store(State::failed, std::memory_order_release);
}

#if USE_I2S
/** @brief Applies the I2S settings' microphone gain, clipping at full scale. */
void apply_gain(std::int16_t* const samples, const std::size_t count) {
    const std::int32_t gain = audio::input_gain();
    if (gain == kUnityInputGain)
        return;
    for (std::size_t i = 0; i < count; ++i)
        samples[i] = static_cast<std::int16_t>(std::clamp<std::int32_t>(
            std::int32_t{samples[i]} * gain / kUnityInputGain,
            std::numeric_limits<std::int16_t>::min(), std::numeric_limits<std::int16_t>::max()));
}

/** @brief Capture task: reads what the microphone has and turns complete frames into slices. */
void capture_step(void* const context) {
    auto& s = *static_cast<Session*>(context);
    auto& mic = *s.microphone;
    // Without inference, nobody needs more features.
    if (mic.failed.load(std::memory_order_relaxed) ||
        s.state.load(std::memory_order_relaxed) == State::failed)
        return;
    for (int slices = 0; slices < kMaximumSlicesPerStep;) {
        std::size_t room{};
        auto* const samples = mic.window.space(room);
        const auto read = i2s::read(
            mic.handle, reinterpret_cast<std::uint8_t*>(samples), room * sizeof(std::int16_t));
        if (read.result != i2s::Result::success) {
            mic.failed.store(true, std::memory_order_relaxed);
            return;
        }
        const auto count = read.count / sizeof(std::int16_t);
        if (count == 0U)
            return;
        apply_gain(samples, count);
        mic.window.commit(count);
        if (!mic.window.ready())
            continue;
        mic.extractor.compute(mic.window.frame(), mic.window.previous(), mic.values.get());
        auto* const slice = reinterpret_cast<std::int8_t*>(mic.features.next());
        for (std::size_t i = 0; i < mic.features.slice_bytes(); ++i)
            slice[i] = quantize(s.model.input(), mic.values[i]);
        mic.features.publish();
        mic.window.advance();
        ++slices;
    }
}

/** @brief Inference task: fills the model's input with the latest slices when a run is due. */
bool take_features(Session& s) {
    auto& mic = *s.microphone;
    if (mic.failed.load(std::memory_order_relaxed)) {
        fail(s, "microphone read failed");
        return false;
    }
    const auto written = mic.features.written();
    if (written == mic.used || written < mic.warm_up)
        return false;
    const auto now = platform::monotonic_milliseconds();
    const auto per_second = std::max<std::uint32_t>(mic.descriptor.maximum_invocations, 1U);
    if (now - mic.last_run < 1000U / per_second)
        return false;
    if (!mic.features.copy(s.model.input().data, s.model.input().bytes, mic.used))
        return false;
    mic.last_run = now;
    return true;
}

/** @brief Fits the microphone to the model's input and starts the capture task. */
bool start_capture(Session& s) {
    auto& mic = *s.microphone;
    const auto& input = s.model.input();
    const auto features = mic.extractor.feature_count();
    if (input.type != kInt8Tensor || input.bytes % features != 0U) {
        AddLog(LogLevel::error, "TFL: model input must be int8 with a multiple of %u values",
            static_cast<unsigned>(features));
        return false;
    }
    const auto slices = input.bytes / features;
    // Tasmota waits two seconds, twice its fixed window, for the microphone to settle.
    mic.warm_up = static_cast<std::uint32_t>(2U * slices);
    mic.values.reset(new (std::nothrow) float[features]);
    if (!mic.values || !mic.features.begin(features, slices)) {
        AddLog(LogLevel::error, "TFL: no memory for the features");
        return false;
    }
    if (!audio_worker::start(mic.worker, capture_step, &s, kCaptureStackBytes, kPollMilliseconds)) {
        AddLog(LogLevel::error, "TFL: cannot create the capture task");
        return false;
    }
    AddLog(LogLevel::debug, "TFL: %u slices of %u features", static_cast<unsigned>(slices),
        static_cast<unsigned>(features));
    return true;
}

/** @brief The configured microphone, set to the format of the features. */
i2s::Config microphone_config() {
    auto config = audio::command_config().input;
    config.sample_rate = kSampleRate;
    config.sample_bits = platform::i2s::SampleWidth::bits16;
    config.pdm_pcm = true;
    if (platform::i2s::channel_count(config) > 1U)
        config.slot_mask = platform::i2s::kLeftSlotMask;
    config.dout = {};
    config.internal_tx = false;
    config.dma_frames = std::max(config.dma_frames, kDmaFrames);
    return config;
}
#endif

/** @brief Inference task: builds the interpreter first, then runs it whenever there is input. */
void inference_step(void* const context) {
    auto& s = *static_cast<Session*>(context);
    const auto state = s.state.load(std::memory_order_acquire);
    if (state == State::preparing) {
        const bool ready = s.model.prepare(s.model_data, s.model_size, s.log);
        s.state.store(ready ? State::prepared : State::failed, std::memory_order_release);
        return;
    }
    if (state != State::running)
        return;
#if USE_I2S
    if (s.microphone) {
        if (!take_features(s))
            return;
    } else
#endif
        if (!s.input_pending.load(std::memory_order_acquire))
        return;
    const auto started = platform::monotonic_milliseconds();
    if (!s.model.invoke()) {
        fail(s, "Invoke failed");
        return;
    }
    s.run_milliseconds.store(
        platform::monotonic_milliseconds() - started, std::memory_order_relaxed);
    std::memcpy(s.results.next(), s.model.output().data, s.model.output().bytes);
    s.results.publish();
    s.input_pending.store(false, std::memory_order_release);
}

/** @brief Appends formatted text to a JSON buffer. */
void append(
    char* const json, const std::size_t size, std::size_t& used, const char* const format, ...) {
    va_list arguments;
    va_start(arguments, format);
    const int length = std::vsnprintf(json + used, size - used, format, arguments);
    va_end(arguments);
    if (length > 0)
        used = std::min(used + static_cast<std::size_t>(length), size - 1U);
}

void append_shape(
    char* const json, const std::size_t size, std::size_t& used, const Tensor& tensor) {
    for (std::size_t i = 0; i < tensor.dimensions; ++i)
        append(json, size, used, i == 0U ? "%d" : ",%d", static_cast<int>(tensor.shape[i]));
}

} // namespace

void end() {
    if (!session)
        return;
#if USE_I2S
    if (session->microphone) {
        audio_worker::stop(session->microphone->worker);
        (void)i2s::close(session->microphone->handle);
    }
#endif
    audio_worker::stop(session->worker);
    session.reset();
    AddLog(LogLevel::debug, "TFL: session ended");
}

bool begin_buffer() {
    end();
    session.reset(new (std::nothrow) Session());
    if (!session)
        AddLog(LogLevel::error, "TFL: no memory for the session");
    return session != nullptr;
}

#if USE_I2S
bool begin_microphone(const std::uint8_t* const descriptor) {
    if (!begin_buffer())
        return false;
    std::unique_ptr<Microphone> mic{new (std::nothrow) Microphone()};
    if (!mic) {
        AddLog(LogLevel::error, "TFL: no memory for the microphone");
        end();
        return false;
    }
    std::memcpy(&mic->descriptor, descriptor, sizeof(mic->descriptor));
    const auto& d = mic->descriptor;
    FeatureConfig features{};
    features.sample_rate = kSampleRate;
    features.frame_samples =
        static_cast<std::uint16_t>(d.slice_milliseconds * kSamplesPerMillisecond);
    features.fft_size = d.fft_bits < 16U ? static_cast<std::uint16_t>(1U << d.fft_bits) : 0U;
    features.filters = d.filters;
    features.coefficients = d.coefficients;
    features.noise_floor_db = d.noise_floor_db;
    features.preemphasis = static_cast<float>(d.preemphasis_percent) / 100.0F;
    if (d.stride_milliseconds == 0U || !mic->extractor.begin(features) ||
        !mic->window.begin(
            features.frame_samples, d.stride_milliseconds * kSamplesPerMillisecond)) {
        AddLog(LogLevel::error, "TFL: descriptor not possible or no memory");
        end();
        return false;
    }
    const auto opened = i2s::open(microphone_config(), mic->handle);
    if (opened != i2s::Result::success) {
        AddLog(
            LogLevel::error, "TFL: cannot open the microphone (%u)", static_cast<unsigned>(opened));
        end();
        return false;
    }
    session->microphone = std::move(mic);
    return true;
}
#endif

LoadResult load(
    const std::uint8_t* const model, const std::size_t size, const std::size_t arena_bytes) {
    if (!session)
        return LoadResult::failed;
    auto& s = *session;
    if (s.loaded) {
        AddLog(LogLevel::error, "TFL: model already loaded, call begin() first");
        return LoadResult::failed;
    }
    if (!s.model.allocate(arena_bytes))
        return LoadResult::no_memory;
    s.loaded = true;
    s.model_data = model;
    s.model_size = size;
    if (!audio_worker::start(s.worker, inference_step, &s, kInferenceStackBytes, kPollMilliseconds,
            audio_worker::Role::inference)) {
        s.state.store(State::failed, std::memory_order_relaxed);
        AddLog(LogLevel::error, "TFL: cannot create the inference task");
        return LoadResult::failed;
    }
    while (s.state.load(std::memory_order_acquire) == State::preparing)
        platform::sleep_for_milliseconds(1U);
    if (s.state.load(std::memory_order_acquire) != State::prepared) {
        AddLog(LogLevel::error, "TFL: model not loaded, see TFL.log()");
        return LoadResult::failed;
    }
    bool ready = s.results.begin(s.model.output().bytes, 1U);
    if (!ready)
        AddLog(LogLevel::error, "TFL: no memory for the output");
#if USE_I2S
    ready = ready && (!s.microphone || start_capture(s));
#endif
    s.state.store(ready ? State::running : State::failed, std::memory_order_release);
    if (!ready)
        return LoadResult::failed;
    AddLog(LogLevel::debug, "TFL: model of %u bytes uses %u of %u arena bytes",
        static_cast<unsigned>(size), static_cast<unsigned>(s.model.used_arena()),
        static_cast<unsigned>(arena_bytes));
    return LoadResult::success;
}

bool input(const std::uint8_t* const data, const std::size_t size, const bool shift) {
    if (!session || session->state.load(std::memory_order_acquire) != State::running)
        return false;
    auto& s = *session;
#if USE_I2S
    if (s.microphone)
        return false;
#endif
    const auto& tensor = s.model.input();
    if (size != tensor.bytes) {
        AddLog(LogLevel::error, "TFL: input has %u bytes, the model needs %u",
            static_cast<unsigned>(size), static_cast<unsigned>(tensor.bytes));
        return false;
    }
    if (s.input_pending.load(std::memory_order_acquire))
        return false;
    if (shift) {
        for (std::size_t i = 0; i < size; ++i)
            tensor.data[i] = static_cast<std::uint8_t>(data[i] ^ 0x80U);
    } else {
        std::memcpy(tensor.data, data, size);
    }
    s.input_pending.store(true, std::memory_order_release);
    return true;
}

bool output(std::uint8_t* const data, const std::size_t size) {
    // While input is pending, the result is not new; once it is, input() takes data again.
    if (!session || session->input_pending.load(std::memory_order_acquire))
        return false;
    auto& s = *session;
    return s.results.written() != s.results_read && s.results.copy(data, size, s.results_read);
}

bool next_message(char* const line) {
    return session && session->log.pop(line);
}

bool statistics(char* const json, const std::size_t size) {
    if (!session)
        return false;
    auto& s = *session;
    const auto state = s.state.load(std::memory_order_acquire);
    if (state == State::preparing || s.model.input().data == nullptr)
        return false;
    std::size_t used = 0U;
    append(json, size, used, "{\"model\":{\"input_shape\":[");
    append_shape(json, size, used, s.model.input());
    append(json, size, used, "],\"input_type\":%u,\"output_shape\":[",
        static_cast<unsigned>(s.model.input().type));
    append_shape(json, size, used, s.model.output());
    append(json, size, used, "],\"output_type\":%u},\"session\":{\"used_arena\":%u",
        static_cast<unsigned>(s.model.output().type), static_cast<unsigned>(s.model.used_arena()));
    append(json, size, used, ",\"loop_stack\":%u",
        static_cast<unsigned>(audio_worker::stack_free_bytes(s.worker)));
#if USE_I2S
    if (s.microphone)
        append(json, size, used, ",\"audio_stack\":%u,\"overruns\":%u",
            static_cast<unsigned>(audio_worker::stack_free_bytes(s.microphone->worker)),
            static_cast<unsigned>(i2s::status(s.microphone->handle).overruns));
#endif
    append(json, size, used, ",\"invocations\":%u,\"invocation_ms\":%u}}",
        static_cast<unsigned>(s.results.written()),
        static_cast<unsigned>(s.run_milliseconds.load(std::memory_order_relaxed)));
    return true;
}

void poll() {
#if USE_I2S
    if (session && session->microphone)
        audio_worker::poll(session->microphone->worker);
#endif
}
} // namespace newmota::tfl
