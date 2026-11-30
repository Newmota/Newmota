/*
  sen5x.cpp - Optional Sensirion SEN5x environmental sensor node driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file sen5x.cpp
 * @brief Sensirion SEN50, SEN54 and SEN55 (0x69) on the I2C sensor frame.
 *
 * Name and fields follow Tasmota xsns_103_sen5x.ino: `SEN5X` with PM1, PM2.5, PM4 and PM10, then
 * NOx and VOC index, temperature, humidity and dew point where the model has them. The product
 * name selects the fields. The sensor samples once per second; reading needs 20 ms after its
 * command, so each poll reads the response to the command sent one poll earlier and sends the
 * next one instead of waiting. Values the sensor does not know yet (0xFFFF, 0x7FFF) are left out.
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/platform.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver sen5x_frame;

namespace {
using namespace i2c_sensor;

struct SenSlot {
    Slot head;
    std::int32_t value[9]; // PM1-PM10, NOx, VOC, temperature, humidity; dew point is derived.
};

static_assert(layout<SenSlot>(9));

SenSlot slots[2]{};
constexpr std::uint8_t kAddresses[]{0x69};
constexpr Field kFields[]{{"PM1", SensorQuantity::particulate_tenths},
    {"PM2.5", SensorQuantity::particulate_tenths}, {"PM4", SensorQuantity::particulate_tenths},
    {"PM10", SensorQuantity::particulate_tenths}, {"NOx", SensorQuantity::air_quality_index},
    {"VOC", SensorQuantity::air_quality_index}, {"Temperature", SensorQuantity::temperature},
    {"Humidity", SensorQuantity::humidity}, {"DewPoint", SensorQuantity::dew_point}};
// SEN50: particulates only; SEN54 adds VOC, temperature and humidity; SEN55 adds NOx.
constexpr Model kModels[]{{"SEN5X", 0x00f}, {"SEN5X", 0x1ef}, {"SEN5X", 0x1ff}};
constexpr std::uint16_t kReadValues = 0x03c4;

/** @brief Resets the sensor (stopping a measurement left running), reads the CRC-checked product
 * name, starts measuring and requests the first values. A found SEN5x adds 0.3 s to startup.
 */
bool attach(Slot& dev) {
    std::uint16_t name[3];
    if (!sensirion_command(dev, 0xd304))
        return false;
    platform::sleep_for_milliseconds(200); // Sensirion's driver waits 200 ms after a reset.
    // "SEN50", "SEN54" or "SEN55" and its terminator; the rest of the 48 bytes is not read.
    if (!sensirion_command(dev, 0xd014) || !sensirion_read_words(dev, name, 3, 50) ||
        name[0] != 0x5345 || name[1] != 0x4e35 || (name[2] & 0xff) != 0)
        return false;
    const unsigned kind = name[2] >> 8;
    dev.model = kind == '0' ? 0 : kind == '4' ? 1 : 2;
    if (!sensirion_command(dev, 0x0021))
        return false;
    platform::sleep_for_milliseconds(50); // Start takes 50 ms before the next command.
    return sensirion_command(dev, kReadValues);
}

Read read(Slot& dev, std::uint32_t) {
    auto& d = as<SenSlot>(dev);
    std::uint16_t words[8];
    const bool ok = sensirion_read_words(dev, words, 8);
    (void)sensirion_command(dev, kReadValues); // A failed request shows as a failed read.
    if (!ok)
        return Read::fail;
    // PM in 0.1 µg/m³, humidity in 0.01 %, temperature in 0.005 °C, indices in 0.1.
    constexpr std::int32_t kScale[]{100, 100, 100, 100, 10, 5, 100, 100};
    constexpr std::uint8_t kField[]{0, 1, 2, 3, 7, 6, 5, 4}; // Response order to field order.
    std::uint16_t valid = kModels[dev.model].fields;
    for (unsigned n = 0; n < 8; ++n) {
        const auto field = kField[n];
        const auto raw = words[n];
        if (n < 4 ? raw == 0xffff : raw == 0x7fff) {
            valid &= std::uint16_t(~(1U << field));
            continue;
        }
        d.value[field] = (n < 4 ? std::int32_t(raw) : std::int32_t(std::int16_t(raw))) * kScale[n];
    }
    if (!(valid & (1U << 6)) || !(valid & (1U << 7)))
        valid &= std::uint16_t(~(1U << 8)); // Dew point needs temperature and humidity.
    if (!valid)
        return Read::wait;
    dev.valid = valid;
    return Read::partial;
}

} // namespace

constexpr i2c_sensor::Driver sen5x_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots[0].head, sizeof(SenSlot), std::size(slots), attach, read, false};

extern const SensorDriverHooks sen5x_driver = i2c_sensor::hooks<sen5x_frame>();
} // namespace newmota
