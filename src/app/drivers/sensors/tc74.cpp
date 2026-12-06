/*
  tc74.cpp - Optional TC74 temperature driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file tc74.cpp
 * @brief TC74 on the shared I2C sensor frame; every device name carries its address.
 */
#include "drivers/sensors/i2c_sensor.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver tc74_frame;

namespace {
using namespace i2c_sensor;

struct Tc74Slot {
    Slot head;
    std::int32_t value[1];
};

static_assert(layout<Tc74Slot>(1));

constexpr std::uint8_t kSlots = 16;
// kSlots Tc74Slot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f};
constexpr Field kFields[]{{"Temperature", SensorQuantity::temperature}};
constexpr Model kModels[]{{"TC74", 1}};
constexpr std::uint8_t kConfig = 1, kTemperature = 0;
constexpr std::uint8_t kStandby = 0x80, kDataReady = 0x40, kReserved = 0x3f;

/** @brief TC74 has no product ID: require the reserved configuration bits, then leave standby. */
bool attach(Slot& dev) {
    std::uint8_t config{};
    if (!read_register(dev, kConfig, &config, 1) || (config & kReserved))
        return false;
    return !(config & kStandby) || write_register(dev, kConfig, 0);
}

/** @brief Checks DATA_RDY and reads signed Celsius. */
Read read(Slot& dev, std::uint32_t) {
    std::uint8_t config{}, temperature{};
    if (!read_register(dev, kConfig, &config, 1) || (config & (kReserved | kStandby)))
        return Read::fail;
    if (!(config & kDataReady))
        return Read::wait;
    if (!read_register(dev, kTemperature, &temperature, 1))
        return Read::fail;
    as<Tc74Slot>(dev).value[0] = (temperature < 128 ? temperature : int(temperature) - 256) * 1000;
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver tc74_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(Tc74Slot), kSlots, attach, read, true};

// Constant lifecycle descriptor: no static constructor or linker discovery.
extern const SensorDriverHooks tc74_driver = i2c_sensor::hooks<tc74_frame>();
} // namespace newmota
