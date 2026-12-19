/*
  led_strip_encoding.cpp - Allocation-free LED strip wire encoding

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file led_strip_encoding.cpp
 * @brief Allocation-free LED strip wire encoding.
 */

#include "newmota/platform/led_strip.h"
#include <cstring>

namespace newmota::platform::led_strip {
namespace {
/** @brief Writes one channel value as wire bytes or symbols and returns the next position. */
std::uint8_t* put(std::uint8_t* cursor, unsigned value, const bool symbols) {
    if (!symbols) {
        *cursor++ = static_cast<std::uint8_t>(value);
        return cursor;
    }
    // Two bits per byte, MSB first: 0x8 sends a 0, 0xc a 1.
    for (int n = 0; n < 4; ++n, value <<= 2)
        *cursor++ = static_cast<std::uint8_t>(0x88U | (value >> 1 & 0x40U) | (value >> 4 & 0x04U));
    return cursor;
}

/** @brief Reads one channel value written by put(). */
unsigned get(const std::uint8_t* cursor, const bool symbols) {
    if (!symbols)
        return *cursor;
    unsigned value = 0U;
    for (unsigned byte = 0U; byte < 4U; ++byte, ++cursor)
        value = (value << 2U) | ((*cursor & 0x40U) ? 2U : 0U) | ((*cursor & 0x04U) ? 1U : 0U);
    return value;
}
} // namespace

Result encode(const std::uint8_t* pixels, std::size_t count, Order order, bool reverse,
    std::uint8_t* output, std::size_t capacity, bool rgbw, bool white_first, Wire format,
    const std::uint8_t scale) {
    if (!pixels || !output || !count || count > kMaximumPixels ||
        unsigned(order) > unsigned(Order::bgr) || capacity < wire_size(count, rgbw, format))
        return Result::invalid_argument;
    constexpr unsigned channels[6][3] = {
        {0, 1, 2}, {1, 0, 2}, {0, 2, 1}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    const bool symbols = format == Wire::symbols;
    if (symbols)
        std::memset(output, 0, wire_size(count, rgbw, format));
    auto* cursor = output + (symbols ? kResetBytes : 0U);
    // (value * (scale + 1)) >> 8 keeps 255 exact and makes 0 black.
    const unsigned factor = scale + 1U;
    const auto size = pixel_size(rgbw);
    for (std::size_t i = 0; i < count; ++i) {
        // RGBW pixels hold W first, then R G B, as in Tasmota's work buffer.
        const auto* p = pixels + (reverse ? count - 1 - i : i) * size;
        const auto* rgb = p + (rgbw ? 1 : 0);
        if (rgbw && white_first)
            cursor = put(cursor, (p[0] * factor) >> 8U, symbols);
        for (unsigned c = 0; c < 3U; ++c)
            cursor = put(cursor, (rgb[channels[unsigned(order)][c]] * factor) >> 8U, symbols);
        if (rgbw && !white_first)
            cursor = put(cursor, (p[0] * factor) >> 8U, symbols);
    }
    return Result::success;
}

Result rescale(std::uint8_t* frame, const std::size_t values, const Wire format,
    const std::uint8_t from, const std::uint8_t to) {
    if (!frame || !values || values > kMaximumPixels * pixel_size(true))
        return Result::invalid_argument;
    if (from == to)
        return Result::success;
    const bool symbols = format == Wire::symbols;
    auto* cursor = frame + (symbols ? kResetBytes : 0U);
    for (std::size_t i = 0; i < values; ++i) {
        // For from = 255 this is encode()'s own rounding; otherwise within one step of it.
        const unsigned value = get(cursor, symbols) * (to + 1U) / (from + 1U);
        cursor = put(cursor, value > 255U ? 255U : value, symbols);
    }
    return Result::success;
}
} // namespace newmota::platform::led_strip
