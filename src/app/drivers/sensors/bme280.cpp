/*
  bme280.cpp - Optional BME280, BMP280 and BMP180 register driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file bme280.cpp
 * @brief Optional BME280, BMP280 and BMP085/BMP180 register driver on the shared I2C sensor
 * frame. One driver for the Bosch family, as Tasmota's xsns_09_bmp (USE_BMP).
 */

#include "drivers/sensors/i2c_sensor.h"
#include "newmota/log.h"
#include "newmota/platform/platform.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver bme280_frame;

namespace {
using namespace i2c_sensor;

// Independently implemented from Bosch BST-BME280-DS001 and BST-BMP180-DS000, integer
// compensation equations. No vendor driver source is linked. Trimming values are read per device.
struct Trimming {
    std::uint16_t t1, p1;
    std::int16_t t2, t3, p[8], h2, h4, h5;
    std::uint8_t h1, h3;
    std::int8_t h6;
};

/** @brief BMP085/BMP180 calibration EEPROM 0xAA-0xBF in register order: AC1-AC6 (AC4-AC6
 * unsigned), B1, B2, MB (unused), MC, MD.
 */
enum : std::uint8_t { kAc1, kAc2, kAc3, kAc4, kAc5, kAc6, kB1, kB2, kMb, kMc, kMd };

struct BoschSlot {
    Slot head;
    std::int32_t value[3]; // Temperature, pressure, humidity.

    union {
        Trimming trim;
        std::int16_t cal[11];
    };
};

static_assert(layout<BoschSlot>(3));

constexpr std::uint8_t kSlots = 4;
// kSlots BoschSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x76, 0x77};
constexpr Field kFields[]{{"Temperature", SensorQuantity::temperature},
    {"Pressure", SensorQuantity::pressure}, {"Humidity", SensorQuantity::humidity}};

enum : std::uint8_t { kBme280, kBmp280, kBmp180 };

constexpr Model kModels[]{{"BME280", 7}, {"BMP280", 3}, {"BMP180", 3}};
constexpr std::uint8_t kCtrlMeas = 0x27; // Normal mode, temperature and pressure x1.
// BMP180: pressure at oversampling 3 (8 samples, 25.5 ms) as Tasmota; ctrl_meas keeps this
// command (the SCO bit clears once the conversion is done).
constexpr std::uint8_t kBmp180Oss = 3, kBmp180Pressure = 0x34 | kBmp180Oss << 6;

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

/** @brief Reads the BMP085/BMP180 calibration (Tasmota rejects 0 and 0xFFFF in any word) and
 * starts the first pressure conversion.
 */
bool attach_bmp180(Slot& dev) {
    auto& cal = as<BoschSlot>(dev).cal;
    std::uint8_t data[22];
    if (!read_register(dev, 0xaa, data, sizeof data))
        return false;
    for (unsigned n = 0; n < 11; ++n) {
        const auto word = be16(data + n * 2);
        if (word == 0 || word == 0xffff)
            return false;
        cal[n] = static_cast<std::int16_t>(word); // AC4-AC6 are read back as unsigned.
    }
    return write_register(dev, 0xf4, kBmp180Pressure);
}

/** @brief Reads the pressure conversion started one poll earlier, converts the temperature inline
 * and starts the next pressure conversion, so no poll waits 25.5 ms for pressure.
 */
Read read_bmp180(Slot& dev) {
    auto& d = as<BoschSlot>(dev);
    const auto* c = d.cal;
    const std::int32_t ac1 = c[kAc1], ac2 = c[kAc2], ac3 = c[kAc3], b1 = c[kB1], b2 = c[kB2];
    const std::uint32_t ac4 = std::uint16_t(c[kAc4]);
    const std::int32_t ac5 = std::uint16_t(c[kAc5]), ac6 = std::uint16_t(c[kAc6]);
    std::uint8_t control{}, data[3]{};
    // ctrl_meas still holds the pressure command unless the chip reset or the start failed; the
    // SCO bit is ignored, as the BMP085 does not document it.
    if (!read_register(dev, 0xf4, &control, 1) || (control | 0x20) != kBmp180Pressure ||
        !read_register(dev, 0xf6, data, 3)) {
        (void)write_register(dev, 0xf4, kBmp180Pressure);
        return Read::fail;
    }
    const auto up = std::int32_t(
        ((unsigned(data[0]) << 16) | (unsigned(data[1]) << 8) | data[2]) >> (8 - kBmp180Oss));
    if (!write_register(dev, 0xf4, 0x2e))
        return Read::fail;
    platform::delay_microseconds(5000); // At most 4.5 ms; Tasmota waits 5 ms too.
    const bool ok = read_register(dev, 0xf6, data, 2);
    (void)write_register(dev, 0xf4, kBmp180Pressure); // A failed start shows one poll later.
    if (!ok)
        return Read::fail;
    // Datasheet integer compensation: temperature in 0.1 °C, pressure in Pa. Right shifts of
    // negative values are arithmetic, as the datasheet's reference code assumes.
    const std::int32_t x1 = ((std::int32_t(be16(data)) - ac6) * ac5) >> 15;
    if (x1 + c[kMd] == 0)
        return Read::fail;
    const std::int32_t b5 = x1 + c[kMc] * 2048 / (x1 + c[kMd]);
    const std::int32_t temperature = (b5 + 8) >> 4;
    if (temperature < -400 || temperature > 850) // Also bounds the pressure terms below.
        return Read::fail;
    const std::int32_t b6 = b5 - 4000, b6_squared = (b6 * b6) >> 12;
    std::int32_t x3 = ((b2 * b6_squared) >> 11) + ((ac2 * b6) >> 11);
    const std::int32_t b3 = ((ac1 * 4 + x3) * (1 << kBmp180Oss) + 2) >> 2;
    x3 = (((ac3 * b6) >> 13) + ((b1 * b6_squared) >> 16) + 2) >> 2;
    const std::uint32_t b4 = (ac4 * std::uint32_t(x3 + 32768)) >> 15;
    const std::uint32_t b7 = std::uint32_t(up - b3) * (50000U >> kBmp180Oss);
    if (b4 == 0)
        return Read::fail;
    std::int32_t p = std::int32_t(b7 < 0x80000000U ? b7 * 2 / b4 : b7 / b4 * 2);
    if (p < 25000 || p > 120000) // Keeps the correction below within 32 bits.
        return Read::fail;
    p += ((((p >> 8) * (p >> 8) * 3038) >> 16) + ((-7357 * p) >> 16) + 3791) >> 4;
    if (p < 30000 || p > 110000)
        return Read::fail;
    d.value[0] = temperature * 100;
    d.value[1] = p * 10; // Pa -> milli-hPa.
    return Read::fresh;
}

/** @brief Identifies BME280 (0x60), BMP280 (0x58) or BMP085/BMP180 (0x55), reads the trimming and
 * starts measuring.
 */
bool attach(Slot& dev) {
    auto& t = as<BoschSlot>(dev).trim;
    std::uint8_t chip{}, status{}, calibration[26]{};
    if (!read_register(dev, 0xd0, &chip, 1))
        return false;
    if (chip == 0x55) {
        dev.model = kBmp180;
        return attach_bmp180(dev);
    }
    if (chip != 0x60 && chip != 0x58)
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
    if (dev.model == kBmp180)
        return read_bmp180(dev);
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
    std::size(kFields), &slots, sizeof(BoschSlot), kSlots, attach, read, false};

extern const SensorDriverHooks bme280_driver = i2c_sensor::hooks<bme280_frame>();
} // namespace newmota
