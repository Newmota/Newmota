/*
  audio_session.cpp - Bounded native audio sessions

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file audio_session.cpp
 * @brief Advances each audio session by bounded native block operations.
 */
#include "drivers/audio/audio_session.h"
#include "core/storage/filesystem.h"
#include "drivers/audio/audio_ring.h"
#include "drivers/audio/audio_settings.h"
#include "newmota/log.h"
#include "newmota/platform/platform.h"
#include "newmota/platform/audio_worker.h"
#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>
#include <cstring>

namespace newmota::audio {
namespace {
constexpr std::uint32_t kTransmitDrainTimeoutMilliseconds = 2000;
/** @brief Bounds codec/copy work before the worker yields to its host. */
constexpr unsigned kMaximumCaptureStepsPerWake = 16;
/** @brief Bounds decode-ahead work per application poll. */
constexpr unsigned kMaximumDecodeStepsPerPoll = 8;
/** @brief Bounds sink writes per application poll. */
constexpr unsigned kMaximumSinkWritesPerPoll = 8;
/** @brief Bounds PCM hand-offs to the I2S driver per feed wake. */
constexpr unsigned kMaximumFeedWritesPerWake = 4;
/** @brief Native capture task floor shared by raw and MP3 capture. */
constexpr std::size_t kCaptureTaskStackBytes = 8192;
/** @brief Fixed portion of Tasmota's proven Opus capture stack reservation. */
constexpr std::size_t kOpusCaptureStackBaseBytes = 30000;
/** @brief Caps polling latency; codec passes are at most about 36 ms. */
constexpr std::uint32_t kMaximumCapturePeriodMilliseconds = 40;
/** @brief The capture period never exceeds this many DMA pages (half the usual ring). */
constexpr std::uint32_t kCapturePeriodDmaPages = 2;
/** @brief Feed task period cap; the PCM ring keeps data queued between wakes. */
constexpr std::uint32_t kFeedMaximumPeriodMilliseconds = 20;
/** @brief Encoded bytes (or raw PCM) queued between the capture task and the sink owner.
 * One second of 128 kbit/s MP3, about 0.5 s of 16 kHz mono raw PCM.
 */
constexpr std::size_t kCaptureRingBytes = 16384;
/** @brief Decoded PCM queued between the application decoder and the feed task. */
constexpr std::size_t kPlaybackRingBytes = 16384;
/** @brief Playback starts once this much PCM is queued, or the stream has ended. */
constexpr std::size_t kPlaybackPrefillBytes = 8192;
/** @brief Smallest output span offered to a decoder; fits one MP3 granule or AAC frame. */
constexpr std::size_t kMinimumDecodeSpaceBytes = 512;
/** @brief Compressed input is topped up only below this level (or when the codec starves). */
constexpr std::size_t kRefillLowWaterBytes = 2048;

/** @brief One producer (capture task), one consumer (application sink owner).
 * A full ring terminates capture explicitly; encoded bytes are never silently lost.
 */
struct Capture {
    platform::audio_worker::Worker worker{};
    Ring ring{};
    std::atomic<std::uint32_t> input_bytes{0};
    std::atomic<Result> result{Result::success};
    std::atomic<bool> finishing{false}, finished{false};
};

/** @brief The application decodes ahead into `ring`; the feed task alone drives I2S TX.
 * A stall of the application loop therefore only underruns after the ring drains.
 */
struct Playback {
    platform::audio_worker::Worker worker{};
    Ring ring{};
    std::atomic<Result> result{Result::success};
    std::atomic<bool> producer_done{false}, drained{false};
    std::atomic<std::uint32_t> output_bytes{0};
    /** Feed task only, or the application while the feed task is joined (pause). */
    std::uint32_t drain_started{};
    bool started{}, draining{};
};

/** @brief Working state of one open session: staging blocks, endpoints, codec and workers.
 * start() allocates it as one block before any endpoint (and so any TLS session) opens, and
 * release() frees it after the workers have joined, so an idle session holds no work memory.
 * It, the capture and playback blocks and their rings are in PSRAM when present.
 */
struct Work {
    std::uint32_t drain_started{};
    filesystem::FileReader reader{};
    filesystem::FileWriter writer{};
    Endpoint source{}, sink{};
    Stage codec{};
    std::unique_ptr<Capture, platform::DeleteLarge> capture{};
    std::unique_ptr<Playback, platform::DeleteLarge> playback{};
    std::array<std::uint8_t, kBlockBytes> incoming{}, outgoing{};
    /** Unconsumed compressed input is incoming[input_offset, input_size). */
    std::size_t input_size{}, input_offset{}, output_size{}, output_offset{};
    bool eof{}, finished{}, has_data{}, draining{}, starved{};
};

/** @brief Session control state stays static: an ended or failed session still reports its
 * status, and the generation rejects stale handles. `work` exists from start() to release(),
 * so a running session always has it.
 */
struct Session {
    Config config{};
    Status status{};
    std::uint32_t generation{}, started_at{};
    i2s::Handle input{}, output{}, lease{};
    std::unique_ptr<Work, platform::DeleteLarge> work{};
    bool paired{}, paused{};
};

std::array<Session, kSessionCount> sessions{};
std::uint32_t next_generation{};
CodecFactory codec_factory{};
std::array<EndpointFactory, kMaximumEndpointProviders> endpoint_providers{};
std::size_t endpoint_provider_count{};
StreamControl stream_callback{};
bool streaming{};
Config defaults{};
Handle command{};
std::atomic<std::uint8_t> gain_percent{100};
std::atomic<std::uint16_t> input_gain_q12_4{kUnityInputGain};

Session* resolve(Handle h) {
    if (h.slot >= sessions.size() || !h.generation)
        return nullptr;
    auto& s = sessions[h.slot];
    return s.generation == h.generation ? &s : nullptr;
}

Result hardware(i2s::Result r) {
    if (r == i2s::Result::success)
        return Result::success;
    if (r == i2s::Result::busy)
        return Result::busy;
    if (r == i2s::Result::unsupported)
        return Result::unsupported;
    if (r == i2s::Result::invalid_argument)
        return Result::invalid_argument;
    if (r == i2s::Result::no_memory)
        return Result::no_memory;
    return Result::hardware_error;
}

bool same_clock(const i2s::Config& a, const i2s::Config& b) {
    return (a.controller < 0 || b.controller < 0 || a.controller == b.controller) &&
           (!a.mclk.valid() || !b.mclk.valid() || a.mclk.value() == b.mclk.value()) &&
           a.bclk.value() == b.bclk.value() && a.ws.value() == b.ws.value() &&
           a.sample_rate == b.sample_rate && a.mode == b.mode && a.framing == b.framing &&
           a.role == b.role && a.sample_bits == b.sample_bits && a.slot_bits == b.slot_bits &&
           a.slots == b.slots && a.slot_mask == b.slot_mask && a.msb_right == b.msb_right &&
           a.tuning == b.tuning; // the paired lease opens both channels with one profile
}

/** @brief Joins the playback feed task; no callback runs after this returns. */
void stop_playback(Session& s) {
    auto& w = *s.work;
    if (!w.playback)
        return;
    if (w.playback->worker.native) // a pause has already joined it and kept its reading
        s.status.worker_stack_free_bytes =
            platform::audio_worker::stack_free_bytes(w.playback->worker);
    s.status.output_bytes = w.playback->output_bytes.load(std::memory_order_relaxed);
    platform::audio_worker::stop(w.playback->worker);
    w.playback.reset();
}

/** @brief Joins the workers, closes the lease (or only its channels) and the endpoints, then
 * frees the work block. File closes clear their handles even when they fail, so the block
 * always goes; a lease that fails to close stays with the session for a later stop().
 */
Result release(Session& s, bool retain_lease = false) {
    auto* const w = s.work.get();
    // Joining is mandatory before freeing buffers, the codec, or the I2S lease.
    if (w && w->capture) {
        s.status.worker_stack_free_bytes =
            platform::audio_worker::stack_free_bytes(w->capture->worker);
        platform::audio_worker::stop(w->capture->worker);
        w->capture.reset();
    }
    if (w)
        stop_playback(s);
    bool good = true;
    if (s.lease.generation) {
        const auto result = retain_lease ? i2s::deactivate(s.lease) : i2s::close(s.lease);
        if (result == i2s::Result::success) {
            s.input = s.output = {};
            if (!retain_lease)
                s.lease = {};
        } else
            good = false;
    }
    if (!w)
        return good ? Result::success : Result::hardware_error;
    if (w->reader.native)
        good = filesystem::close(w->reader) && good;
    if (w->writer.native)
        good = filesystem::close(w->writer) && good;
    if (w->source.close)
        w->source.close(w->source.context);
    if (w->sink.close)
        w->sink.close(w->sink.context);
    if (w->codec.close)
        w->codec.close(w->codec.context);
    s.work.reset();
    return good ? Result::success : Result::hardware_error;
}

void fail(Session& s, Result reason) {
    AddLog(LogLevel::error, "I2S: session failed: %s", result_name(reason));
    s.status.state = State::failed;
    s.status.result = reason;
    (void)release(s);
}

/** @brief Closes the native channels once output has ended, as Tasmota stops TX and calls
 * I2SAudioPower(false), so i2s::activity() reports TX off and amplifier power follows. The
 * lease keeps its pads and controller for a restart, and status() keeps the end counters.
 * A paired route shares one native port, so its input closes with it.
 */
Result end_output(Session& s) {
    if (!s.output.generation)
        return Result::success;
    s.status.output = i2s::status(s.output);
    if (s.input.generation)
        s.status.input = i2s::status(s.input);
    const auto result = hardware(i2s::deactivate(s.lease));
    if (result == Result::success)
        s.input = s.output = {};
    return result;
}

Result open_output(Session& s, std::uint32_t rate, std::uint8_t channels) {
    auto config = s.config.output;
    config.din = {};
    if (rate) {
        if (channels != platform::i2s::kMonoChannelCount &&
            channels != platform::i2s::kStereoChannelCount)
            return Result::codec_error;
        config.sample_rate = rate;
        config.sample_bits = platform::i2s::SampleWidth::bits16;
        config.slots = platform::i2s::kStandardSlotCount;
        config.slot_mask = channels == platform::i2s::kMonoChannelCount
                               ? platform::i2s::kLeftSlotMask
                               : platform::i2s::kStereoSlotMask;
    }
    const auto result = hardware(i2s::activate(s.lease, config));
    if (result == Result::success) {
        s.config.output = config;
        s.output = s.lease;
    }
    return result;
}

Result open_endpoint(const Config& config, bool input, Endpoint& endpoint) {
    for (std::size_t i = 0; i < endpoint_provider_count; ++i) {
        endpoint = {};
        const auto result = endpoint_providers[i](config, input, endpoint);
        if (result != Result::unsupported)
            return result;
    }
    return Result::unsupported;
}

Io read(Session& s, std::uint8_t* bytes, std::size_t capacity) {
    if (s.config.source == Source::microphone) {
        auto r = i2s::read(s.input, bytes, capacity);
        return {hardware(r.result), r.count, false};
    }
    // SAM has rendered everything already; the others run until they finish or finish() sets eof.
    if (s.config.source == Source::text)
        return {Result::success, 0, s.config.codec == Codec::sam};
    if (s.config.source == Source::file) {
        std::size_t size{};
        if (filesystem::read(s.work->reader, bytes, capacity, size) !=
            filesystem::ReadResult::succeeded)
            return {Result::io_error};
        return {Result::success, size, size == 0U};
    }
    return s.work->source.read(s.work->source.context, bytes, capacity);
}

Io write(Session& s, const std::uint8_t* bytes, std::size_t size) {
    if (s.config.sink == Sink::output) {
        auto r = i2s::write(s.output, bytes, size);
        return {hardware(r.result), r.count};
    }
    if (s.config.sink == Sink::file) {
        if (filesystem::write(s.work->writer, bytes, size) != filesystem::MutationResult::succeeded)
            return {Result::io_error};
        return {Result::success, size};
    }
    return s.work->sink.write(s.work->sink.context, bytes, size);
}

/** @brief Scales 16-bit microphone samples by a Q12.4 gain, clipping at full scale. */
void scale_input(std::uint8_t* bytes, std::size_t size, std::uint16_t gain) {
    for (std::size_t i = 0; i + 1 < size; i += sizeof(std::int16_t)) {
        std::int16_t sample{};
        std::memcpy(&sample, bytes + i, sizeof(sample));
        const auto scaled = std::clamp<std::int32_t>(std::int32_t{sample} * gain / kUnityInputGain,
            std::numeric_limits<std::int16_t>::min(), std::numeric_limits<std::int16_t>::max());
        sample = static_cast<std::int16_t>(scaled);
        std::memcpy(bytes + i, &sample, sizeof(sample));
    }
}

/** @brief Wake period for a capture worker: one codec pass, never beyond a DMA depth. */
std::uint32_t capture_period_milliseconds(const Config& config, const Stage& codec) {
    const auto rate = config.input.sample_rate;
    const auto dma_ms =
        std::uint64_t{config.input.dma_frames} * 1000U * kCapturePeriodDmaPages / rate;
    const auto pass_ms = codec.pass_frames ? std::uint64_t{codec.pass_frames} * 1000U / rate
                                           : std::uint64_t{kMaximumCapturePeriodMilliseconds};
    return static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
        std::min(dma_ms, pass_ms), 1U, kMaximumCapturePeriodMilliseconds));
}

/** @brief Reads and encodes whole interleaved frames without calling any sink provider.
 * Only this worker accesses incoming/outgoing staging and the microphone codec. Encoded
 * bytes (or raw PCM without a codec) go straight into the ring; no block staging copy.
 * The bounded work limit allows both RTOS yielding and Pico core-0 cooperation.
 */
void capture_step(void* context) {
    auto& s = *static_cast<Session*>(context);
    auto& w = *s.work;
    auto& capture = *w.capture;
    if (capture.result.load(std::memory_order_relaxed) != Result::success ||
        capture.finished.load(std::memory_order_relaxed))
        return;
    for (unsigned pass = 0; pass < kMaximumCaptureStepsPerWake; ++pass) {
        const bool eof = capture.finishing.load(std::memory_order_acquire);
        std::size_t received{};
        if (!eof && w.input_size < w.incoming.size()) {
            const auto frame = platform::i2s::frame_bytes(s.config.input);
            const auto capacity = (w.incoming.size() - w.input_size) / frame * frame;
            const auto input = i2s::read(s.input, w.incoming.data() + w.input_size, capacity);
            if (input.result != i2s::Result::success || input.count > capacity) {
                capture.result.store(input.result == i2s::Result::success ? Result::hardware_error
                                                                          : hardware(input.result),
                    std::memory_order_release);
                return;
            }
            received = input.count;
            // Encoders take 16-bit PCM only, so the gain never meets wider or raw PDM samples.
            const auto gain = input_gain_q12_4.load(std::memory_order_relaxed);
            if (w.codec.process && gain != kUnityInputGain)
                scale_input(w.incoming.data() + w.input_size, received, gain);
            w.input_size += received;
            // Only this task writes the counter. A plain store also works where PSRAM has no
            // exclusive access.
            capture.input_bytes.store(
                capture.input_bytes.load(std::memory_order_relaxed) + received,
                std::memory_order_relaxed);
        }
        Step step{};
        const std::uint8_t* produced = w.outgoing.data();
        if (w.codec.process)
            step = w.codec.process(w.codec.context, w.incoming.data(), w.input_size, eof,
                w.outgoing.data(), w.outgoing.size());
        else {
            produced = w.incoming.data();
            step.consumed = step.produced = w.input_size;
            step.finished = eof;
        }
        if (step.result != Result::success || step.consumed > w.input_size ||
            step.produced > w.outgoing.size()) {
            capture.result.store(step.result == Result::success ? Result::codec_error : step.result,
                std::memory_order_release);
            return;
        }
        if (step.produced) {
            if (capture.ring.free() < step.produced) {
                capture.result.store(Result::overrun, std::memory_order_release);
                return;
            }
            capture.ring.write(produced, step.produced);
        }
        // The raw route aliases `incoming`, so shift it only after the ring copy.
        w.input_size -= step.consumed;
        if (w.input_size)
            std::memmove(w.incoming.data(), w.incoming.data() + step.consumed, w.input_size);
        if (step.finished) {
            capture.finished.store(true, std::memory_order_release);
            return;
        }
        if (!received && !step.consumed && !step.produced) {
            if (eof || w.input_size == w.incoming.size())
                capture.result.store(Result::codec_error, std::memory_order_release);
            return;
        }
    }
}

/** @brief Releases consumed compressed input; an empty buffer rewinds without copying. */
void consume_input(Session& s, std::size_t count) {
    auto& w = *s.work;
    w.input_offset += count;
    if (w.input_offset == w.input_size)
        w.input_offset = w.input_size = 0;
}

/** @brief Tops up compressed input once it runs low or the codec reports starvation.
 * Unconsumed bytes move to the front only here, so the usual step copies nothing.
 * @return The failure to report, or Success.
 */
Result refill_input(Session& s) {
    auto& w = *s.work;
    const auto remaining = w.input_size - w.input_offset;
    if (w.eof || (!w.starved && remaining >= kRefillLowWaterBytes))
        return Result::success;
    if (w.input_offset) {
        std::memmove(w.incoming.data(), w.incoming.data() + w.input_offset, remaining);
        w.input_offset = 0;
        w.input_size = remaining;
    }
    w.starved = false;
    const auto capacity = w.incoming.size() - w.input_size;
    if (!capacity)
        return Result::success;
    const auto r = read(s, w.incoming.data() + w.input_size, capacity);
    if (r.result != Result::success || r.count > capacity)
        return r.result == Result::success ? Result::io_error : r.result;
    w.input_size += r.count;
    s.status.input_bytes += static_cast<std::uint32_t>(r.count);
    w.has_data = w.has_data || r.count != 0U;
    w.eof = r.eof;
    return Result::success;
}

/** @brief Records that a codec step stalled; fails only when more input cannot help. */
Result note_stalled(Session& s, const Step& step) {
    auto& w = *s.work;
    if (step.consumed || step.produced || step.finished)
        return Result::success;
    if (w.eof || (w.input_offset == 0 && w.input_size == w.incoming.size()))
        return Result::codec_error;
    w.starved = true;
    return Result::success;
}

/** @brief Lets an idle I2S writer push frames that an earlier short write left buffered (the
 * ESP32 mono and 24-bit reorder cache). Without it a stalled live stream would keep that block
 * until input resumes and play it late. Writer context only, as write().
 */
Result flush_output(Session& s) {
    if (s.config.sink != Sink::output || !s.output.generation)
        return Result::success;
    return hardware(i2s::flush_pending(s.output));
}

/** @brief Feed task: moves queued PCM to the I2S driver and detects the TX drain.
 * Runs on the RTOS task (or cooperatively on Pico core 0). It never touches the session
 * state owned by the application loop, and never joins itself.
 */
void feed_step(void* context) {
    auto& s = *static_cast<Session*>(context);
    auto& p = *s.work->playback;
    if (p.result.load(std::memory_order_relaxed) != Result::success ||
        p.drained.load(std::memory_order_relaxed))
        return;
    const bool done = p.producer_done.load(std::memory_order_acquire);
    if (!p.started) {
        if (p.ring.size() < kPlaybackPrefillBytes && !done)
            return;
        p.started = true;
    }
    const auto frame = platform::i2s::frame_bytes(s.config.output);
    for (unsigned pass = 0; pass < kMaximumFeedWritesPerWake; ++pass) {
        const auto span = p.ring.peek(kBlockBytes);
        const auto amount = span.size / frame * frame;
        if (!amount) {
            // A completed stream drains through tx_idle() below; a stalled one flushes here.
            const auto flushed = done ? Result::success : flush_output(s);
            if (flushed != Result::success) {
                p.result.store(flushed, std::memory_order_release);
                return;
            }
            break;
        }
        const auto written = i2s::write(s.output, span.data, amount);
        if (written.result != i2s::Result::success || written.count > amount) {
            p.result.store(written.result == i2s::Result::success ? Result::io_error
                                                                  : hardware(written.result),
                std::memory_order_release);
            return;
        }
        p.ring.consume(written.count);
        // Only this task writes the counter, as with input_bytes.
        p.output_bytes.store(p.output_bytes.load(std::memory_order_relaxed) +
                                 static_cast<std::uint32_t>(written.count),
            std::memory_order_relaxed);
        // Not on a short write: the ESP32 mono cache takes at most 256 bytes per call.
        if (!written.count)
            break;
    }
    if (!done || !p.ring.empty())
        return;
    // A completed stream must not report Ended until accepted native TX has drained.
    if (i2s::tx_idle(s.output)) {
        p.drained.store(true, std::memory_order_release);
        return;
    }
    const auto now = platform::monotonic_milliseconds();
    if (!p.draining) {
        p.draining = true;
        p.drain_started = now;
    } else if (now - p.drain_started >= kTransmitDrainTimeoutMilliseconds)
        p.result.store(Result::hardware_error, std::memory_order_release);
}

/** @brief Starts the feed task on the open TX channel, waking once per DMA page. */
Result start_feed(Session& s) {
    const auto page_ms =
        std::uint64_t{s.config.output.dma_frames} * 1000U / s.config.output.sample_rate;
    const auto period_ms = static_cast<std::uint32_t>(
        std::clamp<std::uint64_t>(page_ms, 1U, kFeedMaximumPeriodMilliseconds));
    return platform::audio_worker::start(
               s.work->playback->worker, feed_step, &s, kCaptureTaskStackBytes, period_ms)
               ? Result::success
               : Result::no_memory;
}

/** @brief Opens TX at the decoded format and starts the feed task. */
Result start_playback(Session& s, std::uint32_t rate, std::uint8_t channels) {
    auto& w = *s.work;
    auto result = open_output(s, rate, channels);
    if (result != Result::success)
        return result;
    w.playback.reset(platform::new_large<Playback>());
    if (!w.playback || !w.playback->ring.allocate(kPlaybackRingBytes))
        return Result::no_memory;
    return start_feed(s);
}

/** @brief Pauses output as Tasmota's I2SPause does: its decoder task stops TX and
 * I2SAudioPower(false) follows. The feed task joins and the native channels close, so
 * i2s::activity() reports TX off and amplifier power follows. Decoded PCM stays queued in the
 * ring; samples already in the DMA are dropped, as Tasmota's stopTx() drops them.
 */
Result suspend_output(Session& s) {
    auto& w = *s.work;
    if (!w.playback || !w.playback->worker.native)
        return Result::success; // nothing decoded yet, or already paused
    s.status.worker_stack_free_bytes = platform::audio_worker::stack_free_bytes(w.playback->worker);
    platform::audio_worker::stop(w.playback->worker);
    return end_output(s);
}

/** @brief Resumes as Tasmota does: TX opens (and power follows) before data is fed, then the
 * feed task continues with the queued PCM. Native counters restart with the new channel.
 */
Result resume_output(Session& s) {
    auto& w = *s.work;
    if (!w.playback || w.playback->worker.native)
        return Result::success;
    const auto opened = open_output(s, s.config.output.sample_rate,
        static_cast<std::uint8_t>(platform::i2s::channel_count(s.config.output)));
    if (opened != Result::success)
        return opened;
    w.playback->draining = false; // the closed channel dropped what was draining
    return start_feed(s);
}

/** @brief Applies the software gain to little-endian signed 16-bit PCM in place. */
void apply_gain(std::uint8_t* pcm, std::size_t size) {
    const auto percent = gain_percent.load(std::memory_order_relaxed);
    if (percent >= 100U)
        return;
    for (std::size_t i = 0; i + 1U < size; i += 2U) {
        const auto sample = static_cast<std::int16_t>(
            static_cast<std::uint16_t>(pcm[i] | (std::uint16_t{pcm[i + 1U]} << 8U)));
        const auto scaled = static_cast<std::int16_t>(sample * percent / 100);
        pcm[i] = static_cast<std::uint8_t>(scaled);
        pcm[i + 1U] = static_cast<std::uint8_t>(static_cast<std::uint16_t>(scaled) >> 8U);
    }
}

/** @brief Decodes ahead of the feed task on the serialized application owner. */
void advance_playback(Session& s) {
    auto& w = *s.work;
    s.status.elapsed_seconds = (platform::monotonic_milliseconds() - s.started_at) / 1000U;
    if (w.playback) {
        platform::audio_worker::poll(w.playback->worker);
        s.status.output_bytes = w.playback->output_bytes.load(std::memory_order_relaxed);
        const auto result = w.playback->result.load(std::memory_order_acquire);
        if (result != Result::success) {
            fail(s, result);
            return;
        }
        if (w.playback->drained.load(std::memory_order_acquire)) {
            stop_playback(s);
            const auto closed = end_output(s);
            if (closed != Result::success) {
                fail(s, closed);
                return;
            }
            s.status.state = State::ended;
            return;
        }
    }
    if (s.paused)
        return;
    for (unsigned pass = 0; pass < kMaximumDecodeStepsPerPoll; ++pass) {
        if (w.finished) {
            if (s.config.loop && w.has_data) {
                if (filesystem::seek(w.reader, 0) != filesystem::ReadResult::succeeded ||
                    !w.codec.reset || w.codec.reset(w.codec.context) != Result::success) {
                    fail(s, Result::io_error);
                    return;
                }
                w.finished = w.eof = w.has_data = w.starved = false;
                w.input_offset = w.input_size = 0;
                ++s.status.loops;
                continue;
            }
            if (!w.playback)
                s.status.state = State::ended; // Nothing was ever decoded or queued.
            else
                w.playback->producer_done.store(true, std::memory_order_release);
            return;
        }
        const auto space = w.playback ? w.playback->ring.free() : kPlaybackRingBytes;
        const auto capacity = std::min(w.outgoing.size(), space) & ~std::size_t{7};
        if (capacity < kMinimumDecodeSpaceBytes)
            return;
        const auto refilled = refill_input(s);
        if (refilled != Result::success) {
            fail(s, refilled);
            return;
        }
        const auto step = w.codec.process(w.codec.context, w.incoming.data() + w.input_offset,
            w.input_size - w.input_offset, w.eof, w.outgoing.data(), capacity);
        if (step.result != Result::success || step.consumed > w.input_size - w.input_offset ||
            step.produced > capacity) {
            fail(s, step.result == Result::success ? Result::codec_error : step.result);
            return;
        }
        if (step.produced) {
            if (!step.sample_rate || !step.channels) {
                fail(s, Result::codec_error);
                return;
            }
            if (!w.playback) {
                const auto opened = start_playback(s, step.sample_rate, step.channels);
                if (opened != Result::success) {
                    fail(s, opened);
                    return;
                }
            } else if (s.config.output.sample_rate != step.sample_rate ||
                       platform::i2s::channel_count(s.config.output) != step.channels) {
                // Preserve queued samples: a midstream format change needs a new session.
                fail(s, Result::unsupported);
                return;
            }
            if (step.produced % platform::i2s::frame_bytes(s.config.output) != 0U) {
                fail(s, Result::codec_error);
                return;
            }
            apply_gain(w.outgoing.data(), step.produced);
            w.playback->ring.write(w.outgoing.data(), step.produced);
        }
        consume_input(s, step.consumed);
        w.finished = step.finished;
        const auto stalled = note_stalled(s, step);
        if (stalled != Result::success) {
            fail(s, stalled);
            return;
        }
        if (!step.consumed && !step.produced && !step.finished)
            return; // Wait for more input; the next poll refills first.
    }
}

void advance(Session& s) {
    auto& w = *s.work;
    s.status.elapsed_seconds = (platform::monotonic_milliseconds() - s.started_at) / 1000U;
    if (w.output_offset < w.output_size) {
        const auto amount = w.output_size - w.output_offset;
        const auto transferred = write(s, w.outgoing.data() + w.output_offset, amount);
        if (transferred.result != Result::success || transferred.count > amount) {
            fail(s, transferred.result == Result::success ? Result::io_error : transferred.result);
            return;
        }
        w.output_offset += transferred.count;
        s.status.output_bytes += static_cast<std::uint32_t>(transferred.count);
        return;
    }
    w.output_offset = w.output_size = 0;
    if (!w.finished) {
        const auto flushed = flush_output(s); // the source may stall before the next block
        if (flushed != Result::success) {
            fail(s, flushed);
            return;
        }
    }
    if (w.finished) {
        if (s.config.loop && w.has_data) {
            if (filesystem::seek(w.reader, 0) != filesystem::ReadResult::succeeded ||
                !w.codec.reset || w.codec.reset(w.codec.context) != Result::success) {
                fail(s, Result::io_error);
                return;
            }
            w.finished = w.eof = w.has_data = false;
            ++s.status.loops;
        } else {
            // A completed route must not report Ended until accepted native TX has drained.
            if (s.output.generation && !i2s::tx_idle(s.output)) {
                const auto now = platform::monotonic_milliseconds();
                if (!w.draining) {
                    w.draining = true;
                    w.drain_started = now;
                } else if (now - w.drain_started >= kTransmitDrainTimeoutMilliseconds) {
                    fail(s, Result::hardware_error);
                }
                return;
            }
            // Retain the endpoint lease until the owner explicitly closes the session.
            if (w.writer.native && !filesystem::close(w.writer)) {
                fail(s, Result::io_error);
                return;
            }
            // Output power follows the end of output; microphone-only capture keeps RX open.
            const auto closed = end_output(s);
            if (closed != Result::success) {
                fail(s, closed);
                return;
            }
            s.status.state = State::ended;
            return;
        }
    }
    const auto refilled = refill_input(s);
    if (refilled != Result::success) {
        fail(s, refilled);
        return;
    }
    const auto* input = w.incoming.data() + w.input_offset;
    const auto available = w.input_size - w.input_offset;
    if (w.codec.process) {
        const auto step = w.codec.process(
            w.codec.context, input, available, w.eof, w.outgoing.data(), w.outgoing.size());
        if (step.result != Result::success || step.consumed > available ||
            step.produced > w.outgoing.size()) {
            fail(s, step.result == Result::success ? Result::codec_error : step.result);
            return;
        }
        consume_input(s, step.consumed);
        w.output_size = step.produced;
        w.finished = step.finished;
        const auto stalled = note_stalled(s, step);
        if (stalled != Result::success)
            fail(s, stalled);
    } else {
        std::copy_n(input, available, w.outgoing.data());
        w.output_size = available;
        w.input_offset = w.input_size = 0;
        w.finished = w.eof;
    }
}

/** @brief Drains compressed/raw bytes on the serialized application owner. */
void advance_capture(Session& s) {
    auto& w = *s.work;
    auto& capture = *w.capture;
    platform::audio_worker::poll(capture.worker);
    s.status.input_bytes = capture.input_bytes.load(std::memory_order_relaxed);
    s.status.elapsed_seconds = (platform::monotonic_milliseconds() - s.started_at) / 1000U;
    if (capture.worker.native)
        s.status.worker_stack_free_bytes = platform::audio_worker::stack_free_bytes(capture.worker);
    const auto result = capture.result.load(std::memory_order_acquire);
    if (result != Result::success) {
        fail(s, result);
        return;
    }
    const auto frame = s.config.sink == Sink::output ? platform::i2s::frame_bytes(s.config.output)
                                                     : std::size_t{1};
    for (unsigned pass = 0; pass < kMaximumSinkWritesPerPoll; ++pass) {
        const auto span = capture.ring.peek(kBlockBytes);
        const auto amount = span.size / frame * frame;
        if (!amount) {
            const auto flushed = flush_output(s); // live input between blocks
            if (flushed != Result::success) {
                fail(s, flushed);
                return;
            }
            break;
        }
        const auto transferred = write(s, span.data, amount);
        if (transferred.result != Result::success || transferred.count > amount) {
            fail(s, transferred.result == Result::success ? Result::io_error : transferred.result);
            return;
        }
        s.status.output_bytes += transferred.count;
        capture.ring.consume(transferred.count);
        if (transferred.count < amount)
            break;
    }
    if (capture.finished.load(std::memory_order_acquire) && capture.ring.empty()) {
        platform::audio_worker::stop(capture.worker);
        w.finished = true;
        advance(s);
    }
}
} // namespace

void set_providers(CodecFactory codecs, EndpointFactory endpoints) {
    codec_factory = codecs;
    endpoint_providers = {};
    endpoint_provider_count = 0;
    if (endpoints)
        (void)register_endpoint_provider(endpoints);
}

bool register_endpoint_provider(EndpointFactory provider) {
    if (!provider)
        return false;
    for (std::size_t i = 0; i < endpoint_provider_count; ++i)
        if (endpoint_providers[i] == provider)
            return true;
    if (endpoint_provider_count == endpoint_providers.size())
        return false;
    endpoint_providers[endpoint_provider_count++] = provider;
    return true;
}

Result start(const Config& config, Handle& handle) {
    const bool encoding =
        config.codec != Codec::none &&
        (config.source == Source::microphone || config.source == Source::custom) &&
        (config.sink == Sink::file || config.sink == Sink::network ||
            config.sink == Sink::custom) &&
        !(config.source == Source::custom && config.sink == Sink::custom);
    const bool decoding = config.codec != Codec::none &&
                          (config.source == Source::file || config.source == Source::network ||
                              config.source == Source::custom || config.source == Source::text) &&
                          config.sink == Sink::output;
    const bool raw_live =
        config.codec == Codec::none &&
        (config.source == Source::microphone || config.source == Source::custom) &&
        (config.sink == Sink::output || config.sink == Sink::custom);
    if ((config.loop && config.source != Source::file) ||
        (config.source == Source::text) !=
            (config.codec == Codec::sam || config.codec == Codec::sanotts ||
                config.codec == Codec::tone) ||
        config.location.back() != '\0' || (config.codec == Codec::none && !raw_live) ||
        (config.codec != Codec::none && !encoding && !decoding) ||
        (config.source == Source::file && config.sink == Sink::file) ||
        (config.source == Source::custom && config.sink == Sink::custom &&
            config.codec != Codec::none))
        return Result::invalid_argument;
    if (raw_live && config.sink == Sink::output &&
        (config.input.sample_rate != config.output.sample_rate ||
            config.input.sample_bits != config.output.sample_bits ||
            platform::i2s::channel_count(config.input) !=
                platform::i2s::channel_count(config.output) ||
            (config.input.mode == platform::i2s::Mode::pdm && !config.input.pdm_pcm)))
        return Result::invalid_argument;
    // Incompatible TX/RX profiles share this owner's controller sequentially.
    // Only the compatible paired standard/TDM route is simultaneous.
    if (config.source == Source::microphone && config.sink == Sink::output &&
        !same_clock(config.input, config.output))
        return Result::unsupported;
    if (encoding &&
        (config.input.sample_bits != platform::i2s::SampleWidth::bits16 ||
            platform::i2s::channel_count(config.input) > platform::i2s::kStereoChannelCount ||
            (config.input.mode == platform::i2s::Mode::pdm && !config.input.pdm_pcm)))
        return Result::unsupported;
    Session* selected = resolve(handle);
    std::size_t slot = selected ? handle.slot : 0;
    i2s::Handle retained{};
    if (selected) {
        if (selected->status.state == State::running)
            return Result::busy;
        if (selected->lease.generation) {
            const auto checked =
                hardware(i2s::check_profiles(selected->lease, config.input, config.output));
            if (checked != Result::success)
                return checked;
        }
        // A stopped/completed operation may switch modes within the same logical owner.
        const auto released = release(*selected, true);
        if (released != Result::success) {
            selected->status.state = State::failed;
            selected->status.result = released;
            return released;
        }
        retained = selected->lease;
    } else {
        for (; slot < sessions.size(); ++slot)
            if (sessions[slot].status.state == State::closed) {
                selected = &sessions[slot];
                break;
            }
    }
    if (!selected)
        return Result::busy;
    auto& s = *selected;
    s = {};
    s.lease = retained;
    s.config = config;
    if (++next_generation == 0U)
        ++next_generation;
    s.generation = next_generation;
    // One block, before pins are claimed and before an endpoint can start a TLS session.
    s.work.reset(platform::new_large<Work>());
    const bool needs_transport = config.source == Source::microphone || config.sink == Sink::output;
    Result result = !s.work ? Result::no_memory
                    : retained.generation || !needs_transport
                        ? Result::success
                        : hardware(i2s::reserve(config.input, config.output, s.lease));
    if (result == Result::success && config.codec != Codec::none) {
        result =
            codec_factory ? codec_factory(config, encoding, s.work->codec) : Result::unsupported;
        if (result == Result::success && (!s.work->codec.process || !s.work->codec.close))
            result = Result::unsupported;
    }
    if (result == Result::success && config.source == Source::microphone) {
        auto wire = config.input;
        if (config.sink == Sink::output && same_clock(config.input, config.output)) {
            wire.dout = config.output.dout;
            wire.internal_tx = config.output.internal_tx;
            if (config.output.mclk.valid())
                wire.mclk = config.output.mclk;
            if (config.output.controller >= 0)
                wire.controller = config.output.controller;
            s.paired = true;
        } else
            wire.dout = {};
        result = hardware(i2s::activate(s.lease, wire));
        if (result == Result::success) {
            s.input = s.lease;
            if (s.paired)
                s.output = s.input;
        }
    }
    if (result == Result::success && config.sink == Sink::output && !decoding && !s.paired)
        result = open_output(s, 0, 0);
    if (result == Result::success && config.source == Source::file)
        result = filesystem::open_reader(config.location.data(), s.work->reader) ==
                         filesystem::ReadResult::succeeded
                     ? Result::success
                     : Result::io_error;
    if (result == Result::success && config.source != Source::file &&
        config.source != Source::microphone && config.source != Source::text) {
        result = open_endpoint(config, true, s.work->source);
        if (result == Result::success && (!s.work->source.read || !s.work->source.close))
            result = Result::unsupported;
    }
    if (result == Result::success && config.sink != Sink::file && config.sink != Sink::output) {
        result = open_endpoint(config, false, s.work->sink);
        if (result == Result::success && (!s.work->sink.write || !s.work->sink.close))
            result = Result::unsupported;
    }
    if (result == Result::success && config.sink == Sink::file)
        result = filesystem::open_writer(config.location.data(), s.work->writer) ==
                         filesystem::MutationResult::succeeded
                     ? Result::success
                     : Result::io_error;
    if (result != Result::success) {
        if (release(s, retained.generation != 0) == Result::success && !retained.generation)
            s = {};
        else {
            s.status.state = State::failed;
            s.status.result = result;
            handle = {s.generation, static_cast<std::uint8_t>(slot)};
        }
        return result;
    }
    s.status.state = State::running;
    s.started_at = platform::monotonic_milliseconds();
    if (config.source == Source::microphone) {
        s.work->capture.reset(platform::new_large<Capture>());
        if (s.work->capture && !s.work->capture->ring.allocate(kCaptureRingBytes))
            s.work->capture.reset();
        // Keep Tasmota's tested sample-rate-dependent Opus stack reservation.
        // Scale its variable portion for interleaved stereo; runtime watermarks
        // must qualify that extension on hardware. Other stages use the task floor.
        const auto stack_bytes =
            config.codec == Codec::opus
                ? kOpusCaptureStackBaseBytes +
                      config.input.sample_rate / 2U * platform::i2s::channel_count(config.input)
                : kCaptureTaskStackBytes;
        const auto period_ms = capture_period_milliseconds(config, s.work->codec);
        if (!s.work->capture || !platform::audio_worker::start(s.work->capture->worker,
                                    capture_step, &s, stack_bytes, period_ms)) {
            if (release(s, retained.generation != 0) == Result::success && !retained.generation)
                s = {};
            else {
                s.status.state = State::failed;
                s.status.result = Result::no_memory;
                handle = {s.generation, static_cast<std::uint8_t>(slot)};
            }
            return Result::no_memory;
        }
    }
    handle = {s.generation, static_cast<std::uint8_t>(slot)};
    return Result::success;
}

Result configure(Handle h, const Config& config) {
    auto* s = resolve(h);
    if (!s)
        return Result::success;
    if (s->status.state == State::running)
        return Result::busy;
    if (s->lease.generation) {
        const auto checked = hardware(i2s::check_profiles(s->lease, config.input, config.output));
        if (checked != Result::success)
            return checked;
    }
    s->config = config;
    return Result::success;
}

Result finish(Handle h) {
    auto* s = resolve(h);
    if (s && s->status.state == State::running) {
        if (s->work->capture)
            s->work->capture->finishing.store(true, std::memory_order_release);
        else
            s->work->eof = true;
        s->config.loop = false;
    }
    return Result::success;
}

Result pause(Handle h, bool paused) {
    auto* s = resolve(h);
    if (!s || s->status.state != State::running)
        return Result::invalid_argument;
    if ((s->config.source != Source::file && s->config.source != Source::text) ||
        s->config.sink != Sink::output || !s->work->codec.process)
        return Result::unsupported;
    s->paused = paused;
    const auto result = paused ? suspend_output(*s) : resume_output(*s);
    if (result != Result::success)
        fail(*s, result);
    return result;
}

Result stop(Handle h) {
    auto* s = resolve(h);
    if (!s)
        return Result::success;
    const auto result = release(*s);
    if (result == Result::success)
        *s = {};
    else {
        s->status.state = State::failed;
        s->status.result = result;
    }
    return result;
}

void stop_all() {
    for (std::size_t slot = 0; slot < sessions.size(); ++slot)
        (void)stop({sessions[slot].generation, static_cast<std::uint8_t>(slot)});
}

Status status(Handle h) {
    auto* s = resolve(h);
    if (!s)
        return {};
    auto result = s->status;
    const auto* const playback = s->work ? s->work->playback.get() : nullptr;
    const auto* const capture = s->work ? s->work->capture.get() : nullptr;
    if (playback) {
        result.output_bytes = playback->output_bytes.load(std::memory_order_relaxed);
        if (playback->worker.native)
            result.worker_stack_free_bytes =
                platform::audio_worker::stack_free_bytes(playback->worker);
    }
    if (capture) {
        result.input_bytes = capture->input_bytes.load(std::memory_order_relaxed);
        if (capture->worker.native)
            result.worker_stack_free_bytes =
                platform::audio_worker::stack_free_bytes(capture->worker);
    }
    if (result.state == State::running)
        result.elapsed_seconds = (platform::monotonic_milliseconds() - s->started_at) / 1000U;
    const auto* const format = playback ? &s->config.output : capture ? &s->config.input : nullptr;
    if (format) {
        result.sample_rate = format->sample_rate;
        result.channels = static_cast<std::uint8_t>(platform::i2s::channel_count(*format));
    }
    result.paused = s->paused;
    if (s->input.generation)
        result.input = i2s::status(s->input);
    if (s->output.generation)
        result.output = i2s::status(s->output);
    return result;
}

void poll() {
    for (auto& s : sessions)
        if (s.status.state == State::running) {
            if (s.work->capture)
                advance_capture(s);
            else if (s.config.sink == Sink::output && s.work->codec.process)
                advance_playback(s);
            else
                advance(s);
        }
}

Config& command_config() {
    return defaults;
}

Result start_command(const Config& c) {
    if (status(command).state == State::running)
        return Result::busy;
    return start(c, command);
}

Result stop_command() {
    const auto result = stop(command);
    if (result == Result::success)
        command = {};
    return result;
}

Result finish_command() {
    return finish(command);
}

Result pause_command(bool paused) {
    return pause(command, paused);
}

void set_output_gain(std::uint8_t percent) {
    gain_percent.store(std::min<std::uint8_t>(percent, 100), std::memory_order_relaxed);
}

std::uint8_t output_gain() {
    return gain_percent.load(std::memory_order_relaxed);
}

void set_input_gain(std::uint16_t q12_4) {
    input_gain_q12_4.store(std::min(q12_4, kMaximumInputGain), std::memory_order_relaxed);
}

std::uint16_t input_gain() {
    return input_gain_q12_4.load(std::memory_order_relaxed);
}

Status command_status() {
    return status(command);
}

const Config* command_session() {
    const auto* const s = resolve(command);
    return s ? &s->config : nullptr;
}

void set_stream_control(StreamControl control) {
    stream_callback = control;
}

Result stream_control(bool enabled) {
    if (!stream_callback)
        return Result::unsupported;
    const auto result = stream_callback(enabled);
    if (result == Result::success)
        streaming = enabled;
    return result;
}

bool stream_enabled() {
    return streaming;
}

const char* result_name(Result result) {
    switch (result) {
    case Result::success:
        return "Success";
    case Result::invalid_argument:
        return "InvalidArgument";
    case Result::unsupported:
        return "Unsupported";
    case Result::busy:
        return "Busy";
    case Result::no_memory:
        return "NoMemory";
    case Result::io_error:
        return "IoError";
    case Result::codec_error:
        return "CodecError";
    case Result::hardware_error:
        return "HardwareError";
    case Result::overrun:
        return "Overrun";
    case Result::redirect_limit:
        return "RedirectLimit";
    case Result::playlist_empty:
        return "PlaylistEmpty";
    case Result::tls_error:
        return "TlsError";
    }
    return "Failed";
}
} // namespace newmota::audio
