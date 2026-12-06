/*
  veml6070.cpp - Optional Vishay VEML6070 UV light driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file veml6070.cpp
 * @brief Vishay VEML6070 UV-A sensor (0x38 and 0x39) on the I2C sensor frame.
 *
 * Fields follow Tasmota xsns_11_veml6070.ino with USE_VEML6070_SHOW_RAW (on in Tasmota's
 * my_user_config.h): UvLevel (raw count), UvIndex with UvIndexText, and UvPower in W/m². The chip
 * answers on two addresses, the result's high byte on 0x39 and the command and low byte on 0x38;
 * the frame claims both, and both must answer before anything is written (an AHT1x at 0x38 alone
 * stays untouched; next to another chip at 0x39, such as an APDS9960 or TSL2561, it is taken, as in
 * Tasmota). It measures continuously with a 500 ms integration time (Rset 270 kΩ).
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/i2c.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver veml6070_frame;

namespace {
using namespace i2c_sensor;

struct VemlSlot {
    Slot head;
    std::int32_t value[3]; // UvLevel, UvIndex, UvPower.
};

static_assert(layout<VemlSlot>(3));

constexpr std::uint8_t kSlots = 2;
// kSlots VemlSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x38}; // With 0x39 (span 2).
constexpr Field kFields[]{{"UvLevel", SensorQuantity::count},
    {"UvIndex", SensorQuantity::uv_index, 2}, {"UvPower", SensorQuantity::irradiance}};
constexpr Model kModels[]{{"VEML6070", 7}};
// Integration time 4T (bits 3-2), reserved bit 1 set, shutdown bit 0 clear: measuring.
constexpr std::uint8_t kCommand = (3U << 2) | 0x02U;
// Tasmota's risk table for Rset 270 kΩ: index = level * 11 * 32.86270591 / 270000; at the
// fifteenth step (level 11203.6) and above the level is out of range (Tasmota: index 99, "it must
// be outerspace or sensor damaged").
constexpr unsigned kOutOfRange = 11204;

bool high_byte(const Slot& dev, std::uint8_t* const data, const std::size_t size) {
    return platform::i2c::transfer(dev.bus, std::uint8_t(dev.address + 1), nullptr, 0, data,
               size) == platform::i2c::Result::success;
}

bool attach(Slot& dev) {
    const std::uint8_t command = kCommand;
    return high_byte(dev, nullptr, 0) && write_bytes(dev, &command, 1);
}

Read read(Slot& dev, std::uint32_t) {
    std::uint8_t high{}, low{};
    if (!high_byte(dev, &high, 1) || !read_bytes(dev, &low, 1))
        return Read::fail;
    const unsigned level = (unsigned(high) << 8) | low;
    auto& d = as<VemlSlot>(dev);
    d.value[0] = std::int32_t(level) * 1000;
    if (level >= kOutOfRange) {
        // Tasmota reports index 99 and its power; here both are left out, the text says OoR.
        dev.valid = 1U;
        return Read::partial;
    }
    const auto index = std::int32_t(level * 361490U / 270000U);
    d.value[1] = index;
    d.value[2] = (index + 20) / 40; // 0.025 W/m² per index step (Tasmota, after Karel Vanicek).
    return Read::fresh;
}

/** @brief Tasmota's risk text after UvIndex, or OoR after UvLevel when the index is out of range;
 * Tasmota's ranges leave gaps (2.9 to 3.0 and so on) that read out of range, here each one runs up
 * to the next.
 */
const char* members(const Slot& dev, const std::size_t field) {
    if (!(dev.valid & 2U))
        return field == 0 ? "\"UvIndexText\":\"OoR\"" : nullptr;
    if (field != 1)
        return nullptr;
    const auto index = reinterpret_cast<const VemlSlot&>(dev).value[1];
    return index < 3000    ? "\"UvIndexText\":\"Low\""
           : index < 6000  ? "\"UvIndexText\":\"Mid\""
           : index < 8000  ? "\"UvIndexText\":\"High\""
           : index < 11000 ? "\"UvIndexText\":\"Danger\""
           : index < 13000 ? "\"UvIndexText\":\"BurnL1/2\""
                           : "\"UvIndexText\":\"BurnL3\""; // Below 15 here.
}

} // namespace

constexpr i2c_sensor::Driver veml6070_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(VemlSlot), kSlots, attach, read, false, 2, members};

extern const SensorDriverHooks veml6070_driver = i2c_sensor::hooks<veml6070_frame>();
} // namespace newmota
