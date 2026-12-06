/*
  aht1x.cpp - Optional ASAIR AHT1x, AHT2x and AHT3x driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file aht1x.cpp
 * @brief ASAIR AHT10/AHT15 (0x38/0x39) and AHT20/AHT30 (0x38) on the I2C sensor frame.
 *
 * Commands and names follow Tasmota xsns_63_aht1x.ino, which picks the model at build time.
 * Here the attach measurement tells them apart: AHT2x and AHT3x append a CRC and load their
 * calibration with 0xBE, AHT1x has no CRC and uses 0xE1. AHT30 speaks the AHT20 protocol and
 * cannot be told apart, so it reports as AHT2X. Polls read the conversion started one second
 * earlier (at most 80 ms) and start the next one.
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/platform.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver aht1x_frame;

namespace {
using namespace i2c_sensor;

struct AhtSlot {
    Slot head;
    std::int32_t value[3]; // Temperature, humidity; dew point is derived by the sensor service.
    std::uint8_t started;  // A conversion was started and not read yet.
};

static_assert(layout<AhtSlot>(3));

constexpr std::uint8_t kSlots = 2;
// kSlots AhtSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x38, 0x39};
constexpr Field kFields[]{{"Temperature", SensorQuantity::temperature},
    {"Humidity", SensorQuantity::humidity}, {"DewPoint", SensorQuantity::dew_point}};

enum : std::uint8_t { kAht1x, kAht2x };

constexpr Model kModels[]{{"AHT1X", 7}, {"AHT2X", 7}};
constexpr std::uint8_t kBusy = 0x80, kCalibrated = 0x08;
constexpr std::uint8_t kMeasure[]{0xac, 0x33, 0x00};

/** @brief Starts a conversion. AHT2x must show busy right after it (as Tasmota checks), or the
 * next read would return the previous result again.
 */
void start(Slot& dev) {
    std::uint8_t status{};
    as<AhtSlot>(dev).started =
        write_bytes(dev, kMeasure, sizeof kMeasure) &&
        (dev.model == kAht1x || (read_bytes(dev, &status, 1) && (status & kBusy)));
}

/** @brief Resets the chip, identifies it by a CRC-checked measurement, loads the calibration if
 * the status lacks it and starts the first conversion.
 */
bool attach(Slot& dev) {
    const std::uint8_t reset = 0xba;
    std::uint8_t data[7]{};
    if (!write_bytes(dev, &reset, 1))
        return false;
    platform::sleep_for_milliseconds(20); // Soft reset takes at most 20 ms.
    if (!write_bytes(dev, kMeasure, sizeof kMeasure))
        return false;
    platform::sleep_for_milliseconds(80); // Conversion: over 75 ms in the datasheet.
    if (!read_bytes(dev, data, sizeof data) || (data[0] & kBusy))
        return false;
    // Only AHT1x answers at 0x39.
    dev.model = dev.address == 0x38 && crc8_sensirion(data, 6) == data[6] ? kAht2x : kAht1x;
    if (!(data[0] & kCalibrated)) {
        const std::uint8_t init[]{std::uint8_t(dev.model == kAht1x ? 0xe1 : 0xbe), 0x08, 0x00};
        if (!write_bytes(dev, init, sizeof init))
            return false;
        platform::sleep_for_milliseconds(20);
        if (!read_bytes(dev, data, 1) || !(data[0] & kCalibrated))
            return false;
    }
    start(dev);
    return as<AhtSlot>(dev).started;
}

Read read(Slot& dev, std::uint32_t) {
    std::uint8_t data[7]{};
    const bool ok = as<AhtSlot>(dev).started && read_bytes(dev, data, dev.model == kAht1x ? 6 : 7);
    if (ok && (data[0] & kBusy))
        return Read::wait; // Still converting: read it on the next poll.
    start(dev);            // A failed start shows as a failed read one second later.
    if (!ok || (dev.model == kAht2x && crc8_sensirion(data, 6) != data[6]))
        return Read::fail;
    const unsigned humidity = (unsigned(data[1]) << 12) | (unsigned(data[2]) << 4) | (data[3] >> 4);
    const unsigned temperature = ((data[3] & 15U) << 16) | (unsigned(data[4]) << 8) | data[5];
    if (!humidity)
        return Read::fail; // Tasmota: no humidity means a failed conversion.
    // 20-bit raw values: 200 * raw / 2^20 - 50 °C and 100 * raw / 2^20 %, within 32 bits.
    auto& d = as<AhtSlot>(dev);
    d.value[0] = std::int32_t(temperature * 3125U / 16384U) - 50000;
    d.value[1] = std::int32_t(humidity * 3125U / 32768U);
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver aht1x_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(AhtSlot), kSlots, attach, read, false};

extern const SensorDriverHooks aht1x_driver = i2c_sensor::hooks<aht1x_frame>();
} // namespace newmota
