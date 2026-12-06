/*
  sen6x.cpp - Optional Sensirion SEN6x environmental sensor node driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file sen6x.cpp
 * @brief Sensirion SEN62, SEN63C, SEN65, SEN66, SEN68 and SEN69C (0x6B) on the I2C sensor frame.
 *
 * Names and fields follow Tasmota xsns_119_sen6x.ino: the model name, PM1, PM2.5, PM4 and PM10,
 * then CarbonDioxide, Formaldehyde, NOx and VOC index where the model has them, temperature,
 * humidity and dew point. The product name selects the model and its read command; the fields
 * follow Sensirion's product table (SEN68 has VOC and NOx, no CO2). Reading works as for the
 * SEN5x: each poll reads the values requested one poll earlier. Unknown values are left out.
 */
#include "drivers/sensors/i2c_sensor.h"
#include "newmota/platform/platform.h"

namespace newmota {
// External and uniquely named, so the hooks generated from it are unique to this driver.
extern const i2c_sensor::Driver sen6x_frame;

namespace {
using namespace i2c_sensor;

struct SenSlot {
    Slot head;
    std::int32_t value[11]; // PM1-PM10, CO2, HCHO, NOx, VOC, temperature, humidity; dew point.
};

static_assert(layout<SenSlot>(11));

constexpr std::uint8_t kSlots = 2;
// kSlots SenSlot entries on the heap while a device is attached.
Slot* slots{};
constexpr std::uint8_t kAddresses[]{0x6b};
constexpr Field kFields[]{{"PM1", SensorQuantity::particulate_tenths},
    {"PM2.5", SensorQuantity::particulate_tenths}, {"PM4", SensorQuantity::particulate_tenths},
    {"PM10", SensorQuantity::particulate_tenths}, {"CarbonDioxide", SensorQuantity::carbon_dioxide},
    {"Formaldehyde", SensorQuantity::volatile_organic_parts},
    {"NOx", SensorQuantity::air_quality_index}, {"VOC", SensorQuantity::air_quality_index},
    {"Temperature", SensorQuantity::temperature}, {"Humidity", SensorQuantity::humidity},
    {"DewPoint", SensorQuantity::dew_point}};
// All have particulates, temperature and humidity; CO2 (SCD4x or STCC4), VOC/NOx (SGP41) and
// formaldehyde (SFA40) depend on the model.
constexpr Model kModels[]{{"SEN62", 0x70f}, {"SEN63C", 0x71f}, {"SEN65", 0x7cf}, {"SEN66", 0x7df},
    {"SEN68", 0x7ef}, {"SEN69C", 0x7ff}};

// Words as the measured values return them: PM in 0.1 µg/m³, humidity in 0.01 %, temperature in
// 0.005 °C, indices in 0.1, formaldehyde in 0.1 ppb, CO2 in ppm (signed from the STCC4).
constexpr NodeWord kPm1{0, false, 100}, kPm25{1, false, 100}, kPm4{2, false, 100},
    kPm10{3, false, 100}, kHumidity{9, true, 10}, kTemperature{8, true, 5}, kVoc{7, true, 100},
    kNox{6, true, 100}, kHcho{5, false, 100}, kCo2{4, false, 1000}, kCo2Stcc4{4, true, 1000};

struct Variant {
    std::uint16_t name;    ///< Product name characters 5 and 6 ("2\0" for SEN62, "3C" for SEN63C).
    std::uint16_t command; ///< Its read measured values command.
    std::uint8_t count;
    NodeWord words[kMaxSensirionWords];
};

// In kModels order, as Sensirion's SEN6x Arduino driver used by Tasmota.
constexpr Variant kVariants[]{
    {0x3200, 0x04a3, 6, {kPm1, kPm25, kPm4, kPm10, kHumidity, kTemperature}},
    {0x3343, 0x0471, 7, {kPm1, kPm25, kPm4, kPm10, kHumidity, kTemperature, kCo2Stcc4}},
    {0x3500, 0x0446, 8, {kPm1, kPm25, kPm4, kPm10, kHumidity, kTemperature, kVoc, kNox}},
    {0x3600, 0x0300, 9, {kPm1, kPm25, kPm4, kPm10, kHumidity, kTemperature, kVoc, kNox, kCo2}},
    {0x3800, 0x0467, 9, {kPm1, kPm25, kPm4, kPm10, kHumidity, kTemperature, kVoc, kNox, kHcho}},
    {0x3943, 0x04b5, 10,
        {kPm1, kPm25, kPm4, kPm10, kHumidity, kTemperature, kVoc, kNox, kHcho, kCo2Stcc4}}};

static_assert(std::size(kVariants) == std::size(kModels));

/** @brief Resets the sensor (stopping a measurement left running), reads the CRC-checked product
 * name, starts measuring and requests the first values. A found SEN6x adds 1.3 s to startup.
 */
bool attach(Slot& dev) {
    std::uint16_t name[4];
    // As Tasmota, a reset that is not acknowledged is sent once more.
    if (!sensirion_command(dev, 0xd304) && !sensirion_command(dev, 0xd304))
        return false;
    platform::sleep_for_milliseconds(1200); // Sensirion's driver waits 1.2 s after a reset.
    // "SEN6" and one or two more characters with the terminator; the rest is not read.
    if (!sensirion_command(dev, 0xd014) || !sensirion_read_words(dev, name, 4, 20) ||
        name[0] != 0x5345 || name[1] != 0x4e36 || ((name[2] & 0xff) && (name[3] >> 8)))
        return false;
    for (std::uint8_t model = 0; model < std::size(kVariants); ++model) {
        if (kVariants[model].name == name[2]) {
            dev.model = model & 7U;
            return sensirion_node_start(dev, kVariants[model].command);
        }
    }
    return false;
}

Read read(Slot& dev, std::uint32_t) {
    const auto& variant = kVariants[dev.model];
    return sensirion_node_read(dev, as<SenSlot>(dev).value, variant.command, variant.words,
        variant.count, kModels[dev.model].fields, 10);
}

} // namespace

constexpr i2c_sensor::Driver sen6x_frame{kAddresses, std::size(kAddresses), kModels, kFields,
    std::size(kFields), &slots, sizeof(SenSlot), kSlots, attach, read, false};

extern const SensorDriverHooks sen6x_driver = i2c_sensor::hooks<sen6x_frame>();
} // namespace newmota
