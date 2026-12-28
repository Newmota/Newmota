/*
  camera_h264_queue.h - Ordered H.264 frames shared by a camera encoder and its readers

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_h264_queue.h
 * @brief The frame queue behind camera_h264.h take() and give().
 *
 * camera_ring.h keeps only the newest frame, but a predicted H.264 frame needs the one before it.
 * This queue keeps the last frames in order. The producer never waits: it overwrites the oldest
 * frame that nobody holds. Sequence numbers show a reader what it missed, and it goes on at a
 * keyframe. The backend allocates the buffers and the queue frees them, a held one with its give().
 */
#pragma once
#include "newmota/platform/camera_h264.h"
#include "newmota/platform/platform.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace newmota::platform::camera_h264 {

/**
 * @brief One producer, any number of readers.
 * @tparam Port The platform side: `Guard` locks out the producer and all readers while it lives,
 *         `wait(ms)` sleeps at least one tick or until `wake()`, and `request_keyframe()` is called
 *         by a reader outside the lock.
 */
template <typename Port> class FrameQueue final {
  public:
    /** @brief One buffer to fill, one per reader of a full house, and some to catch up with. */
    static constexpr std::size_t kSlots = 6;

    /** @brief Reports whether a buffer is left, after close() one that a reader still holds. */
    [[nodiscard]] bool attached() const {
        const typename Port::Guard guard;
        for (const auto& slot : slots_)
            if (slot.data != nullptr)
                return true;
        return false;
    }

    /** @brief Takes kSlots buffers from the C heap, each of @p capacity bytes, and admits readers.
     */
    void open(std::uint8_t* const (&buffers)[kSlots], const std::size_t capacity) {
        const typename Port::Guard guard;
        for (std::size_t i = 0; i < kSlots; ++i)
            slots_[i].data = buffers[i];
        // Sequences go on, so a reader's last one stays valid over a restart.
        capacity_ = capacity;
        info_ = {};
        filling_ = 0U;
        needs_key_ = capturing_ = true;
    }

    /** @brief Ends every take() and frees the buffers; the producer must have stopped. */
    void close() {
        std::uint8_t* buffers[kSlots]{};
        {
            const typename Port::Guard guard;
            capturing_ = false;
            for (std::size_t i = 0; i < kSlots; ++i)
                if (slots_[i].readers == 0U)
                    buffers[i] = detach(slots_[i]);
        }
        for (auto* const buffer : buffers)
            std::free(buffer);
        Port::wake();
    }

    /** @brief The producer's buffer; publish() moves it on. */
    [[nodiscard]] std::uint8_t* filling() const { return slots_[filling_].data; }

    /** @brief Returns the bytes per buffer. */
    [[nodiscard]] std::size_t capacity() const { return capacity_; }

    /** @brief Reports whether only a keyframe can be published, after start or a lost frame. */
    [[nodiscard]] bool needs_key() const { return needs_key_; }

    /**
     * @brief Makes the filled buffer the newest frame.
     *
     * It counts as lost when an earlier loss makes it undecodable or no other buffer is free.
     * @return true when there is a new frame, so the caller wakes the readers.
     */
    [[nodiscard]] bool publish(
        const std::size_t size, const bool key, const std::uint64_t time_us) {
        const typename Port::Guard guard;
        const auto next = free_slot();
        if ((needs_key_ && !key) || next == kSlots) {
            lose_frame();
            return false;
        }
        auto& slot = slots_[filling_];
        slot.size = size;
        slot.key = key;
        slot.time_us = time_us;
        slot.sequence = ++sequence_;
        slots_[next].sequence = 0U;
        filling_ = next;
        needs_key_ = false;
        ++info_.frames;
        info_.keyframes += key ? 1U : 0U;
        info_.last_size = static_cast<std::uint32_t>(size);
        info_.max_size = std::max(info_.max_size, info_.last_size);
        return true;
    }

    /** @brief Counts a frame that never came or is damaged; its buffer is filled again. */
    void lose() {
        const typename Port::Guard guard;
        lose_frame();
    }

    /** @brief Implements camera_h264::take(). */
    [[nodiscard]] bool take(
        Frame& frame, const std::uint32_t after_sequence, const std::uint32_t timeout_ms) {
        const auto started = monotonic_milliseconds();
        bool requested{};
        for (;;) {
            {
                const typename Port::Guard guard;
                if (!capturing_)
                    return false;
                if (auto* const slot = next_frame(after_sequence)) {
                    ++slot->readers;
                    if (after_sequence != 0U)
                        info_.skipped += slot->sequence - after_sequence - 1U;
                    frame.unit = {slot->data, slot->size, slot->key};
                    frame.time_us = slot->time_us;
                    frame.sequence = slot->sequence;
                    frame.slot = static_cast<std::uint8_t>(slot - slots_);
                    return true;
                }
            }
            if (after_sequence == 0U && !requested) {
                requested = true;
                Port::request_keyframe();
            }
            const auto elapsed = monotonic_milliseconds() - started;
            if (elapsed >= timeout_ms)
                return false;
            // Several readers may share one wake-up, so wait in short slices.
            Port::wait(std::min(timeout_ms - elapsed, kWaitSliceMs));
        }
    }

    /** @brief Implements camera_h264::give(). */
    void give(Frame& frame) {
        if (frame.slot >= kSlots)
            return;
        std::uint8_t* buffer{};
        {
            const typename Port::Guard guard;
            auto& slot = slots_[frame.slot];
            --slot.readers;
            if (!capturing_ && slot.readers == 0U)
                buffer = detach(slot);
        }
        std::free(buffer);
        frame = {};
    }

    /** @brief Copies the counters; the producer adds its rates. */
    [[nodiscard]] Info info() const {
        const typename Port::Guard guard;
        auto info = info_;
        info.buffers = kSlots;
        info.buffer_size = capacity_;
        info.capturing = capturing_;
        return info;
    }

  private:
    static constexpr std::uint32_t kWaitSliceMs = 10; // Well below a frame, for an even stream.
    /** @brief A new reader starts at a keyframe with room before its successors are overwritten. */
    static constexpr std::uint32_t kStartAge = 2;

    struct Slot final {
        std::uint8_t* data{};
        std::size_t size{};
        std::uint64_t time_us{};
        std::uint32_t sequence{}; ///< 0 without a frame.
        std::uint8_t readers{};
        bool key{};
    };

    /** @brief Empties a slot under the lock, so that only one caller frees its buffer. */
    static std::uint8_t* detach(Slot& slot) {
        auto* const data = slot.data;
        slot = {};
        return data;
    }

    /** @brief A lost frame takes a sequence number, so readers see the gap. */
    void lose_frame() {
        ++sequence_;
        ++info_.lost;
        needs_key_ = true;
    }

    /** @brief The slot to fill next: an empty one, else the oldest frame; kSlots when all are held.
     */
    [[nodiscard]] std::size_t free_slot() const {
        std::size_t chosen = kSlots;
        for (std::size_t i = 0; i < kSlots; ++i)
            if (i != filling_ && slots_[i].readers == 0U &&
                (chosen == kSlots || slots_[i].sequence < slots_[chosen].sequence))
                chosen = i;
        return chosen;
    }

    /** @brief The successor of a reader's last frame, or the newest keyframe it can go on with. */
    [[nodiscard]] Slot* next_frame(const std::uint32_t after) {
        Slot* key{};
        for (auto& slot : slots_) {
            if (slot.sequence == 0U)
                continue;
            if (after != 0U && slot.sequence == after + 1U)
                return &slot;
            if (slot.key && slot.sequence > after && (!key || slot.sequence > key->sequence) &&
                (after != 0U || sequence_ - slot.sequence <= kStartAge))
                key = &slot;
        }
        return key;
    }

    Slot slots_[kSlots]{};
    std::size_t capacity_{};
    std::size_t filling_{};
    std::uint32_t sequence_{};
    Info info_{};
    bool needs_key_{};
    bool capturing_{};
};

} // namespace newmota::platform::camera_h264
