/*
  alecto_protocol.h - Alecto V2 OOK weather frames

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Wire format from Tasmota xsns_37_rfsensor.ino, Copyright (C) 2021 Theo Arends,
  based on Nodo-team (Martinus van den Broek), GPL version 3 or later.
*/

/** @file alecto_protocol.h
 * @brief Alecto V2 OOK weather frames.
 */

#pragma once
#include "newmota/platform/edge_capture.h"

namespace newmota::alecto {
struct Report {
    std::int32_t temperature{};
    unsigned station{}, humidity{}, wind{}, gust{}, rain{}, direction{};
    bool compass{};
};

inline constexpr unsigned kMaxFrame = 175; ///< Highs and lows of 88 bits without the closing low.

/** @brief Nominal highs are about 500 us for one and 1500 us for zero, lows 1000 us. */
inline bool is_pulse(const platform::edge_capture::RawView& samples, unsigned offset) {
    return samples[offset] >= 200 && samples[offset] <= (samples.high(offset) ? 2000 : 1800);
}

/** @brief Decode valid pulses from the first to the last high. The leading ones may be clipped. */
inline bool decode(
    const platform::edge_capture::RawView& samples, unsigned begin, unsigned end, Report& report) {
    if (samples.lost || end > samples.count || begin > end || end < begin + 145 ||
        end > begin + kMaxFrame || !samples.high(begin) || samples.high(end))
        return false;
    const unsigned bits = (end - begin + 1) / 2;
    const unsigned bytes = bits > 80 ? 10 : 9;
    const unsigned header = bits - 8 * bytes;
    std::uint8_t data[10]{};
    for (unsigned i = 0; i < bits; ++i) {
        const bool one = samples[begin + 2 * i] < 768;
        if (i < header) {
            if (!one)
                return false;
        } else {
            auto& byte = data[(i - header) / 8];
            byte = static_cast<std::uint8_t>((byte << 1) | one);
        }
    }
    const auto type = data[0] >> 4;
    if ((type != 0xA && type != 5) || data[3] > 100)
        return false;
    std::uint8_t crc{};
    for (unsigned i = 0; i < bytes; ++i) {
        crc ^= data[i];
        for (unsigned b = 0; b < 8; ++b)
            crc = static_cast<std::uint8_t>((crc << 1) ^ ((crc & 0x80) ? 0x31 : 0));
    }
    if (crc)
        return false;
    report.temperature = (((data[1] & 3) * 256 + data[2]) - 400) * 100;
    report.station = ((data[0] & 15U) << 4) | (data[1] >> 4);
    report.humidity = data[3];
    report.wind = data[4];
    report.gust = data[5];
    report.rain = data[6] * 256U + data[7];
    report.compass = bytes == 10;
    report.direction = data[8] & 15U;
    return true;
}

/** @brief Accumulated tips since local midnight. A reset establishes a new baseline. */
struct Rain {
    unsigned day{}, tips{};

    void update_day(unsigned today) {
        if (day && day != today)
            tips = 0;
        day = today;
    }

    void add(const Report& previous, const Report& next, bool same_station) {
        if (!same_station)
            tips = 0;
        else if (next.rain > previous.rain)
            tips += next.rain - previous.rain;
    }
};
} // namespace newmota::alecto
