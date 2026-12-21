/*
  rc_protocol.cpp - Integer ratio matching for fixed-code RF

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file rc_protocol.cpp
 * @brief Integer ratio matching for fixed-code RF.
 */

#include "drivers/gpio/rc_protocol.h"

namespace newmota::rc_switch {
namespace {
bool near(unsigned actual, unsigned expected, unsigned tolerance) {
    return actual + tolerance >= expected && actual <= expected + tolerance;
}
} // namespace

bool decode(const platform::edge_capture::RawView& samples, unsigned begin, unsigned end,
    std::uint64_t mask, Code& code) {
    // Inverted frames start with the sync mark, normal ones end with it.
    // An idle line can supply the closing gap only.
    if (samples.lost || end > samples.count || begin > end || end < begin + 18 ||
        end > begin + 130 || ((end - begin) & 1U) || samples.high(begin))
        return false;
    const unsigned gap = samples[begin];
    if (gap == UINT16_MAX || (end < samples.count && !near(samples[end], gap, gap / 4)))
        return false;
    const auto bits = (end - begin - 2) / 2;
    constexpr auto both = UINT64_C(1) | UINT64_C(1) << 16; // Protocols 1 and 17.
    for (const auto& row : protocols) {
        if (!(mask & row.bit()))
            continue;
        const unsigned ratio = row.gap_units();
        const unsigned unit = (gap + ratio / 2) / ratio;
        const auto tolerance = unit * 45 / 100;
        if (!row.accepts(unit) ||
            !near(samples[row.inverted ? begin + 1 : end - 1], unit * row.mark_units(), tolerance))
            continue;
        unsigned offset = begin + (row.inverted ? 2 : 1);
        std::uint64_t data{};
        unsigned one_us{}, zero_us{}, period_us{}, ones{};
        unsigned i{};
        for (; i < bits; ++i, offset += 2) {
            const auto first = samples[offset], second = samples[offset + 1];
            const auto matches = [&](Pair pair) {
                return near(first, unit * pair.first, tolerance) &&
                       near(second, unit * pair.second, tolerance);
            };
            data <<= 1;
            if (matches(row.one)) {
                data |= 1;
                one_us += first;
                ++ones;
            } else if (matches(row.zero))
                zero_us += first;
            else
                break;
            period_us += first + second;
        }
        if (i == bits && data) {
            // Frames of 17 match row 1 as well. The highs of ones and zeros differ by 1/2 of a
            // bit period in 1 and by 1/3 in 17, also when the receiver stretches every high.
            if (row.id == 1 && (mask & both) == both && ones < bits &&
                12 * (one_us / ones - zero_us / (bits - ones)) < 5 * (period_us / bits))
                continue;
            code = {data, bits, row.id, unit};
            return true;
        }
    }
    return false;
}
} // namespace newmota::rc_switch
