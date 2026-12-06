/*
  dht12.cpp - Optional DHT12 I2C temperature and humidity driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file dht12.cpp
 * @brief Aosong DHT12 (0x5C) on the I2C sensor frame.
 *
 * Name and values follow Tasmota xsns_58_dht12.ino: one reading every two seconds, the register
 * pointer set at least 50 ms before the five data bytes are read. Here the pointer is set on one
 * poll and the bytes read on the next. Unlike Tasmota the checksum and the tenths digits are
 * checked, which also serves as the detection. BH1750 claims 0x5C first, as in Tasmota.
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/platform.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver dht12_frame;

namespace {
using namespace i2c_sensor;

struct DhtSlot {
    Slot head;
    std::int32_t value[3]; // Temperature, humidity; dew point is derived by the sensor service.
    std::uint8_t pointed;  // The register pointer is set: the next poll reads.
    std::uint8_t held;     // The last read succeeded.
};

static_assert(layout<DhtSlot>(3));

constexpr std::uint8_t kSlots = 2;
// kSlots DhtSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x5c};
constexpr Field kFields[]{{"Temperature", SensorQuantity::temperature},
    {"Humidity", SensorQuantity::humidity}, {"DewPoint", SensorQuantity::dew_point}};
constexpr Model kModels[]{{"DHT12", 7}};

bool point(const Slot& dev) {
    const std::uint8_t reg = 0;
    return write_bytes(dev, &reg, 1);
}

/** @brief Reads humidity, its tenths, temperature, its tenths with the sign in bit 7, and the
 * sum of those four bytes.
 */
bool fetch(const Slot& dev, std::uint8_t (&data)[5]) {
    return read_bytes(dev, data, sizeof data) &&
           std::uint8_t(data[0] + data[1] + data[2] + data[3]) == data[4] && data[0] <= 100 &&
           data[1] <= 9 && (data[3] & 0x7fU) <= 9;
}

bool attach(Slot& dev) {
    std::uint8_t data[5]{};
    if (!point(dev))
        return false;
    platform::sleep_for_milliseconds(50);
    // All zeros would pass the checksum and are not a reading.
    return fetch(dev, data) && (data[0] | data[1] | data[2] | data[3]) != 0;
}

Read read(Slot& dev, std::uint32_t) {
    auto& d = as<DhtSlot>(dev);
    if (!d.pointed) {
        d.pointed = point(dev);
        if (!d.pointed)
            return Read::fail;
        // Between the two-second readings the values stay current.
        return d.held ? Read::partial : Read::wait;
    }
    d.pointed = 0;
    std::uint8_t data[5]{};
    d.held = fetch(dev, data);
    if (!d.held)
        return Read::fail;
    const auto temperature = std::int32_t(data[2]) * 1000 + std::int32_t(data[3] & 0x7fU) * 100;
    d.value[0] = data[3] & 0x80U ? -temperature : temperature;
    d.value[1] = std::int32_t(data[0]) * 1000 + std::int32_t(data[1]) * 100;
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver dht12_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(DhtSlot), kSlots, attach, read, false};

extern const SensorDriverHooks dht12_driver = i2c_sensor::hooks<dht12_frame>();
} // namespace newmota
