/*
  hih6.cpp - Optional Honeywell HIH6xxx temperature and humidity driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file hih6.cpp
 * @brief Honeywell HumidIcon HIH6130 and siblings (0x27) on the I2C sensor frame.
 *
 * Name and conversions follow Tasmota xsns_55_hih_series.ino (`HIH`). An empty write starts a
 * measurement of about 37 ms; each poll reads the one started a second earlier and starts the
 * next. The two status bits must show fresh data: stale data waits, command or diagnostic mode
 * fails. At attach a fresh measurement followed by stale data on a second fetch is the detection
 * (Tasmota accepts any answer).
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/platform.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver hih6_frame;

namespace {
using namespace i2c_sensor;

struct HihSlot {
    Slot head;
    std::int32_t value[3]; // Temperature, humidity; dew point is derived by the sensor service.
};

static_assert(layout<HihSlot>(3));

constexpr std::uint8_t kSlots = 2;
// kSlots HihSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x27};
constexpr Field kFields[]{{"Temperature", SensorQuantity::temperature},
    {"Humidity", SensorQuantity::humidity}, {"DewPoint", SensorQuantity::dew_point}};
constexpr Model kModels[]{{"HIH", 7}};

constexpr unsigned kFresh = 0, kStale = 1; // Status bits 7-6.

bool measure(const Slot& dev) {
    return write_bytes(dev, nullptr, 0);
}

bool attach(Slot& dev) {
    std::uint8_t data[4]{};
    if (!measure(dev))
        return false;
    platform::sleep_for_milliseconds(50); // Tasmota waits 40 ms.
    // Fresh data, then stale on a second fetch: a PCF8574 (0x27, LCD backpack) repeats its port.
    return read_bytes(dev, data, sizeof data) && unsigned(data[0] >> 6) == kFresh &&
           read_bytes(dev, data, 1) && unsigned(data[0] >> 6) == kStale && measure(dev);
}

Read read(Slot& dev, std::uint32_t) {
    std::uint8_t data[4]{};
    const bool ok = read_bytes(dev, data, sizeof data);
    (void)measure(dev); // A failed start shows as stale data one second later.
    if (!ok)
        return Read::fail;
    const auto status = unsigned(data[0] >> 6);
    if (status != kFresh)
        return status == kStale ? Read::wait : Read::fail;
    // 14 bits each: 100 * raw / (2^14 - 1) % and 165 * raw / 2^14 - 40 °C.
    const unsigned humidity = ((data[0] & 0x3fU) << 8) | data[1];
    const unsigned temperature = (unsigned(data[2]) << 6) | (data[3] >> 2);
    auto& d = as<HihSlot>(dev);
    d.value[0] = std::int32_t(temperature * 20625U / 2048U) - 40000;
    d.value[1] = std::int32_t(humidity * 100000U / 16383U);
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver hih6_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(HihSlot), kSlots, attach, read, false};

extern const SensorDriverHooks hih6_driver = i2c_sensor::hooks<hih6_frame>();
} // namespace newmota
