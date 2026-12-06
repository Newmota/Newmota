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
 * The start and read steps are shared with the SEN6x driver.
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

constexpr std::uint8_t kSlots = 2;
// kSlots SenSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x69};
constexpr Field kFields[]{{"PM1", SensorQuantity::particulate_tenths},
    {"PM2.5", SensorQuantity::particulate_tenths}, {"PM4", SensorQuantity::particulate_tenths},
    {"PM10", SensorQuantity::particulate_tenths}, {"NOx", SensorQuantity::air_quality_index},
    {"VOC", SensorQuantity::air_quality_index}, {"Temperature", SensorQuantity::temperature},
    {"Humidity", SensorQuantity::humidity}, {"DewPoint", SensorQuantity::dew_point}};
// SEN50: particulates only; SEN54 adds VOC, temperature and humidity; SEN55 adds NOx.
constexpr Model kModels[]{{"SEN5X", 0x00f}, {"SEN5X", 0x1ef}, {"SEN5X", 0x1ff}};
constexpr std::uint16_t kReadValues = 0x03c4;
// Response order: PM1-PM10 in 0.1 µg/m³, humidity in 0.01 %, temperature in 0.005 °C, VOC and NOx
// index in 0.1.
constexpr NodeWord kWords[]{{0, false, 100}, {1, false, 100}, {2, false, 100}, {3, false, 100},
    {7, true, 10}, {6, true, 5}, {5, true, 100}, {4, true, 100}};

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
    return sensirion_node_start(dev, kReadValues);
}

Read read(Slot& dev, std::uint32_t) {
    return sensirion_node_read(dev, as<SenSlot>(dev).value, kReadValues, kWords, std::size(kWords),
        kModels[dev.model].fields, 8);
}

} // namespace

constexpr i2c_sensor::Driver sen5x_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(SenSlot), kSlots, attach, read, false};

extern const SensorDriverHooks sen5x_driver = i2c_sensor::hooks<sen5x_frame>();
} // namespace newmota
