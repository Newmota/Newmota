/*
  led_strip.h - Bounded portable LED strip editing interface

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file led_strip.h
 * @brief Bounded portable LED strip editing interface.
 */

#pragma once
#include "newmota/platform/led_strip.h"

namespace newmota::led_strip {
using platform::led_strip::Order;
using platform::led_strip::Result;
inline constexpr std::size_t kCapacity = 4;

/** @brief One color value; strips store it as 3 or 4 bytes (see Buffer). */
struct Pixel {
    std::uint8_t r{}, g{}, b{}, w{};
};

/** @brief The editable work buffer, as Tasmota's TasmotaLED exposes it.
 *
 * Pixels are in logical order, R G B, or W R G B on RGBW strips; show() applies the wire order
 * and reverse. Separate from the wire buffer, so it may change while a frame is sent. Strips are
 * never closed, as in Tasmota; the buffer only moves when the strip grows, and the buffer hook
 * reports every move and count change.
 */
struct Buffer {
    std::uint8_t* pixels{};
    std::size_t count{};
    std::size_t pixel_size{};
};

struct Handle {
    std::uint32_t generation{};
    std::uint8_t slot{};
};

struct Config {
    PinId pin{};
    std::size_t count{};
    Order order{Order::grb};
    bool reverse{};
    bool rgbw{};
    bool white_first{};
    bool managed{};
};

/** @brief Opens one strip slot and returns a generation-checked handle.
 *
 * A strip is never closed. Opening an unmanaged strip again on its pin returns the same handle
 * and applies the new count, order and layout, growing the buffers when needed.
 * @param config Pin, pixel count, ordering, and ownership options.
 * @param handle Receives the active slot handle on success.
 * @return The native open result.
 */
Result open(const Config&, Handle&);
/** @brief Reports whether a handle still identifies an active strip. */
bool active(Handle);
/** @brief Reports whether a strip is edited through its registered owner. */
bool managed(Handle);
/** @brief Receives one notification when a managed strip operation faults. */
using FaultHandler = void (*)(void*);
/** @brief Installs the owner's fault callback on a managed strip. */
Result set_fault_handler(Handle, void*, FaultHandler);
/** @brief Receives a strip's work buffer after it moved or its pixel count changed. */
using BufferHook = void (*)(std::uint8_t slot, const Buffer&);
/** @brief Installs the one buffer hook; nullptr removes it. */
void set_buffer_hook(BufferHook);
/** @brief Makes room for more pixels while preserving the handle and the current pixels.
 *
 * Waits for a running frame and restarts the native port. Any failure other than `failed` leaves
 * the strip working at its old size.
 */
Result reserve(Handle, std::size_t count);
/** @brief Reconfigures a strip within its reserved size while preserving the active handle. */
Result configure(Handle, const Config&);
/** @brief Queues a complete frame; accepted wire bytes stay immutable until drained. */
Result frame(Handle, const Pixel*, std::size_t);
/** @brief Returns whether the native frame transfer is still in progress. */
Result busy(Handle, bool&);
/** @brief Returns the strip's work buffer without copying it. */
Result buffer(Handle, Buffer&);
/** @brief Encodes and submits the current frame to the native adapter. */
Result show(Handle);
/** @brief Sends frames queued while a transfer was running and reports faults. */
void poll();
} // namespace newmota::led_strip
