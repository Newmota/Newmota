/*
  sht3x.cpp - Optional Sensirion SHT3x, SHTC3 and SHT4x driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file sht3x.cpp
 * @brief Sensirion SHT3x (0x44/0x45), SHTC3 (0x70) and SHT4x (0x44-0x46) on the I2C sensor frame.
 *
 * Commands and names follow Tasmota xsns_14_sht3x.ino; the chip is identified by a
 * CRC-checked measurement, SHT3X before SHT4X on a shared address. Polls read the conversion
 * started one second earlier and start the next one, so no poll waits for a conversion.
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/platform.h"
#include <algorithm>
#include <initializer_list>

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver sht3x_frame;

namespace {
using namespace i2c_sensor;

struct ShtSlot {
    Slot head;
    std::int32_t value[3]; // Temperature, humidity; dew point is derived by the sensor service.
};

static_assert(layout<ShtSlot>(3));

constexpr std::uint8_t kSlots = 4;
// kSlots ShtSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x44, 0x45, 0x46, 0x70};
constexpr Field kFields[]{{"Temperature", SensorQuantity::temperature},
    {"Humidity", SensorQuantity::humidity}, {"DewPoint", SensorQuantity::dew_point}};

enum : std::uint8_t { kSht3x, kShtc3, kSht4x };

constexpr Model kModels[]{{"SHT3X", 7}, {"SHTC3", 7}, {"SHT4X", 7}};
constexpr std::uint32_t kIdentifyWaitMs = 30; // Tasmota: verified with a logic analyzer.

/** @brief Starts one single-shot conversion, temperature first. */
bool start(const Slot& dev) {
    switch (dev.model) {
    case kSht3x:
        return sensirion_command(dev, 0x2c06); // High repeatability, clock stretching.
    case kShtc3:
        if (!sensirion_command(dev, 0x3517)) // Wake up.
            return false;
        platform::delay_microseconds(240);     // Maximum wake-up time.
        return sensirion_command(dev, 0x7866); // Normal mode, no clock stretching.
    default: {
        const std::uint8_t command = 0xfd; // High precision.
        return write_bytes(dev, &command, 1);
    }
    }
}

bool supports(const std::uint8_t model, const std::uint8_t address) {
    return model == kShtc3 ? address == 0x70
                           : address != 0x70 && (model == kSht4x || address != 0x46);
}

bool attach(Slot& dev) {
    std::uint16_t words[2];
    for (const std::uint8_t model : {kSht3x, kShtc3, kSht4x}) {
        if (!supports(model, dev.address))
            continue;
        dev.model = model & 3;
        if (start(dev) && sensirion_read_words(dev, words, 2, kIdentifyWaitMs))
            return start(dev); // The first poll reads this conversion.
    }
    return false;
}

Read read(Slot& dev, std::uint32_t) {
    std::uint16_t words[2];
    const bool ok = sensirion_read_words(dev, words, 2);
    (void)start(dev); // A failed start shows as a failed read one second later.
    if (!ok)
        return Read::fail;
    auto& d = as<ShtSlot>(dev);
    d.value[0] = sensirion_temperature(words[0]);
    // SHT4x: -6 + 125 * raw / (2^16 - 1) %.
    const auto humidity = dev.model == kSht4x ? std::int32_t(words[1] * 25000U / 13107U) - 6000
                                              : sensirion_humidity(words[1]);
    d.value[1] = std::clamp<std::int32_t>(humidity, 0, 100000); // SHT4x datasheet: crop to 0-100.
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver sht3x_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(ShtSlot), kSlots, attach, read, false};

extern const SensorDriverHooks sht3x_driver = i2c_sensor::hooks<sht3x_frame>();
} // namespace newmota
