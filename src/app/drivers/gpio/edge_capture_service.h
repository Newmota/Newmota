/*
  edge_capture_service.h - Exclusive application GPIO edge capture ownership

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file edge_capture_service.h
 * @brief Exclusive application GPIO edge capture ownership.
 */

#pragma once
#include "newmota/platform/edge_capture.h"

namespace newmota::edges {
using platform::edge_capture::Configuration;
using platform::edge_capture::Handle;
using platform::edge_capture::RawView;
using platform::edge_capture::Result;
using platform::edge_capture::Snapshot;
using platform::edge_capture::Window;

/** @brief Checks the sampled level and idle time at the start of this pass. */
bool idle_level(const RawView& view, bool high, std::uint32_t minimum_us);
/** @brief True when the low level already lasted this long at the start of this pass. */
bool idle_low(const RawView& view, std::uint32_t minimum_us);

/** @brief Busy waits for one transmitted pulse or gap. Long waits run in steps, since the native
 * Beken delay masks interrupts and its tick is 2 ms. */
void hold(std::uint32_t microseconds);

/** @brief One application-owned raw capture. Keep in internal RAM until close succeeds. */
class RawInput {
  public:
    /** @brief Claims a both-edge input with a power-of-two number of durations. */
    Result open(PinId pin, std::uint16_t capacity);
    /** @brief Borrows samples until the next read. Release a prefix of the previous view. */
    RawView read(std::uint16_t consumed);
    /** @brief Discards queued durations and phase, including any local transmission. */
    void discard();
    /** @brief Stops interrupts before returning sample memory. */
    void close();

    /** @brief True only while capture is active. */
    explicit operator bool() const { return handle_.generation != 0; }

    RawInput() = default;
    RawInput(const RawInput&) = delete;
    RawInput& operator=(const RawInput&) = delete;

  private:
    Handle handle_{};
    platform::edge_capture::RawBuffer ring_{};
};

/** @brief Maintains native wrapping clocks even while no capture instance is active.
 * Call once on each cooperative application iteration.
 */
void poll();
/** @brief Claims an unassigned pad and opens its native interrupt capture.
 * @param configuration Requested pin and capture policy.
 * @param handle Receives the generation-safe handle on success.
 * @return Native capture result.
 */
Result open(const Configuration& configuration, Handle& handle);
/** @brief Rearms a bounded period window through the retained native capture owner.
 * @param handle Healthy generation-safe capture.
 * @param configuration Absolute microsecond interval and first-period limit.
 * @return Native capture result; cumulative counters remain unchanged.
 */
Result window(Handle handle, const Window& configuration);
/** @brief Reads a coherent cumulative snapshot from an owned handle.
 * @param handle Open capture handle.
 * @param output Receives the captured edge counters and timestamps.
 * @return Native capture result.
 */
Result snapshot(Handle handle, Snapshot& output);
/** @brief Releases the pad only after confirmed native callback cleanup.
 * @param handle Open capture handle.
 * @return success when the pin claim and native slot are released.
 */
Result close(Handle handle);
} // namespace newmota::edges
