/*
  iaq.cpp - Optional ams iAQ-Core air quality driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file iaq.cpp
 * @brief ams (ScioSense) iAQ-Core C/P (0x5A) on the I2C sensor frame.
 *
 * Name and JSON follow Tasmota xsns_66_iAQ.ino: "IAQ" with eCO2 in ppm, TVOC in ppb and the
 * sensor Resistance in ohms. The module is read only: each read returns nine bytes (prediction,
 * status, resistance whose first byte is always 0, TVOC), and the datasheet warns against
 * addressing it with the write bit, so this driver never writes. One write-addressed transfer
 * reaches it once at boot all the same: CCS811 attach, which claims 0x5A first, writes its
 * hardware ID register pointer there; Tasmota (I2cSetDevice, Adafruit begin) and I2CScan do the
 * same, and nothing identifies a CCS811 without it. Tasmota notes that an MLX90614 also uses 0x5A.
 * The module has no ID; a read counts when it has one of the four documented status values (OK,
 * BUSY, RUNIN, ERROR), the zero resistance byte and, when OK, values at or above the floor of the
 * sensing range (450 ppm, 125 ppb; values above the range are reported). The datasheet gives no
 * values for BUSY (a read during an update) or RUNIN, so attach accepts those on the status and
 * zero byte alone, and another chip at 0x5A (a CCS811 that failed its own attach) can pass. Read
 * applies the same check, so such a chip holds the address but never reports values. Only OK data
 * is shown, as in Tasmota: BUSY and the five-minute warm-up (RUNIN) wait, ERROR fails. The
 * datasheet describes BUSY as a read colliding with an update (re-read), not as the state between
 * the 11 s samples of the pulsed P variant. Resistance reaches 2^24 - 1 ohms, beyond a
 * milli-unit reading, so it is a JSON member after TVOC: in StatusSNS, MQTT and the Home page as
 * Tasmota's JSON, without a Home Assistant entity or history.
 */
#include "drivers/sensors/i2c_sensor.h"
#include <cstdio>

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver iaq_frame;

namespace {
using namespace i2c_sensor;

struct IaqSlot {
    Slot head;
    std::int32_t value[2];    // eCO2, TVOC.
    std::uint32_t resistance; // Ohms.
};

static_assert(layout<IaqSlot>(2));

constexpr std::uint8_t kSlots = 2;
// kSlots IaqSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x5a};
constexpr Field kFields[]{
    {"eCO2", SensorQuantity::carbon_dioxide}, {"TVOC", SensorQuantity::volatile_organic_parts}};
constexpr Model kModels[]{{"IAQ", 3}};
constexpr std::uint8_t kOk = 0x00, kBusy = 0x01, kRunIn = 0x10, kError = 0x80;

/** @brief Reads the nine bytes; false on a bus error, an undocumented status, a non-zero first
 * resistance byte or OK values below the sensing range.
 */
bool fetch(const Slot& dev, std::uint8_t (&data)[9]) {
    if (!read_bytes(dev, data, sizeof data) || data[3] != 0)
        return false;
    const auto status = data[2];
    if (status == kOk)
        return be16(data) >= 450 && be16(data + 7) >= 125;
    return status == kBusy || status == kRunIn || status == kError;
}

bool attach(Slot& dev) {
    std::uint8_t data[9]{};
    return fetch(dev, data);
}

Read read(Slot& dev, std::uint32_t) {
    std::uint8_t data[9]{};
    if (!fetch(dev, data) || data[2] == kError)
        return Read::fail;
    if (data[2] != kOk)
        return Read::wait;
    auto& d = as<IaqSlot>(dev);
    d.value[0] = std::int32_t(be16(data)) * 1000;     // ppm
    d.value[1] = std::int32_t(be16(data + 7)) * 1000; // ppb
    d.resistance = (std::uint32_t(data[4]) << 16) | (unsigned(data[5]) << 8) | data[6];
    return Read::fresh;
}

/** @brief Tasmota's Resistance after TVOC; the text is valid during the visitor call. One shared
 * buffer needs no lock: every visit (StatusSNS and MQTT telemetry, the web API, Home Assistant
 * discovery, sensor history) runs on the application task, as the web exchanges are handed to it.
 */
const char* members(const Slot& dev, const std::size_t field) {
    static char text[sizeof "\"Resistance\":16777215"];
    if (field != 1)
        return nullptr;
    std::snprintf(text, sizeof text, "\"Resistance\":%lu",
        static_cast<unsigned long>(reinterpret_cast<const IaqSlot&>(dev).resistance));
    return text;
}

} // namespace

constexpr i2c_sensor::Driver iaq_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(IaqSlot), kSlots, attach, read, false, 1, members};

extern const SensorDriverHooks iaq_driver = i2c_sensor::hooks<iaq_frame>();
} // namespace newmota
