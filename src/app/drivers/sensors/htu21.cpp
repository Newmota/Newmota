/*
  htu21.cpp - Optional HTU21 and Si70xx temperature and humidity driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file htu21.cpp
 * @brief HTU21 and Silicon Labs Si7013/Si7020/Si7021 (0x40) on the I2C sensor frame.
 *
 * Commands, names and the humidity temperature coefficient follow Tasmota xsns_08_htu21.ino;
 * the chip is identified by its CRC-checked electronic ID. Conversions run without clock
 * stretching: each poll reads the conversion started one second earlier and starts the next,
 * temperature and humidity in turn, so a full reading takes two polls as in Tasmota.
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/platform.h"
#include <algorithm>

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver htu21_frame;

namespace {
using namespace i2c_sensor;

struct HtuSlot {
    Slot head;
    std::int32_t value[3];     // Temperature, humidity; dew point is derived by the sensor service.
    std::uint16_t temperature; // Raw temperature of the pair being read.
    std::uint8_t humidity;     // The running conversion is humidity.
};

static_assert(layout<HtuSlot>(3));

constexpr std::uint8_t kSlots = 2;
// kSlots HtuSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x40};
constexpr Field kFields[]{{"Temperature", SensorQuantity::temperature},
    {"Humidity", SensorQuantity::humidity}, {"DewPoint", SensorQuantity::dew_point}};

enum : std::uint8_t { kHtu21, kSi7013, kSi7020, kSi7021, kOther };

constexpr Model kModels[]{{"HTU21", 7}, {"SI7013", 7}, {"SI7020", 7}, {"SI7021", 7}, {"T/RH?", 7}};
constexpr std::uint8_t kMeasureTemperature = 0xf3, kMeasureHumidity = 0xf5; // No hold master.

bool send(const Slot& dev, const std::uint8_t command) {
    return write_bytes(dev, &command, 1);
}

/** @brief Resets the chip, reads its ID, clears heater and resolution bits (14-bit
 * temperature, 12-bit humidity) and starts a temperature conversion.
 */
bool attach(Slot& dev) {
    std::uint8_t id[3]{}, user{};
    if (!send(dev, 0xfe))
        return false;
    platform::sleep_for_milliseconds(15); // Soft reset takes at most 15 ms.
    if (!sensirion_command(dev, 0xfcc9) || !read_bytes(dev, id, sizeof id) || !id[0] ||
        crc8_sensirion(id, 2, 0) != id[2])
        return false;
    switch (id[0]) {
    case 0x32:
        dev.model = kHtu21;
        break;
    case 0x0d:
        dev.model = kSi7013;
        break;
    case 0x14:
        dev.model = kSi7020;
        break;
    case 0x15:
        dev.model = kSi7021;
        break;
    default:
        dev.model = kOther;
    }
    as<HtuSlot>(dev).humidity = 0;
    return read_register(dev, 0xe7, &user, 1) && write_register(dev, 0xe6, user & 0x7a) &&
           send(dev, kMeasureTemperature);
}

Read read(Slot& dev, std::uint32_t) {
    auto& d = as<HtuSlot>(dev);
    std::uint8_t data[3]{};
    const bool ok = read_bytes(dev, data, sizeof data) && crc8_sensirion(data, 2, 0) == data[2];
    const bool humidity = d.humidity;
    d.humidity = ok && !humidity; // After a failure, start over with the temperature.
    (void)send(dev, d.humidity ? kMeasureHumidity : kMeasureTemperature);
    if (!ok)
        return Read::fail;
    const unsigned raw = be16(data) & 0xfffcU; // The two low bits are status.
    if (!humidity) {
        d.temperature = std::uint16_t(raw);
        return Read::wait; // The humidity of this pair follows on the next poll.
    }
    // -46.85 + 175.72 * raw / 2^16 °C and -6 + 125 * raw / 2^16 %, reduced to stay in 32 bits.
    const auto temperature = std::int32_t((d.temperature * 21965U) >> 13) - 46850;
    auto relative = std::int32_t((raw * 15625U) >> 13) - 6000;
    // Tasmota applies the HTU21 coefficient (-0.15 %/°C from 25 °C) between 0 and 80 °C.
    if (temperature > 0 && temperature < 80000)
        relative += (temperature - 25000) * 3 / 20;
    d.value[0] = temperature;
    d.value[1] = std::clamp<std::int32_t>(relative, 0, 100000);
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver htu21_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(HtuSlot), kSlots, attach, read, false};

extern const SensorDriverHooks htu21_driver = i2c_sensor::hooks<htu21_frame>();
} // namespace newmota
