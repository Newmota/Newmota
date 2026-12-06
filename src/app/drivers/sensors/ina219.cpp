/*
  ina219.cpp - Optional INA219 and ISL28022 voltage and current driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file ina219.cpp
 * @brief TI INA219 and Renesas ISL28022 (0x40, 0x41, 0x44, 0x45) on the I2C sensor frame.
 *
 * Configuration, model check and values follow Tasmota xsns_13_ina219.ino with its default
 * 0.1 Ω shunt (Sensor13 mode 0): Voltage on the supply side (bus plus shunt voltage), Current
 * from the shunt voltage and Power as their product. These are sensor values, not an energy
 * meter. Neither chip has an ID: the configuration register must hold its power-on value (or this
 * driver's configuration) before it is written, and read back as written.
 */
#include "drivers/sensors/i2c_sensor.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver ina219_frame;

namespace {
using namespace i2c_sensor;

struct InaSlot {
    Slot head;
    std::int32_t value[3]; // Voltage, current, power.
};

static_assert(layout<InaSlot>(3));

constexpr std::uint8_t kSlots = 4;
// kSlots InaSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x40, 0x41, 0x44, 0x45};
constexpr Field kFields[]{{"Voltage", SensorQuantity::voltage},
    {"Current", SensorQuantity::current}, {"Power", SensorQuantity::power}};

enum : std::uint8_t { kIna219, kIsl28022 };

constexpr Model kModels[]{{"INA219", 7}, {"ISL28022", 7}};
// 60 V bus range on the ISL28022 (32 V on the INA219), shunt range 320 mV, 16 samples averaged
// for bus and shunt, both measured continuously.
constexpr std::uint16_t kConfig = 0x7e67;
constexpr std::uint16_t kConfigUsed = 0xbfff; // Bit 14 is unused on the INA219.
// Power-on configuration (TI SBOS448G table 2; Renesas FN8386 rev 8.02 table 2).
constexpr std::uint16_t kIna219Reset = 0x399f, kIsl28022Reset = 0x799f;
constexpr std::int64_t kShuntMilliohm = 100; // Tasmota INA219_SHUNT_RESISTOR.
constexpr std::uint8_t kRegConfig = 0x00, kRegShunt = 0x01, kRegBus = 0x02, kRegStatus = 0x08;

bool read16(const Slot& dev, const std::uint8_t reg, std::uint16_t& value) {
    std::uint8_t data[2]{};
    if (!read_register(dev, reg, data, sizeof data))
        return false;
    value = be16(data);
    return true;
}

std::int32_t divide(const std::int64_t value, const std::int64_t divisor) {
    return std::int32_t(
        value < 0 ? -((-value + divisor / 2) / divisor) : (value + divisor / 2) / divisor);
}

bool configured(const std::uint16_t value) {
    return (value & kConfigUsed) == (kConfig & kConfigUsed);
}

/** @brief Writes the configuration and reads it back. Only a chip whose register 0 holds a
 * power-on value or this configuration (warm restart) is written: a PCA9685 at 0x40 would take
 * 0x7E as MODE1 (sleep, external clock). As Tasmota, an ISL28022 is told apart by reading 0 from
 * its interrupt status register.
 */
bool attach(Slot& dev) {
    const std::uint8_t config[]{kRegConfig, std::uint8_t(kConfig >> 8), std::uint8_t(kConfig)};
    std::uint16_t value{};
    if (!read16(dev, kRegConfig, value) ||
        (value != kIna219Reset && value != kIsl28022Reset && !configured(value)) ||
        !write_bytes(dev, config, sizeof config) || !read16(dev, kRegConfig, value) ||
        !configured(value))
        return false;
    dev.model = read16(dev, kRegStatus, value) && value == 0 ? kIsl28022 : kIna219;
    return true;
}

Read read(Slot& dev, std::uint32_t) {
    std::uint16_t bus{}, shunt{};
    if (!read16(dev, kRegBus, bus) || !read16(dev, kRegShunt, shunt))
        return Read::fail;
    // Shunt voltage in 10 µV steps; bus voltage in 4 mV steps above bit 3 (INA219) or bit 2
    // (ISL28022), here in 10 µV too.
    const std::int64_t drop = std::int16_t(shunt);
    const std::int64_t supply =
        std::int64_t(bus >> (dev.model == kIsl28022 ? 2U : 3U)) * 400 + drop;
    auto& d = as<InaSlot>(dev);
    d.value[0] = divide(supply, 100);                           // mV
    d.value[1] = divide(drop * 10, kShuntMilliohm);             // mA
    d.value[2] = divide(supply * drop, kShuntMilliohm * 10000); // mW
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver ina219_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(InaSlot), kSlots, attach, read, false};

extern const SensorDriverHooks ina219_driver = i2c_sensor::hooks<ina219_frame>();
} // namespace newmota
