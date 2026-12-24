/*
  camera_ring.h - Frame buffers shared by a camera producer and its readers

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_ring.h
 * @brief The frame ring behind camera.h take() and give(), used by every capture backend.
 *
 * One producer, an ISR or a task, fills buffers; only the newest finished frame stays ready.
 * Readers may hold it while the producer fills the others. The backend allocates the buffers and
 * the ring frees them, a held one with its last give().
 */
#pragma once
#include "newmota/platform/camera.h"
#include "newmota/platform/platform.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace newmota::platform::camera {

/**
 * @brief A ring of up to three frame buffers.
 * @tparam Port The platform side: `Guard` locks out the producer and all readers while it lives,
 *         `wait(ms)` sleeps at least one tick or until `wake()`.
 *
 * reserve() and publish() are inlined, so an ISR callback in RAM contains them.
 */
template <typename Port> class FrameRing final {
  public:
    static constexpr std::size_t kSlots = 3;

    /** @brief Reports whether a buffer is left, after close() one that a reader still holds. */
    [[nodiscard]] bool attached() const {
        const typename Port::Guard guard;
        for (const auto& slot : slots_)
            if (slot.data)
                return true;
        return false;
    }

    /** @brief Hands over a buffer from the C heap; every buffer has the same @p capacity. */
    void add(std::uint8_t* const data, const std::size_t capacity) {
        const typename Port::Guard guard;
        for (auto& slot : slots_)
            if (!slot.data) {
                slot.data = data;
                capacity_ = capacity;
                return;
            }
    }

    /** @brief Resets the counters and admits readers. */
    void open() {
        const typename Port::Guard guard;
        sequence_ = dropped_ = invalid_ = 0U;
        capturing_ = true;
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

    /** @brief Picks a buffer to fill: a free one, else the oldest unread frame; or nullptr. */
    [[nodiscard, gnu::always_inline]] std::uint8_t* reserve() {
        const typename Port::Guard guard;
        Slot* chosen{};
        for (auto& slot : slots_) {
            if (!slot.data || slot.readers != 0U || slot.state == SlotState::filling)
                continue;
            if (!chosen || (chosen->state == SlotState::ready &&
                               (slot.state == SlotState::free || slot.sequence < chosen->sequence)))
                chosen = &slot;
        }
        if (!chosen || chosen->state == SlotState::ready)
            ++dropped_;
        if (!chosen)
            return nullptr;
        chosen->state = SlotState::filling;
        return chosen->data;
    }

    /**
     * @brief Makes a reserved buffer the only ready frame.
     * @param size Frame bytes; 0 or more than the capacity discards the frame as invalid.
     * @return true when there is a new frame, so the caller wakes the readers.
     */
    [[nodiscard, gnu::always_inline]] bool publish(
        const std::uint8_t* const data, const std::size_t size) {
        const typename Port::Guard guard;
        Slot* done{};
        for (auto& slot : slots_)
            if (slot.data && slot.data == data)
                done = &slot;
        if (!done)
            return false;
        if (size == 0U || size > capacity_) {
            ++invalid_;
            done->state = SlotState::free;
            return false;
        }
        for (auto& slot : slots_)
            if (slot.state == SlotState::ready && slot.readers == 0U)
                slot.state = SlotState::free;
        done->size = size;
        done->sequence = ++sequence_;
        done->state = SlotState::ready;
        return true;
    }

    /** @brief Drops ready frames no reader holds, so the next reader waits for a new one. */
    void drop_ready() {
        const typename Port::Guard guard;
        for (auto& slot : slots_)
            if (slot.state == SlotState::ready && slot.readers == 0U)
                slot.state = SlotState::free;
    }

    /** @brief Implements camera::take(). */
    [[nodiscard]] bool take(
        Frame& frame, const std::uint32_t after_sequence, const std::uint32_t timeout_ms) {
        const auto started = monotonic_milliseconds();
        for (;;) {
            {
                const typename Port::Guard guard;
                if (!capturing_)
                    return false;
                Slot* newest{};
                for (auto& slot : slots_)
                    if (slot.state == SlotState::ready && slot.sequence > after_sequence &&
                        (!newest || slot.sequence > newest->sequence))
                        newest = &slot;
                if (newest) {
                    ++newest->readers;
                    frame.data = newest->data;
                    frame.size = newest->size;
                    frame.sequence = newest->sequence;
                    frame.slot = static_cast<std::uint8_t>(newest - slots_);
                    return true;
                }
            }
            const auto elapsed = monotonic_milliseconds() - started;
            if (elapsed >= timeout_ms)
                return false;
            // Several readers may share one wake-up, so wait in short slices.
            Port::wait(std::min(timeout_ms - elapsed, kWaitSliceMs));
        }
    }

    /** @brief Implements camera::give(). */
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

    /** @brief Returns the bytes per buffer; fixed while the producer runs. */
    [[nodiscard, gnu::always_inline]] std::size_t capacity() const { return capacity_; }

    /** @brief Copies the counters. */
    [[nodiscard]] Statistics statistics() const {
        const typename Port::Guard guard;
        return {sequence_, dropped_, invalid_, capacity_, capturing_};
    }

  private:
    static constexpr std::uint32_t kWaitSliceMs = 50;

    enum class SlotState : std::uint8_t { free, filling, ready };

    struct Slot final {
        std::uint8_t* data{};
        std::size_t size{};
        std::uint32_t sequence{};
        SlotState state{SlotState::free};
        std::uint8_t readers{};
    };

    /** @brief Empties a slot under the lock, so that only one caller frees its buffer. */
    static std::uint8_t* detach(Slot& slot) {
        auto* const data = slot.data;
        slot = {};
        return data;
    }

    Slot slots_[kSlots]{};
    std::size_t capacity_{};
    std::uint32_t sequence_{}, dropped_{}, invalid_{};
    bool capturing_{};
};

} // namespace newmota::platform::camera
