/*
  ir_hvac.h - Daikin160 and Haier AC infrared states

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file ir_hvac.h
 * @brief Full-state air conditioner transmission and reception.
 */
#pragma once
#include "drivers/gpio/ir_protocol.h"

#include <cstddef>
#include <cstdint>

namespace newmota::ir::hvac {
inline constexpr unsigned kDaikinGapUs = 29650;
inline constexpr unsigned kFirstBytes = 7; ///< First section of Daikin160.
inline constexpr unsigned kMaxBytes = 22;
inline constexpr unsigned kStateText = 2 * kMaxBytes + 3; ///< Hex digits, 0x and terminator.

/** @brief IRremoteESP8266 protocol numbers accepted by IRHVAC. */
enum class Type : std::uint8_t {
    none,
    haier = 38,
    yrw02 = 44,
    daikin160 = 65,
    haier176 = 101,
    haier160 = 115
};

/** @brief Looks up a full-state protocol by name for IRSend. */
Type protocol(std::string_view name);

struct State;

/** @brief Tasmota's IRHVAC settings, either requested or decoded from a received state. */
struct Climate {
    /** @brief Bits of flags. IRHVAC reads quiet through ifeel in this order. */
    enum Flag { quiet, turbo, econo, light, filter, clean, beep, ifeel, power, celsius };

    static constexpr int kNoSensor = -1000; ///< Tasmota's kNoTempValue.

    const char* mode{"Auto"};
    const char* fan{"Auto"};
    const char* vertical{"Off"};
    const char* horizontal{"Off"};
    int model{-1};
    int temp{250};         ///< In tenths of a degree.
    int sensor{kNoSensor}; ///< In tenths of a degree.
    int sleep{-1};
    int clock{-1};
    unsigned flags{};

    bool on(Flag flag) const { return flags >> flag & 1; }

    void set(unsigned flag, bool value) { flags |= static_cast<unsigned>(value) << flag; }

    /** @brief Writes Tasmota's IRHVAC state object. @return Its length, or 0 if it does not fit. */
    unsigned format(const State& state, char* out, std::size_t capacity) const;
};

/** @brief Fields of an IRHVAC command besides the state itself. */
struct Command {
    std::uint32_t channel{1};
    bool send{true};   ///< False for Tasmota's `StateMode` `StoreOnly`.
    Climate climate{}; ///< The request as Tasmota reports it, not limited to the protocol.
};

struct State {
    Type type{};
    std::uint8_t bytes[kMaxBytes];

    const char* name() const;
    unsigned size() const;

    /** @brief Packs a complete IRHVAC command using Tasmota's field defaults. */
    bool pack(std::string_view json, Command& command);
    /** @brief Reads exactly size() hex bytes for the selected type, with Tasmota's DataLSB option.
     */
    bool parse(std::string_view text, bool lsb, unsigned bits);
    /** @brief Formats a replayable state in byte order, including leading zeroes. */
    void format(char (&text)[kStateText]) const;
    /** @brief Decodes the settings of a received state. */
    Climate climate() const;
    /** @brief Reuses the ordinary TX buffer for one section at a time. */
    void encode(Frame& frame, bool second) const;
};

enum class Match { other, first, complete, fragment };

/** @brief Matches a Haier state or one Daikin160 section.
 * The first Daikin section fills bytes 0-6 of @p state. The second completes the state only
 * with the pending @p first section, a matching @p gap_us and both checksums.
 */
Match decode(const RawView& frame, unsigned gap_us, const std::uint8_t* first, State& state);
} // namespace newmota::ir::hvac
