/*
  ccs811.cpp - Optional ScioSense CCS811 gas sensor driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file ccs811.cpp
 * @brief ScioSense (ams) CCS811 (0x5A/0x5B) on the I2C sensor frame.
 *
 * Name and fields follow Tasmota xsns_31_ccs811_v2.ino: eCO2 in ppm and TVOC in ppb in drive
 * mode 1 (a sample every second, interrupt off). The hardware ID (0x81) and version (0x1X)
 * registers identify the chip before any register is written, so an iAQ-Core or MLX90614 at 0x5A
 * sees only the register pointer of the ID read (one write-addressed transfer, as in Tasmota and
 * I2CScan); then Adafruit's begin() as Tasmota uses it: software reset, APP_START, application
 * mode without error, drive mode. Each poll reads the status: an error reads ERROR_ID (which alone
 * clears it) and fails, no data ready waits, data ready reads eCO2 and TVOC. Every poll without
 * data counts (no data ready, an error, boot mode after a power loss, a bus error); 30 in a row
 * restart the chip, as Tasmota's reset count does after about 30 s, so a chip stuck in boot mode
 * or erroring costs the restart (up to 0.2 s) once per 30 polls, not every poll. Tasmota reads
 * every 5 s; here every poll, as the chip measures every second. No environment data: Newmota has a
 * global temperature but no global humidity, and Tasmota writes both or neither. No commands
 * (Tasmota's Sensor31 HW, FWApp and Baseline). The chip stretches the clock for up to 100 ms, so it
 * uses its own transfers with a 150 ms deadline instead of the frame helpers' 25 ms.
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/log.h"
#include "newmota/platform/i2c.h"
#include "newmota/platform/platform.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver ccs811_frame;

namespace {
using namespace i2c_sensor;

struct CcsSlot {
    Slot head;
    std::int32_t value[2]; // eCO2, TVOC.
    std::uint8_t idle;     // Polls in a row without data.
};

static_assert(layout<CcsSlot>(2));

constexpr std::uint8_t kSlots = 2;
// kSlots CcsSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x5a, 0x5b};
constexpr Field kFields[]{
    {"eCO2", SensorQuantity::carbon_dioxide}, {"TVOC", SensorQuantity::volatile_organic_parts}};
constexpr Model kModels[]{{"CCS811", 3}};
constexpr std::uint32_t kDeadlineMs = 150;
constexpr std::uint8_t kRestartPolls = 30;

// Registers.
constexpr std::uint8_t kStatus = 0x00, kMeasMode = 0x01, kResult = 0x02, kHardwareId = 0x20,
                       kHardwareVersion = 0x21, kErrorId = 0xe0, kAppStart = 0xf4, kReset = 0xff;
// Status bits.
constexpr std::uint8_t kError = 0x01, kDataReady = 0x08, kAppValid = 0x10, kAppMode = 0x80;

bool transfer(const Slot& dev, const std::uint8_t* write, const std::size_t write_size,
    std::uint8_t* read, const std::size_t read_size) {
    return platform::i2c::transfer(dev.bus, dev.address, write, write_size, read, read_size,
               kDeadlineMs) == platform::i2c::Result::success;
}

bool get(const Slot& dev, const std::uint8_t reg, std::uint8_t* data, const std::size_t size) {
    return transfer(dev, &reg, 1, data, size);
}

/** @brief Software reset, APP_START once the status shows a valid application, then drive mode 1.
 * Tasmota (Adafruit) waits 100 ms after each step; the datasheet asks for 2 ms after a reset (70 ms
 * after a firmware download) and 1 ms after APP_START.
 */
bool start(const Slot& dev) {
    constexpr std::uint8_t reset[]{kReset, 0x11, 0xe5, 0x72, 0x8a};
    std::uint8_t status{};
    if (!transfer(dev, reset, sizeof reset, nullptr, 0))
        return false;
    platform::sleep_for_milliseconds(100);
    if (!get(dev, kStatus, &status, 1) || !(status & kAppValid) ||
        !transfer(dev, &kAppStart, 1, nullptr, 0))
        return false;
    platform::sleep_for_milliseconds(100);
    const std::uint8_t mode[]{kMeasMode, 0x10}; // Drive mode 1, interrupt off.
    return get(dev, kStatus, &status, 1) && (status & (kAppMode | kError)) == kAppMode &&
           transfer(dev, mode, sizeof mode, nullptr, 0);
}

bool attach(Slot& dev) {
    std::uint8_t id{}, version{};
    return get(dev, kHardwareId, &id, 1) && id == 0x81 && get(dev, kHardwareVersion, &version, 1) &&
           (version & 0xf0U) == 0x10U && start(dev);
}

Read read(Slot& dev, std::uint32_t) {
    auto& d = as<CcsSlot>(dev);
    std::uint8_t status{};
    auto result = Read::fail;
    if (get(dev, kStatus, &status, 1) && (status & kAppMode)) {
        if (status & kError) {
            std::uint8_t error{};
            if (get(dev, kErrorId, &error, 1)) // Reading ERROR_ID clears the error.
                AddLog(LogLevel::debug, "SNS: CCS811 at 0x%02x error 0x%02x", unsigned(dev.address),
                    unsigned(error));
        } else if (!(status & kDataReady)) {
            result = Read::wait;
        } else if (std::uint8_t data[4]; get(dev, kResult, data, sizeof data)) {
            // eCO2 and TVOC; reading them clears data ready.
            d.idle = 0;
            d.value[0] = std::int32_t(be16(data)) * 1000;     // ppm
            d.value[1] = std::int32_t(be16(data + 2)) * 1000; // ppb
            return Read::fresh;
        }
    }
    // No data: a bus error, boot mode (the chip lost power), an error or no data ready yet.
    if (++d.idle < kRestartPolls)
        return result;
    d.idle = 0;
    return start(dev) ? Read::wait : Read::fail;
}

} // namespace

constexpr i2c_sensor::Driver ccs811_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(CcsSlot), kSlots, attach, read, false};

extern const SensorDriverHooks ccs811_driver = i2c_sensor::hooks<ccs811_frame>();
} // namespace newmota
