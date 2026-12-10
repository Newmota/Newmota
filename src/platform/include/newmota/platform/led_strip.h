/*
  led_strip.h - Platform LED strip transport contract

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file led_strip.h
 * @brief Platform LED strip transport contract.
 */

#pragma once
#include "newmota/core/hardware/pin.h"
#include <cstddef>
#include <cstdint>

namespace newmota::platform::led_strip {
enum class Result : std::uint8_t {
    success,
    invalid_argument,
    unsupported,
    busy,
    no_memory,
    failed
};
using Port = std::uint8_t;
inline constexpr std::size_t kMaximumPixels = 512;
// At 3.25 MHz (the fastest allowed adapter clock), 128 zero bytes hold
// the line LOW for 315 us. Both ends include reset, including the first show.
inline constexpr std::size_t kResetBytes = 128;

enum class Order : std::uint8_t { rgb, grb, rbg, gbr, brg, bgr };

/** @brief The frame format a native adapter takes. */
enum class Wire : std::uint8_t {
    /// MSB-first 4-bit 1000/1100 symbols with kResetBytes LOW bytes at both ends.
    symbols,
    /// Data bytes in wire order only; the adapter generates bit timing and reset.
    bytes,
};

/** @brief The frame format of this build's native adapter. */
Wire wire();

/** @brief Bytes per pixel in a work buffer, as in Tasmota's TasmotaLED. */
inline constexpr std::size_t pixel_size(bool rgbw) {
    return rgbw ? 4U : 3U;
}

/** @brief Size of an encoded frame of @p pixels in format @p format. */
inline constexpr std::size_t wire_size(std::size_t pixels, bool rgbw, Wire format) {
    return format == Wire::bytes ? pixels * pixel_size(rgbw)
                                 : pixels * pixel_size(rgbw) * 4U + 2 * kResetBytes;
}

/** @brief Encodes pixels in @p format: wire order, reverse, and for symbols the reset periods.
 * @param pixels Source pixels in logical order, 3 bytes R G B per pixel, or 4 bytes W R G B
 *        for RGBW (Tasmota's work buffer layout). Wire order and reverse apply only here.
 * @param count Number of pixels to encode.
 * @param order Channel order used on the wire.
 * @param reverse Whether to emit the pixel sequence in reverse order.
 * @param output Destination wire buffer.
 * @param capacity Capacity of @p output in bytes.
 * @param rgbw Whether to encode the fourth white channel.
 * @param white_first Whether the white channel precedes RGB channels.
 * @param format Wire format the native adapter takes.
 * @return The encoding result.
 */
Result encode(const std::uint8_t*, std::size_t, Order, bool reverse, std::uint8_t*, std::size_t,
    bool rgbw, bool white_first, Wire format);
/** @brief Opens a native port for the application task.
 *
 * SDK and IRQ work must not access VM storage. A `failed` result leaves hardware
 * ownership uncertain; other failures leave it untouched or safely disabled.
 * The caller retains ownership of the GPIO pad.
 * @param bytes Largest frame the port transmits, at most
 *        wire_size(kMaximumPixels, true, wire()).
 */
Result open(PinId, std::size_t bytes, Port&);
/** @brief Starts transmission from a buffer that remains immutable until ready. */
Result transmit(Port, const std::uint8_t*, std::size_t);
/** @brief Polls through FIFO, final shift bit, and trailing reset completion.
 *
 * A terminal failure does not establish safe cleanup; the adapter retains
 * buffers and hardware ownership until recovery is known to be safe.
 */
Result readiness(Port);
/** @brief Closes an idle native port; failure retains hardware and pad ownership. */
Result close(Port);
} // namespace newmota::platform::led_strip
