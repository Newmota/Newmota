/*
  ir_protocol.h - Infrared pulse timing and compact raw data

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file ir_protocol.h
 * @brief Infrared pulse timing and compact raw data.
 */

#pragma once
#include "newmota/platform/edge_capture.h"
#include "newmota_features.h"
#include <string_view>

namespace newmota::ir {
using platform::edge_capture::RawView;
inline constexpr unsigned kIdleUs = 8000;
inline constexpr unsigned kMaxFrameUs = 150000;

/** @brief Returns a complete active-low frame or an empty view. Advances consumed over
 * the frame and its gap, leaving any incomplete suffix in the capture ring.
 */
RawView next_frame(const RawView& view, bool idle, std::uint16_t& consumed);

struct Pair {
    std::uint16_t mark, space;
};

/** @brief Scalars are sent most significant bit first. Without a trailer the final space is idle.
 */
struct Protocol {
    const char* name;
    Pair leader, zero, one;
    std::uint16_t trailer, repeat_space, frequency;
    std::uint32_t period;
    std::uint8_t bits[3], minimum_frames;

    enum Check : std::uint8_t { none, inverse, duplicate_and_inverse } check;

    bool headerless_repeat{}; ///< Send the data and trailer again without the leader.
    /** RC5 uses Manchester half-bits instead of the leader and pulse pairs. */
    std::uint16_t rc5_half_us{};

    /** @brief Accepts only explicitly supported scalar widths. */
    bool accepts(unsigned width) const {
        return width && (width == bits[0] || width == bits[1] || width == bits[2]);
    }
};

inline constexpr Protocol protocols[]{
    {"NEC", {8960, 4480}, {560, 560}, {560, 1680}, 560, 2240, 38000, 108080, {32}, 1,
        Protocol::inverse},
    {"SAMSUNG", {4480, 4480}, {560, 560}, {560, 1680}, 560, 0, 38000, 108080, {32}, 1,
        Protocol::duplicate_and_inverse},
    {"SONY", {2400, 600}, {600, 600}, {1200, 600}, 0, 0, 40000, 45000, {12, 15, 20}, 3,
        Protocol::none},
    {"RC5", {}, {}, {}, 0, 0, 36000, 113778, {12}, 1, Protocol::none, false, 889},
    {"JVC", {8400, 4200}, {525, 525}, {525, 1725}, 525, 0, 38000, 60000, {16}, 1, Protocol::none,
        true},
};

struct Frame {
    std::uint16_t us[255];
    unsigned count{};
};

struct Code {
    const Protocol* protocol{};
    unsigned bits{};
    std::uint32_t data{};
    bool repeat{};
};

/** @brief Builds one full scalar waveform or its protocol-specific repeat. */
bool encode(Frame& frame, const Code& code);
/** @brief Matches a complete frame starting and ending on a mark, excluding the gap. */
Code decode(const RawView& frame);
/** @brief Fingerprints relative lengths two entries apart as in IRremoteESP8266. */
std::uint32_t fingerprint(const RawView& frame);
/** @brief Parses alternating unsigned CSV or signed compact timings. */
bool parse_raw(std::string_view text, Frame& frame);
#if USE_IR_FULL
/** @brief Returns the compact waveform length, or zero if it cannot be replayed in full. */
unsigned compact(const RawView& frame, char* out, unsigned capacity);
#endif
} // namespace newmota::ir
