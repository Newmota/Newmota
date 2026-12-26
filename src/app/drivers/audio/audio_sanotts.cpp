/*
  audio_sanotts.cpp - Neural English speech as a text-to-PCM stage

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file audio_sanotts.cpp
 * @brief eSpeak NG turns the text into phoneme ids, then sanoTTS speaks them frame by frame.
 *
 * Two workers share the work, on the two cores where the chip has them: one converts the text and
 * runs the networks, the other synthesizes their control frames into a ring. The application loop
 * only copies from it.
 */
#include "drivers/audio/audio_codecs.h"
#include "drivers/audio/audio_ring.h"
#include "espeak_text.h"
#include "nano_voice.h"
#include "newmota/platform/audio_worker.h"
#include "newmota/platform/platform.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <new>
#include <optional>

namespace newmota::audio::detail {
namespace {
constexpr std::size_t kRingBytes = 16384;
/** @brief eSpeak NG's text rules nest deeply. */
constexpr std::size_t kNetworksStackBytes = 16384;
/** @brief Holds the 4 KB work area of the FFT. */
constexpr std::size_t kSynthesizerStackBytes = 8192;
constexpr std::uint32_t kWorkerPeriodMs = 10;
/** @brief About 0.34 s of speech per step, so stop and the idle tasks never wait long. */
constexpr unsigned kFramesPerStep = 32;
constexpr unsigned kNetworkRunsPerStep = 4;
/** @brief Far above what the longest location gives. */
constexpr int kMaximumIds = 4096;

struct Speech {
    std::array<char, kAudioLocationBytes> text{};
    platform::audio_worker::Worker networks_worker{}, synthesizer_worker{};
    std::optional<Ring> ring{};
    nano_weights* weights{};
    std::uint8_t* ids{};
    int id_count{}, position{};
    /** @brief The sentence the networks work on; it is also next or spoken, which own it. */
    nano_voice* current{};
    /** @brief A sentence that waits until the one before it is spoken. */
    nano_voice* next{};
    /** @brief The synthesizer's sentence; it frees it at the end. */
    std::atomic<nano_voice*> spoken{};
    std::atomic<bool> last_sentence{}, done{};
    std::atomic<Result> result{Result::success};

    ~Speech() { release(); }

    void release() {
        platform::audio_worker::stop(networks_worker);
        platform::audio_worker::stop(synthesizer_worker);
        platform::free_large(next);
        platform::free_large(spoken.exchange(nullptr));
        platform::free_large(weights);
        platform::free_large(ids);
        current = next = nullptr;
        weights = nullptr;
        ids = nullptr;
        ring.reset();
    }

    void prepare() {
        const auto state_bytes = espeak_text_state_size();
        auto* const state = platform::allocate_large(state_bytes);
        ids = static_cast<std::uint8_t*>(platform::allocate_large(kMaximumIds));
        if (state && ids) {
            std::memset(state, 0, state_bytes);
            id_count = nano_voice_ids(text.data(), state, ids, kMaximumIds);
        }
        platform::free_large(state);
        weights = static_cast<nano_weights*>(platform::allocate_large(nano_weights_bytes()));
        if (state && ids && weights)
            nano_weights_load(weights);
        else
            result.store(Result::no_memory, std::memory_order_release);
    }

    void begin_sentence() {
        auto* const first = ids + position;
        const auto count =
            static_cast<int>(std::find(first, ids + id_count, NANO_VOICE_ID_END) - first) + 1;
        auto* const memory = platform::allocate_large(nano_voice_bytes(count));
        if (memory)
            current = next = nano_voice_begin(memory, weights, first, count);
        else
            result.store(Result::no_memory, std::memory_order_release);
        position += count;
    }

    void run_networks() {
        for (unsigned run = 0; run < kNetworkRunsPerStep; ++run) {
            if (result.load(std::memory_order_relaxed) != Result::success)
                return;
            if (!ids) {
                prepare();
                continue;
            }
            if (next && !spoken.load(std::memory_order_acquire)) {
                spoken.store(next, std::memory_order_release);
                next = nullptr;
            }
            if (current && !nano_voice_controls(current))
                current = nullptr;
            if (current || next)
                continue;
            if (position == id_count) {
                last_sentence.store(true, std::memory_order_release);
                return;
            }
            begin_sentence();
        }
    }

    void synthesize() {
        std::array<std::int16_t, NANO_VOICE_FRAME_SAMPLES> pcm;
        for (unsigned frame = 0; frame < kFramesPerStep && ring->free() >= sizeof(pcm); ++frame) {
            const bool last = last_sentence.load(std::memory_order_acquire);
            auto* const voice = spoken.load(std::memory_order_acquire);
            if (!voice) {
                if (last)
                    done.store(true, std::memory_order_release);
                return;
            }
            const auto samples = nano_voice_next(voice, pcm.data());
            if (samples == NANO_VOICE_WAIT)
                return;
            if (samples == NANO_VOICE_END) {
                platform::free_large(voice);
                spoken.store(nullptr, std::memory_order_release);
            } else
                ring->write(reinterpret_cast<const std::uint8_t*>(pcm.data()),
                    static_cast<std::size_t>(samples) * sizeof(std::int16_t));
        }
    }
};

Step sanotts_process(void* context, const std::uint8_t*, std::size_t, bool eof,
    std::uint8_t* output, std::size_t capacity) {
    auto& speech = *static_cast<Speech*>(context);
    Step step{};
    step.result = speech.result.load(std::memory_order_acquire);
    const bool done = speech.done.load(std::memory_order_acquire);
    const auto pcm = speech.ring->peek(capacity);
    std::memcpy(output, pcm.data, pcm.size);
    speech.ring->consume(pcm.size);
    step.produced = pcm.size;
    step.sample_rate = NANO_VOICE_SAMPLE_RATE;
    step.channels = 1;
    step.finished = eof || (done && speech.ring->empty());
    if (step.finished || step.result != Result::success)
        speech.release();
    return step;
}

void sanotts_close(void* context) {
    delete static_cast<Speech*>(context);
}
} // namespace

Result open_sanotts(const Config& config, bool encode, Stage& stage) {
    stage = {};
    if (encode || config.location.front() == '\0')
        return Result::invalid_argument;
    auto* const speech = new (std::nothrow) Speech();
    if (!speech)
        return Result::no_memory;
    speech->text = config.location;
    using platform::audio_worker::Role;
    if (!speech->ring.emplace().allocate(kRingBytes) ||
        !platform::audio_worker::start(
            speech->networks_worker,
            [](void* context) { static_cast<Speech*>(context)->run_networks(); }, speech,
            kNetworksStackBytes, kWorkerPeriodMs, Role::inference_core0) ||
        !platform::audio_worker::start(
            speech->synthesizer_worker,
            [](void* context) { static_cast<Speech*>(context)->synthesize(); }, speech,
            kSynthesizerStackBytes, kWorkerPeriodMs, Role::inference_core1)) {
        delete speech;
        return Result::no_memory;
    }
    stage = {speech, sanotts_process, nullptr, sanotts_close};
    return Result::success;
}
} // namespace newmota::audio::detail
