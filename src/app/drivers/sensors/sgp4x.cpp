/*
  sgp4x.cpp - Optional Sensirion SGP40 and SGP41 VOC and NOx index driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file sgp4x.cpp
 * @brief Sensirion SGP40 and SGP41 (0x59) on the I2C sensor frame.
 *
 * Follows Tasmota xsns_109_sgp4x.ino: the CRC-checked serial number and feature set tell the
 * chips apart (0x3240 is an SGP40, any other value an SGP41, as Sensirion confirmed to Tasmota),
 * the self test must pass, and the device is named by its chip with `VOC_Raw`, `NOX_Raw`
 * (SGP41), `TVOC` (the VOC index) and `NOx` (the NOx index, SGP41). Sensirion's gas index
 * algorithm (gas_index.h) turns the raw signals into the indices; it takes one sample per
 * second, the frame's poll. The algorithm counts samples, not time: late or failed polls stretch
 * its blackout, gating and learning periods, as in Tasmota. Each poll reads the result of the
 * command sent one poll earlier and sends the next, so no poll waits for the 30 ms (SGP40) or
 * 50 ms (SGP41) measurement. An SGP41 first conditions its NOx pixel for 9 to 10 s, as
 * Sensirion's example. Without a global humidity the commands carry Sensirion's defaults of
 * 50 %RH and 25 °C (no compensation). The indices stay out for the algorithm's first 46 samples
 * (initial blackout), where Tasmota shows its 0. One slot: Tasmota serves one SGP4x and the
 * chip has one address, so only a second bus could hold another; the first one found is used.
 */
#include "drivers/sensors/gas_index.h"
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/platform.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver sgp4x_frame;

namespace {
using namespace i2c_sensor;

struct SgpSlot {
    Slot head;
    std::int32_t value[4]; // VOC_Raw, NOX_Raw, VOC index, NOx index.
    gas_index::State voc;
    gas_index::State nox;
    std::uint32_t conditioned; // Time of the SGP41's first conditioning command, milliseconds.
    bool conditioning;         // The last command sent was a conditioning.
};

static_assert(layout<SgpSlot>(4));

constexpr std::uint8_t kSlots = 1;
// kSlots SgpSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x59};
// Raw signals are ticks without a unit; the indices are Sensirion's VOC and NOx index.
constexpr Field kFields[]{{"VOC_Raw", SensorQuantity::other}, {"NOX_Raw", SensorQuantity::other},
    {"TVOC", SensorQuantity::air_quality_index, 0, true}, // Not the dashboard's TVOC µg/m³.
    {"NOx", SensorQuantity::air_quality_index}};
constexpr std::uint8_t kSgp40 = 0;
constexpr std::uint8_t kSgp41 = 1;
constexpr Model kModels[]{{"SGP40", 0x5}, {"SGP41", 0xf}};
/** @brief Conditioning time after which the next poll measures. Polls a second apart end it 9 to
 * 10 s after the first conditioning command, within Sensirion's 10 s, which it must not exceed;
 * a late poll measures at once, but a loop stalled for longer still extends it.
 */
constexpr std::uint32_t kConditioningMs = 9000;

/** @brief Sends a command with Sensirion's default humidity (50 %RH, 0x8000) and temperature
 * (25 °C, 0x6666), each followed by its CRC.
 */
bool command(const Slot& dev, const std::uint16_t code) {
    const std::uint8_t data[]{
        std::uint8_t(code >> 8), std::uint8_t(code), 0x80, 0x00, 0xa2, 0x66, 0x66, 0x93};
    return write_bytes(dev, data, sizeof data);
}

/** @brief Starts the next conditioning (0x2612) or measurement: SGP41 measure_raw_signals
 * (0x2619), SGP40 measure_raw (0x260F).
 */
bool request(const Slot& dev, const SgpSlot& d) {
    if (d.conditioning)
        return command(dev, 0x2612);
    return command(dev, dev.model == kSgp41 ? 0x2619 : 0x260f);
}

/** @brief Reads the CRC-checked serial number and feature set, runs the self test (320 ms; a
 * found SGP4x adds a third of a second to startup) and starts conditioning or measuring.
 */
bool attach(Slot& dev) {
    std::uint16_t words[3];
    if (!sensirion_command(dev, 0x3682) || !sensirion_read_words(dev, words, 3, 1) ||
        !sensirion_command(dev, 0x202f) || !sensirion_read_words(dev, words, 1, 1))
        return false;
    dev.model = words[0] == 0x3240 ? kSgp40 : kSgp41;
    if (!sensirion_command(dev, 0x280e))
        return false;
    platform::sleep_for_milliseconds(330); // 320 ms; a sleep may end one 10 ms tick early.
    if (!sensirion_read_words(dev, words, 1) || words[0] != 0xd400)
        return false;
    auto& d = as<SgpSlot>(dev);
    gas_index::reset(d.voc);
    gas_index::reset(d.nox);
    d.conditioning = dev.model == kSgp41;
    d.conditioned = platform::monotonic_milliseconds();
    return request(dev, d);
}

Read read(Slot& dev, const std::uint32_t now) {
    auto& d = as<SgpSlot>(dev);
    const bool conditioning = d.conditioning;
    // Conditioning and the SGP40 return SRAW_VOC; an SGP41 measurement adds SRAW_NOX.
    const bool nox = !conditioning && dev.model == kSgp41;
    std::uint16_t raw[2];
    const bool ok = sensirion_read_words(dev, raw, nox ? 2 : 1);
    if (conditioning && now - d.conditioned >= kConditioningMs)
        d.conditioning = false;
    (void)request(dev, d); // A failed request shows as a failed read.
    if (!ok)
        return Read::fail;
    if (conditioning)
        return Read::wait; // Its SRAW_VOC is not used, as in Sensirion's example.
    std::uint16_t valid = 1U << 0;
    d.value[0] = std::int32_t(raw[0]) * 1000;
    // Index 0 is the algorithm's initial blackout, not a reading.
    if (const auto index = gas_index::process(d.voc, gas_index::Kind::voc, raw[0])) {
        d.value[2] = index * 1000;
        valid |= 1U << 2;
    }
    if (nox) {
        d.value[1] = std::int32_t(raw[1]) * 1000;
        valid |= 1U << 1;
        if (const auto index = gas_index::process(d.nox, gas_index::Kind::nox, raw[1])) {
            d.value[3] = index * 1000;
            valid |= 1U << 3;
        }
    }
    dev.valid = valid;
    return Read::partial;
}

} // namespace

constexpr i2c_sensor::Driver sgp4x_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(SgpSlot), kSlots, attach, read, false};

extern const SensorDriverHooks sgp4x_driver = i2c_sensor::hooks<sgp4x_frame>();
} // namespace newmota
