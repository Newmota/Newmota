/*
  scd30.cpp - Optional Sensirion SCD30 CO2 driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file scd30.cpp
 * @brief Sensirion SCD30 (0x61) on the I2C sensor frame.
 *
 * Name and fields follow Tasmota xsns_42_scd30.ino: continuous measurement at the interval
 * stored in the sensor (2 s by default). Each poll asks whether a sample is ready and reads it
 * if so. The SCD30 stretches the clock for up to 30 ms (150 ms during a daily calibration) and
 * wants a STOP and at least 3 ms between a command and its read, so it uses its own transfers
 * with a 200 ms deadline instead of the frame helpers' 25 ms.
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/i2c.h"
#include "newmota/platform/platform.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver scd30_frame;

namespace {
using namespace i2c_sensor;

struct ScdSlot {
    Slot head;
    std::int32_t value[4];  // CO2, temperature, humidity; dew point is derived by the service.
    std::uint32_t sampled;  // Time of the last sample (or soft reset) in milliseconds.
    std::uint16_t interval; // Measurement interval in seconds.
};

static_assert(layout<ScdSlot>(4));

constexpr std::uint8_t kSlots = 2;
// kSlots ScdSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x61};
constexpr Field kFields[]{{"CarbonDioxide", SensorQuantity::carbon_dioxide},
    {"Temperature", SensorQuantity::temperature}, {"Humidity", SensorQuantity::humidity},
    {"DewPoint", SensorQuantity::dew_point}};
constexpr Model kModels[]{{"SCD30", 15}};
constexpr std::uint32_t kDeadlineMs = 200;

bool send(const Slot& dev, const std::uint8_t* data, const std::size_t size) {
    return platform::i2c::transfer(dev.bus, dev.address, data, size, nullptr, 0, kDeadlineMs) ==
           platform::i2c::Result::success;
}

/** @brief Sends @p command, waits 3 ms and reads @p count CRC-checked words (at most six). */
bool request(
    const Slot& dev, const std::uint16_t command, std::uint16_t* words, const std::size_t count) {
    const std::uint8_t data[]{std::uint8_t(command >> 8), std::uint8_t(command)};
    std::uint8_t response[6 * 3];
    if (!send(dev, data, sizeof data))
        return false;
    platform::delay_microseconds(3000);
    return platform::i2c::transfer(dev.bus, dev.address, nullptr, 0, response, count * 3,
               kDeadlineMs) == platform::i2c::Result::success &&
           sensirion_words(response, words, count);
}

/** @brief Converts an IEEE 754 single (two big-endian words) to milli-units without floating
 * point; false for NaN, infinity or a magnitude of 2^21 or more.
 */
bool milli(const std::uint16_t high, const std::uint16_t low, std::int32_t& out) {
    const std::uint32_t bits = (std::uint32_t(high) << 16) | low;
    const unsigned exponent = (bits >> 23) & 0xffU;
    if (exponent >= 148)
        return false;
    if (exponent < 110) { // Below 2^-17: rounds to 0.
        out = 0;
        return true;
    }
    // value = mantissa * 2^(exponent - 150); the shift is 3..40.
    const unsigned shift = 150 - exponent;
    const std::uint64_t scaled = std::uint64_t((bits & 0x7fffffU) | 0x800000U) * 1000U;
    const auto magnitude = std::int32_t((scaled + (std::uint64_t{1} << (shift - 1))) >> shift);
    out = bits >> 31 ? -magnitude : magnitude;
    return true;
}

/** @brief Identifies the SCD30 by its CRC-checked firmware version, reads the interval and starts
 * continuous measurement without pressure compensation (Tasmota's start argument 0). A running
 * measurement accepts the start again, so the 2 s soft reset Tasmota sends first is skipped.
 */
bool attach(Slot& dev) {
    auto& d = as<ScdSlot>(dev);
    std::uint16_t word{};
    if (!request(dev, 0xd100, &word, 1))
        return false;
    d.interval = request(dev, 0x4600, &word, 1) && word >= 2 && word <= 1800 ? word : 2;
    d.sampled = platform::monotonic_milliseconds();
    constexpr std::uint8_t kStart[]{0x00, 0x10, 0x00, 0x00, 0x81}; // Argument 0 and its CRC.
    return send(dev, kStart, sizeof kStart);
}

Read read(Slot& dev, const std::uint32_t now) {
    auto& d = as<ScdSlot>(dev);
    std::uint16_t words[6];
    if (!request(dev, 0x0202, words, 1))
        return Read::fail;
    if (words[0] != 1) {
        const std::uint32_t age = now - d.sampled, period = d.interval * 1000U;
        // Between samples the values stay current for two intervals: partial keeps the valid
        // mask and clears the misses.
        if (dev.valid && age < 2 * period)
            return Read::partial;
        // Tasmota re-initializes after three missed intervals. The soft reset reboots the chip
        // (2 s), which resumes the continuous measurement it keeps in non-volatile memory.
        if (age >= 3 * period) {
            constexpr std::uint8_t kReset[]{0xd3, 0x04};
            (void)send(dev, kReset, sizeof kReset);
            d.sampled = now;
            dev.valid = 0;
        }
        return Read::wait;
    }
    if (!request(dev, 0x0300, words, 6) || !milli(words[0], words[1], d.value[0]) ||
        !milli(words[2], words[3], d.value[1]) || !milli(words[4], words[5], d.value[2]))
        return Read::fail;
    d.sampled = now;
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver scd30_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(ScdSlot), kSlots, attach, read, false};

extern const SensorDriverHooks scd30_driver = i2c_sensor::hooks<scd30_frame>();
} // namespace newmota
