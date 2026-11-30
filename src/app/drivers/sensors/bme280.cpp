/*
  bme280.cpp - Optional BME280 and BMP280 register driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file bme280.cpp
 * @brief Optional BME280 and BMP280 register driver on the shared I2C sensor frame.
 */

#include "drivers/sensors/i2c_sensor.h"
#include "newmota/log.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver bme280_frame;

namespace {
using namespace i2c_sensor;

// Independently implemented from Bosch BST-BME280-DS001, integer compensation equations.
// No vendor driver source is linked. Trimming values are read per device.
struct Trimming {
    std::uint16_t t1{}, p1{};
    std::int16_t t2{}, t3{}, p[8]{}, h2{}, h4{}, h5{};
    std::uint8_t h1{}, h3{};
    std::int8_t h6{};
};

struct BoschSlot {
    Slot head;
    std::int32_t value[3]; // Temperature, pressure, humidity.
    Trimming trim;
};

static_assert(layout<BoschSlot>(3));

BoschSlot slots[4]{};
constexpr std::uint8_t kAddresses[]{0x76, 0x77};
constexpr Field kFields[]{{"Temperature", SensorQuantity::temperature},
    {"Pressure", SensorQuantity::pressure}, {"Humidity", SensorQuantity::humidity}};

enum : std::uint8_t { kBme280, kBmp280 };

constexpr Model kModels[]{{"BME280", 7}, {"BMP280", 3}};
constexpr std::uint8_t kCtrlMeas = 0x27; // Normal mode, temperature and pressure x1.

std::int16_t signed12(unsigned value) {
    return static_cast<std::int16_t>(value < 2048 ? int(value) : int(value) - 4096);
}

bool configure(const Slot& dev) {
    if (dev.model == kBme280 && !write_register(dev, 0xf2, 1))
        return false; // Humidity x1 before ctrl_meas latches it.
    // Sleep before config, 1000 ms standby, filter off, normal mode x1/x1.
    return write_register(dev, 0xf4, 0) && write_register(dev, 0xf5, 0xa0) &&
           write_register(dev, 0xf4, kCtrlMeas);
}

/** @brief Identifies BME280 (0x60) or BMP280 (0x58), reads the trimming and starts normal mode. */
bool attach(Slot& dev) {
    auto& t = as<BoschSlot>(dev).trim;
    std::uint8_t chip{}, status{}, calibration[26]{};
    if (!read_register(dev, 0xd0, &chip, 1) || (chip != 0x60 && chip != 0x58))
        return false;
    dev.model = chip == 0x60 ? kBme280 : kBmp280;
    if (!read_register(dev, 0xf3, &status, 1) || (status & 9) ||
        !read_register(dev, 0x88, calibration, dev.model == kBme280 ? 26 : 24))
        return false;
    t.t1 = le16(calibration);
    t.t2 = le16_signed(calibration + 2);
    t.t3 = le16_signed(calibration + 4);
    t.p1 = le16(calibration + 6);
    for (unsigned n = 0; n < 8; ++n)
        t.p[n] = le16_signed(calibration + 8 + n * 2);
    if (t.t1 == 0 || t.t1 == 0xffff || t.p1 == 0 || t.p1 == 0xffff)
        return false;
    if (dev.model == kBme280) {
        t.h1 = calibration[25];
        std::uint8_t h[7]{};
        if (!read_register(dev, 0xe1, h, sizeof h))
            return false;
        t.h2 = le16_signed(h);
        t.h3 = h[2];
        t.h4 = signed12((unsigned(h[3]) << 4) | (h[4] & 15));
        t.h5 = signed12((unsigned(h[5]) << 4) | (h[4] >> 4));
        t.h6 = static_cast<std::int8_t>(h[6] < 128 ? int(h[6]) : int(h[6]) - 256);
    }
    return configure(dev);
}

Read read(Slot& dev, std::uint32_t) {
    auto& d = as<BoschSlot>(dev);
    const auto& t = d.trim;
    std::uint8_t status[2]{}, data[8]{}; // status, ctrl_meas
    if (!read_register(dev, 0xf3, status, sizeof status))
        return Read::fail;
    if (status[1] != kCtrlMeas) {
        // A supply glitch resets the chip to sleep mode; the trimming values survive.
        AddLog(LogLevel::info, "BMP: %s-%02X lost config (ctrl_meas %02X), re-init",
            kModels[dev.model].name, dev.address, status[1]);
        (void)configure(dev);
        return Read::fail;
    }
    if (status[0] & 9)
        return Read::wait; // Measuring or copying trimming data.
    if (!read_register(dev, 0xf7, data, dev.model == kBme280 ? 8 : 6))
        return Read::fail;
    const unsigned raw_p = (unsigned(data[0]) << 12) | (unsigned(data[1]) << 4) | (data[2] >> 4);
    const unsigned raw_t = (unsigned(data[3]) << 12) | (unsigned(data[4]) << 4) | (data[5] >> 4);
    const unsigned raw_h = (unsigned(data[6]) << 8) | data[7];
    if (raw_t == 0x80000 || raw_p == 0x80000)
        return Read::fail;
    // Bosch integer compensation; signed right shifts are arithmetic, as Bosch requires.
    const auto adc_t = std::int32_t(raw_t), adc_p = std::int32_t(raw_p);
    const auto t1 = std::int32_t(t.t1), delta = (adc_t >> 4) - t1;
    const std::int32_t fine =
        ((((adc_t >> 3) - t1 * 2) * t.t2) >> 11) + ((((delta * delta) >> 12) * t.t3) >> 14);
    const std::int32_t temperature = (fine * 5 + 128) >> 8; // 0.01 °C
    // 64-bit pressure as in Tasmota; Bosch's 32-bit variant resolves only 1 Pa and drifts
    // several Pa from the floating-point formula.
    std::int64_t a = std::int64_t(fine) - 128000;
    std::int64_t b = a * a * t.p[4] + a * t.p[3] * 131072 + std::int64_t(t.p[2]) * (1LL << 35);
    a = ((a * a * t.p[1]) >> 8) + a * t.p[0] * 4096;
    a = ((1LL << 47) + a) * t.p1 >> 33;
    if (a == 0)
        return Read::fail;
    std::int64_t pressure = (std::int64_t(1048576 - adc_p) * (1LL << 31) - b) * 3125 / a;
    a = (std::int64_t(t.p[7]) * (pressure >> 13) * (pressure >> 13)) >> 25;
    b = (std::int64_t(t.p[6]) * pressure) >> 19;
    pressure = ((pressure + a + b) >> 8) + std::int64_t(t.p[5]) * 16; // Q24.8 Pa
    if (temperature < -4000 || temperature > 8500 || pressure < 30000 * 256 ||
        pressure > 110000 * 256)
        return Read::fail;
    d.value[0] = temperature * 10;
    d.value[1] = std::int32_t((pressure * 10 + 128) >> 8); // Pa -> milli-hPa.
    if (dev.model == kBmp280)
        return Read::fresh;
    if (raw_h == 0x8000) {
        dev.valid = kModels[kBmp280].fields; // Humidity skipped: T and P stay fresh.
        return Read::partial;
    }
    std::int32_t h = fine - 76800;
    h = ((((std::int32_t(raw_h) << 14) - t.h4 * 1048576 - t.h5 * h) + 16384) >> 15) *
        (((((((h * t.h6) >> 10) * (((h * t.h3) >> 11) + 32768)) >> 10) + 2097152) * t.h2 + 8192) >>
            14);
    h -= ((((h >> 15) * (h >> 15)) >> 7) * t.h1) >> 4;
    h = h < 0 ? 0 : h > 419430400 ? 419430400 : h;
    d.value[2] = (h >> 12) * 125 / 128; // Q22.10 % -> milli-%.
    return Read::fresh;
}

} // namespace

constexpr i2c_sensor::Driver bme280_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots[0].head, sizeof(BoschSlot), std::size(slots), attach, read, false};

extern const SensorDriverHooks bme280_driver = i2c_sensor::hooks<bme280_frame>();
} // namespace newmota
