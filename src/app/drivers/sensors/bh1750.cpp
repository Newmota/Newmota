/*
  bh1750.cpp - Optional BH1750 illuminance driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file bh1750.cpp
 * @brief BH1750 in continuous high-resolution mode on the shared I2C sensor frame.
 */
#include "drivers/sensors/i2c_sensor.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver bh1750_frame;

namespace {
using namespace i2c_sensor;

struct Bh1750Slot {
    Slot head;
    std::int32_t value[1];
};

static_assert(layout<Bh1750Slot>(1));

constexpr std::uint8_t kSlots = 4;
// kSlots Bh1750Slot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x23, 0x5c};
constexpr Field kFields[]{{"Illuminance", SensorQuantity::illuminance}};
constexpr Model kModels[]{{"BH1750", 1}};

/** @brief Starts continuous measurements; the chip has no ID, so an ACK is the detection. */
bool attach(Slot& dev) {
    const std::uint8_t command = 0x10; // Continuous high resolution, default MTreg 69.
    return write_bytes(dev, &command, 1);
}

/** @brief Reads the latest conversion; at most 180 ms old after the warm-up poll. */
Read read(Slot& dev, std::uint32_t) {
    std::uint8_t data[2]{};
    if (!read_bytes(dev, data, sizeof data))
        return Read::fail;
    as<Bh1750Slot>(dev).value[0] = std::int32_t(be16(data) * 10000U / 12U);
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver bh1750_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(Bh1750Slot), kSlots, attach, read, false};

// Constant lifecycle descriptor: no static constructor or linker discovery.
extern const SensorDriverHooks bh1750_driver = i2c_sensor::hooks<bh1750_frame>();
} // namespace newmota
