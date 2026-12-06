/*
  scd40.cpp - Optional Sensirion SCD4x CO2 driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file scd40.cpp
 * @brief Sensirion SCD40, SCD41, SCD42 and SCD43 (0x62) on the I2C sensor frame.
 *
 * Commands and names follow Tasmota xsns_92_scd40.ino: periodic measurement, one sample every
 * five seconds. Each poll asks whether a sample is ready and reads it if so.
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/platform.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver scd40_frame;

namespace {
using namespace i2c_sensor;

struct ScdSlot {
    Slot head;
    std::int32_t value[4]; // CO2, temperature, humidity; dew point is derived by the service.
    std::uint32_t sampled; // Time of the last sample in milliseconds.
};

static_assert(layout<ScdSlot>(4));

constexpr std::uint8_t kSlots = 2;
// kSlots ScdSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x62};
constexpr Field kFields[]{{"CarbonDioxide", SensorQuantity::carbon_dioxide},
    {"Temperature", SensorQuantity::temperature}, {"Humidity", SensorQuantity::humidity},
    {"DewPoint", SensorQuantity::dew_point}};
constexpr Model kModels[]{
    {"SCD40", 15}, {"SCD41", 15}, {"SCD42", 15}, {"SCD43", 15}, {"SCD4X", 15}};
constexpr std::uint32_t kHoldMs = 10000; // Two sample periods.

/** @brief Stops a measurement left running before a restart, reads the variant and starts
 * periodic measurement.
 */
bool attach(Slot& dev) {
    std::uint16_t variant{};
    if (!sensirion_command(dev, 0x3f86))
        return false;
    platform::sleep_for_milliseconds(500); // Stop takes 500 ms before the next command.
    if (!sensirion_command(dev, 0x202f) || !sensirion_read_words(dev, &variant, 1, 1))
        return false;
    // Tasmota: bits 15-12 are 0, 1, 2 or 5 for SCD40, SCD41, SCD42 and SCD43.
    const unsigned kind = variant >> 12U;
    dev.model = (kind <= 2 ? kind : kind == 5 ? 3U : 4U) & 7U;
    return sensirion_command(dev, 0x21b1);
}

Read read(Slot& dev, const std::uint32_t now) {
    auto& d = as<ScdSlot>(dev);
    std::uint16_t words[3];
    if (!sensirion_command(dev, 0xe4b8) || !sensirion_read_words(dev, words, 1, 1))
        return Read::fail;
    if (!(words[0] & 0x7ffU)) {
        // Between the five-second samples the values stay current: partial keeps the valid
        // mask and clears the misses. Ten seconds without a sample turns it into a wait, so a
        // stalled chip still drops out after five more polls.
        return dev.valid && now - d.sampled < kHoldMs ? Read::partial : Read::wait;
    }
    if (!sensirion_command(dev, 0xec05) || !sensirion_read_words(dev, words, 3, 1))
        return Read::fail;
    d.value[0] = std::int32_t(words[0]) * 1000; // ppm
    d.value[1] = sensirion_temperature(words[1]);
    d.value[2] = sensirion_humidity(words[2]);
    d.sampled = now;
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver scd40_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(ScdSlot), kSlots, attach, read, false};

extern const SensorDriverHooks scd40_driver = i2c_sensor::hooks<scd40_frame>();
} // namespace newmota
