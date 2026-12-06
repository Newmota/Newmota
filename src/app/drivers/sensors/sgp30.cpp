/*
  sgp30.cpp - Optional Sensirion SGP30 air quality driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file sgp30.cpp
 * @brief Sensirion SGP30 (0x58) on the I2C sensor frame.
 *
 * Name and fields follow Tasmota xsns_21_sgp30.ino: eCO2 in ppm and TVOC in ppb from
 * measure_iaq, which the dynamic baseline algorithm needs once per second, so each poll sends it
 * and waits the 12 ms measurement inline. The first 15 s after init_air_quality report 400 ppm and
 * 0 ppb. Without a global humidity there is no humidity compensation, and no baseline is kept
 * (Tasmota reads it every 30 s but does not store it).
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/platform.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver sgp30_frame;

namespace {
using namespace i2c_sensor;

struct SgpSlot {
    Slot head;
    std::int32_t value[2]; // eCO2, TVOC.
};

static_assert(layout<SgpSlot>(2));

constexpr std::uint8_t kSlots = 2;
// kSlots SgpSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x58};
constexpr Field kFields[]{
    {"eCO2", SensorQuantity::carbon_dioxide}, {"TVOC", SensorQuantity::volatile_organic_parts}};
constexpr Model kModels[]{{"SGP30", 3}};

/** @brief Reads the CRC-checked serial number and feature set (product type 0, SGP30 feature set
 * 0x002x as Adafruit's check), then starts the air quality algorithm. Like Tasmota, a first
 * failure is retried once after init_air_quality.
 */
bool attach(Slot& dev) {
    std::uint16_t words[3];
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (sensirion_command(dev, 0x3682) && sensirion_read_words(dev, words, 3, 1) &&
            sensirion_command(dev, 0x202f) && sensirion_read_words(dev, words, 1, 10) &&
            (words[0] & 0xf0f0U) == 0x0020U)
            return sensirion_command(dev, 0x2003); // init_air_quality, done within 10 ms.
        if (!sensirion_command(dev, 0x2003))
            return false;
        platform::sleep_for_milliseconds(10);
    }
    return false;
}

Read read(Slot& dev, std::uint32_t) {
    std::uint16_t words[2];
    if (!sensirion_command(dev, 0x2008) || !sensirion_read_words(dev, words, 2, 12))
        return Read::fail;
    auto& d = as<SgpSlot>(dev);
    d.value[0] = std::int32_t(words[0]) * 1000; // ppm
    d.value[1] = std::int32_t(words[1]) * 1000; // ppb
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver sgp30_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(SgpSlot), kSlots, attach, read, false};

extern const SensorDriverHooks sgp30_driver = i2c_sensor::hooks<sgp30_frame>();
} // namespace newmota
