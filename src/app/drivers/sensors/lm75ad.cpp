/*
  lm75ad.cpp - Optional LM75AD temperature driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file lm75ad.cpp
 * @brief NXP LM75A and compatible (0x48-0x4F) on the I2C sensor frame.
 *
 * As in Tasmota xsns_26_lm75ad.ino the chip has no ID: an unchanged power-on hysteresis
 * register (75 °C) is the detection, so the driver claims after the identifying drivers.
 */
#include "drivers/sensors/i2c_sensor.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver lm75ad_frame;

namespace {
using namespace i2c_sensor;

struct Lm75Slot {
    Slot head;
    std::int32_t value[1];
};

static_assert(layout<Lm75Slot>(1));

constexpr std::uint8_t kSlots = 8;
// kSlots Lm75Slot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f};
constexpr Field kFields[]{{"Temperature", SensorQuantity::temperature}};
constexpr Model kModels[]{{"LM75AD", 1}};
constexpr std::uint8_t kTemperature = 0, kHysteresis = 2;

bool attach(Slot& dev) {
    std::uint8_t data[2]{};
    return read_register(dev, kHysteresis, data, sizeof data) && be16(data) == 0x4b00;
}

/** @brief Reads the 11-bit two's complement temperature, 0.125 °C per step. */
Read read(Slot& dev, std::uint32_t) {
    std::uint8_t data[2]{};
    if (!read_register(dev, kTemperature, data, sizeof data))
        return Read::fail;
    const int code = be16(data) >> 5;
    as<Lm75Slot>(dev).value[0] = (code < 1024 ? code : code - 2048) * 125;
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver lm75ad_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(Lm75Slot), kSlots, attach, read, false};

extern const SensorDriverHooks lm75ad_driver = i2c_sensor::hooks<lm75ad_frame>();
} // namespace newmota
