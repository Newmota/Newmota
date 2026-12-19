/*
  led_strip.h - Bounded portable LED strip editing interface

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  estimate_milliamps(), limit_scale() and the limiter defaults are adapted from WLED's
  wled00/bus_manager.cpp, bus_manager.h and const.h, https://github.com/wled/WLED, commit 47023f4:
    Copyright (c) 2016-present Christian Schwinne and individual WLED contributors
    Licensed under the EUPL v. 1.2 or later
  Modified for Newmota in 2026: separate functions over the sum of all strips.
  Distributed here under the GPL v3 by the compatibility clause of the EUPL v. 1.2 (Article 5).
*/
/** @file led_strip.h
 * @brief Bounded portable LED strip editing interface.
 */

#pragma once
#include "newmota/platform/led_strip.h"

#include <cstddef>
#include <cstdint>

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
 * and applies the new count, order and layout, growing the buffers when needed. An unmanaged open
 * on a managed strip's pin, or with no pin, returns the managed strip as it is, as Tasmota's
 * Leds() on the WS2812 GPIO: its count, order, reverse and layout stay, the caller's are ignored.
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
/** @brief Sends a black frame at the current count and waits until it is out, as Tasmota's
 * Pixels before the count changes. The work buffer is black afterwards. */
Result clear(Handle);
/** @brief Returns whether the native frame transfer is still in progress. */
Result busy(Handle, bool&);
/** @brief Returns the strip's work buffer without copying it. */
Result buffer(Handle, Buffer&);
/** @brief Encodes and submits the current frame to the native adapter. */
Result show(Handle);
/** @brief Sends frames queued while a transfer was running and reports faults. */
void poll();

/** @brief Default PixelsLimit in mA, WLED's ABL_MILLIAMPS_DEFAULT. */
inline constexpr std::uint16_t kDefaultLimitMilliamps = 850U;
/** @brief Smallest nonzero PixelsLimit in mA; WLED raises lower limits to it. */
inline constexpr std::uint16_t kMinimumLimitMilliamps = 250U;
/** @brief Default PixelCurrent in mA per LED at full white, WLED's LED_MILLIAMPS_DEFAULT
 * (WS2812B). */
inline constexpr std::uint8_t kDefaultLedMilliamps = 55U;
/** @brief Largest PixelCurrent in mA, as WLED's LED_MILLIAMPS_DEFAULT range. */
inline constexpr std::uint8_t kMaximumLedMilliamps = 100U;
/** @brief Current of the controller itself, taken from PixelsLimit before the strips share it.
 *
 * WLED's MA_FOR_ESP for ESP32 (120 mA). One value for every platform: the ESP8266 figure (80 mA)
 * has no target here, and the other chips draw less, so the strips stay below the limit.
 */
inline constexpr std::uint32_t kControllerMilliamps = 120U;

/** @brief Sums the channel bytes of a frame, the input of estimate_milliamps().
 * @param pixels Work buffer.
 * @param bytes Its size: pixels times pixel size.
 */
[[nodiscard]] inline std::uint32_t channel_sum(
    const std::uint8_t* const pixels, const std::size_t bytes) {
    std::uint32_t sum = 0U;
    for (std::size_t i = 0U; i < bytes; ++i)
        sum += pixels[i];
    return sum;
}

/** @brief Estimates one frame's current as WLED's BusDigital::estimateCurrent.
 *
 * Every channel at 255 draws @p led_milliamps per LED; each LED adds 1 mA standby.
 * @param sum channel_sum() of the frame.
 * @param count Pixels in the frame.
 * @param pixel_size Channels per pixel, 3 or 4.
 * @return Estimated current in mA.
 */
[[nodiscard]] inline std::uint32_t estimate_milliamps(const std::uint32_t sum,
    const std::size_t count, const std::size_t pixel_size, const std::uint8_t led_milliamps) {
    // At most 512 * 4 * 255 * 100, well inside 32 bits.
    return static_cast<std::uint32_t>(sum * led_milliamps / (pixel_size * 255U) + count);
}

/** @brief The brightness scale that keeps @p milliamps within @p limit_milliamps, as WLED's
 * BusManager::applyABL with a global limit.
 * @param milliamps Estimated current of all strips.
 * @param limit_milliamps PixelsLimit; 0 turns the limiter off.
 * @return 255 within the budget, otherwise budget * 255 / estimate + 1 (at least 1).
 */
[[nodiscard]] inline std::uint8_t limit_scale(
    const std::uint32_t milliamps, const std::uint16_t limit_milliamps) {
    if (limit_milliamps == 0U)
        return 255U;
    const std::uint32_t budget =
        limit_milliamps > kControllerMilliamps ? limit_milliamps - kControllerMilliamps : 1U;
    if (milliamps <= budget)
        return 255U;
    return static_cast<std::uint8_t>(budget * 255U / milliamps + 1U);
}

/** @brief Sets the power limiter (PixelsLimit, PixelCurrent) for every strip.
 *
 * The limit is shared by all open strips: each frame is scaled while it is encoded, from the sum
 * of the newest estimate of every strip. Each show() then sends the other strips' last frames
 * again at the new scale, rescaled on the wire, so a script drawing into its buffer is never
 * sent half drawn. A change here does the same for every strip.
 * @param limit_milliamps Supply budget in mA including the controller; 0 turns it off.
 * @param led_milliamps Current of one LED at full white in mA.
 */
void set_power_limit(std::uint16_t limit_milliamps, std::uint8_t led_milliamps);
/** @brief Keeps every strip dark (black frames) while @p dark, as in a reduced boot. */
void set_dark(bool dark);
} // namespace newmota::led_strip
