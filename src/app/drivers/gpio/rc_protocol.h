/*
  rc_protocol.h - Fixed-code RF pulse ratios and frame decoding

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file rc_protocol.h
 * @brief Fixed-code RF pulse ratios and frame decoding.
 */

#pragma once
#include "newmota/platform/edge_capture.h"

namespace newmota::rc_switch {
inline constexpr unsigned kMinGap = 2200; // Longer than any data low (3 × 700 µs).
inline constexpr unsigned kMaxPulse = 700;

struct Pair {
    std::uint8_t first, second;
};

struct Protocol {
    std::uint8_t id;
    std::uint16_t unit;
    Pair sync, zero, one;
    bool inverted;

    /** @brief Long low sync in pulse units, irrespective of data polarity. */
    constexpr unsigned gap_units() const { return inverted ? sync.first : sync.second; }

    constexpr unsigned mark_units() const { return inverted ? sync.second : sync.first; }

    /** @brief Keep the shortest sync above every data half, and below the idle timeout. */
    constexpr bool accepts(unsigned pulse) const {
        return pulse >= 100 && pulse <= kMaxPulse && pulse * gap_units() >= kMinGap;
    }

    constexpr std::uint64_t bit() const { return UINT64_C(1) << (id - 1); }
};

// Wire ratios from Tasmota's rc-switch (Copyright (c) 2011 Suat Özgür,
// https://github.com/sui77/rc-switch, LGPL-2.1-or-later).
// Every row has one long low sync and a constant number of units per data bit.
inline constexpr Protocol protocols[]{
    {1, 350, {1, 31}, {1, 3}, {3, 1}, false},
    {2, 650, {1, 10}, {1, 2}, {2, 1}, false},
    {4, 380, {1, 6}, {1, 3}, {3, 1}, false},
    {5, 500, {6, 14}, {1, 2}, {2, 1}, false},
    {6, 450, {23, 1}, {1, 2}, {2, 1}, true},
    {8, 320, {36, 1}, {1, 2}, {2, 1}, true},
    {17, 500, {1, 23}, {1, 2}, {2, 1}, false},
    {26, 385, {1, 17}, {1, 2}, {2, 1}, false},
};

struct Code {
    std::uint64_t data{};
    unsigned bits{}, protocol{}, pulse{};
};

/** @brief Decode between long low intervals, with the opening gap at begin.
 * @param end Index of the closing gap or count if the line is still idle.
 * @return True only for a complete, nonzero code in an enabled protocol.
 */
bool decode(const platform::edge_capture::RawView& samples, unsigned begin, unsigned end,
    std::uint64_t mask, Code& code);
} // namespace newmota::rc_switch
