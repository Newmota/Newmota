/*
  ir_daikin160.h - Two-section Daikin160 infrared states

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file ir_daikin160.h
 * @brief Daikin160 full-state transmission and reception.
 */
#pragma once
#include "drivers/gpio/ir_protocol.h"

#include <cstddef>
#include <cstdint>

namespace newmota::ir::daikin160 {
inline constexpr unsigned kGapUs = 29650;
inline constexpr unsigned kFirstBytes = 7;

/** @brief Fields of an IRHVAC command besides the state itself. */
struct Command {
    std::uint32_t channel{1};
    bool send{true}; ///< False for Tasmota's `StateMode` `StoreOnly`.
};

struct State {
    std::uint8_t bytes[20];
    /** @brief Packs an IRHVAC object as Tasmota and IRac::daikin160 do: unknown keys and values
     * fall back to defaults. Fails for invalid JSON, a vendor other than DAIKIN160 or an
     * invalid `Channel`.
     */
    bool pack(std::string_view json, Command& command);
    /** @brief Accepts `0x` and 40 hex digits; `lsb` applies Tasmota's DataLSB bit reversal. */
    bool parse(std::string_view text, bool lsb, unsigned bits);
    /** @brief Formats a replayable state in byte order, including leading zeroes. */
    void format(char (&text)[43]) const;
    /** @brief Writes Tasmota's IRHVAC state object. @return Its length, or 0 if it does not fit. */
    unsigned format_hvac(char* out, std::size_t capacity) const;
    /** @brief Reuses the ordinary TX buffer for one section at a time. */
    void encode(Frame& frame, bool second) const;
};

enum class Match { other, first, complete, fragment };

/** @brief Classifies one section by IRremoteESP8266's Daikin timings.
 * A first section fills bytes 0-6 of @p state. A second section completes the state only
 * with the pending @p first section, a matching @p gap_us and both checksums.
 */
Match decode(const RawView& frame, unsigned gap_us, const std::uint8_t* first, State& state);
} // namespace newmota::ir::daikin160
