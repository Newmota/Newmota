/*
  i2c_sensor.cpp - Shared frame for in-house I2C sensor drivers

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file i2c_sensor.cpp
 * @brief Scan, claim, naming, miss counting and visiting shared by in-house I2C sensor drivers.
 */
#include "drivers/sensors/i2c_sensor.h"
#include "drivers/i2c/i2c_device_claims.h"
#include "newmota/log.h"
#include "newmota/platform/i2c.h"
#include "newmota/platform/platform.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace newmota::i2c_sensor {
static_assert(platform::i2c::kBusCount <= 2, "Slot::bus holds one bit");

namespace {
Slot& slot(const Driver& driver, std::size_t index) {
    return *reinterpret_cast<Slot*>(
        reinterpret_cast<std::uint8_t*>(driver.slots) + index * driver.stride);
}

const std::int32_t* values(const Slot& dev) {
    return reinterpret_cast<const std::int32_t*>(
        reinterpret_cast<const std::uint8_t*>(&dev) + sizeof(Slot));
}

void clear(const Driver& driver, Slot& dev) {
    std::memset(static_cast<void*>(&dev), 0, driver.stride);
}

/** @brief Tasmota naming: NAME alone, else NAME-XX, plus -2 on the second bus. */
void name(const Driver& driver, const Slot& dev, char (&out)[kSensorNameCapacity]) {
    unsigned attached = 0;
    for (std::size_t i = 0; i < driver.capacity; ++i)
        attached += slot(driver, i).address != 0;
    const char* model = driver.models[dev.model].name;
    if (attached == 1 && !driver.always_suffix)
        std::snprintf(out, sizeof out, "%s", model);
    else
        std::snprintf(
            out, sizeof out, "%s-%02X%s", model, unsigned(dev.address), dev.bus ? "-2" : "");
}

bool done(platform::i2c::Result result) {
    return result == platform::i2c::Result::success;
}

void release(const Driver& driver, const std::uint8_t bus, const std::uint8_t address) {
    for (unsigned i = 0; i < driver.span; ++i)
        i2c_devices::release(bus, std::uint8_t(address + i));
}

/** @brief Claims all addresses of one device, or none. */
bool claim(const Driver& driver, const std::uint8_t bus, const std::uint8_t address) {
    for (unsigned i = 0; i < driver.span; ++i) {
        if (!i2c_devices::claim(bus, std::uint8_t(address + i))) {
            while (i--)
                i2c_devices::release(bus, std::uint8_t(address + i));
            return false;
        }
    }
    return true;
}
} // namespace

void reset(const Driver& driver) {
    for (std::size_t i = 0; i < driver.capacity; ++i) {
        auto& dev = slot(driver, i);
        if (dev.address)
            release(driver, dev.bus, dev.address);
        clear(driver, dev);
    }
}

void initialize(const Driver& driver) {
    std::size_t used = 0;
    for (std::uint8_t bus = 0; bus < platform::i2c::kBusCount; ++bus) {
        if (!platform::i2c::available(bus))
            continue;
        for (std::size_t a = 0; a < driver.address_count && used < driver.capacity; ++a) {
            const auto address = driver.addresses[a];
            if (!claim(driver, bus, address))
                continue; // Absent bus or owned by an earlier driver.
            auto& dev = slot(driver, used);
            dev.bus = bus & 1U;
            dev.address = address;
            if (!driver.attach(dev)) {
                release(driver, bus, address);
                clear(driver, dev);
                continue;
            }
            dev.fresh = 1;
            ++used;
            AddLog(LogLevel::info, "I2C: %s found at 0x%02x on bus%u",
                driver.models[dev.model].name, unsigned(address), bus + 1U);
        }
    }
}

void poll(const Driver& driver, const std::uint32_t now) {
    for (std::size_t i = 0; i < driver.capacity; ++i) {
        auto& dev = slot(driver, i);
        if (!dev.address)
            continue;
        if (dev.fresh) {
            dev.fresh = 0; // Warm-up: the first conversion may still be running.
            continue;
        }
        const auto result = driver.read(dev, now);
        if (result == Read::fresh || result == Read::partial) {
            if (result == Read::fresh)
                dev.valid = driver.models[dev.model].fields;
            dev.misses = 0;
            continue;
        }
        // A wait counts too, so a chip that never finishes its conversion cannot keep its last
        // values (and the global temperature) alive.
        if (dev.misses < kMaxMisses)
            ++dev.misses;
        if (dev.misses >= kMaxMisses)
            dev.valid = 0;
        if (result == Read::fail) {
            char sensor[kSensorNameCapacity];
            name(driver, dev, sensor);
            AddLog(LogLevel::debug, "SNS: %s missed %u", sensor, unsigned(dev.misses));
        }
    }
}

bool visit(const Driver& driver, const SensorReadingVisitor visitor, void* const context) {
    for (std::size_t i = 0; i < driver.capacity; ++i) {
        const auto& dev = slot(driver, i);
        if (!dev.address || !dev.valid)
            continue;
        char sensor[kSensorNameCapacity];
        name(driver, dev, sensor);
        const auto* value = values(dev);
        for (std::size_t f = 0; f < driver.field_count; ++f) {
            if (!((dev.valid >> f) & 1U))
                continue;
            SensorReading reading{
                sensor, driver.fields[f].name, driver.fields[f].quantity, value[f]};
            reading.decimals = driver.fields[f].decimals;
            reading.own_unit = driver.fields[f].own_unit;
            if (driver.members)
                reading.members = driver.members(dev, f);
            if (!visitor(context, reading))
                return false;
        }
    }
    return true;
}

bool write_bytes(const Slot& dev, const std::uint8_t* const data, const std::size_t size) {
    return done(platform::i2c::transfer(dev.bus, dev.address, data, size, nullptr, 0));
}

bool read_bytes(const Slot& dev, std::uint8_t* const data, const std::size_t size) {
    return done(platform::i2c::transfer(dev.bus, dev.address, nullptr, 0, data, size));
}

bool read_register(
    const Slot& dev, const std::uint8_t reg, std::uint8_t* const data, const std::size_t size) {
    return done(platform::i2c::transfer(dev.bus, dev.address, &reg, 1, data, size));
}

bool write_register(const Slot& dev, const std::uint8_t reg, const std::uint8_t value) {
    const std::uint8_t data[]{reg, value};
    return write_bytes(dev, data, sizeof data);
}

bool sensirion_command(const Slot& dev, const std::uint16_t command) {
    const std::uint8_t data[]{std::uint8_t(command >> 8), std::uint8_t(command)};
    return write_bytes(dev, data, sizeof data);
}

bool sensirion_read_words(const Slot& dev, std::uint16_t* const words, const std::size_t count,
    const std::uint32_t wait_ms) {
    std::uint8_t data[kMaxSensirionWords * 3];
    if (count == 0 || count > kMaxSensirionWords)
        return false;
    if (wait_ms)
        platform::delay_microseconds(std::min<std::uint32_t>(wait_ms, 50) * 1000U);
    return read_bytes(dev, data, count * 3) && sensirion_words(data, words, count);
}

bool sensirion_words(
    const std::uint8_t* data, std::uint16_t* const words, const std::size_t count) {
    for (std::size_t i = 0; i < count; ++i, data += 3) {
        if (crc8_sensirion(data, 2) != data[2])
            return false;
        words[i] = be16(data);
    }
    return true;
}

bool sensirion_node_start(const Slot& dev, const std::uint16_t read_command) {
    if (!sensirion_command(dev, 0x0021))
        return false;
    platform::sleep_for_milliseconds(50); // Start takes 50 ms before the next command.
    return sensirion_command(dev, read_command);
}

Read sensirion_node_read(Slot& dev, std::int32_t* const value, const std::uint16_t read_command,
    const NodeWord* const words, const std::size_t count, std::uint16_t fields,
    const unsigned dew_point) {
    std::uint16_t raw[kMaxSensirionWords];
    const bool ok = sensirion_read_words(dev, raw, count);
    (void)sensirion_command(dev, read_command); // A failed request shows as a failed read.
    if (!ok)
        return Read::fail;
    for (std::size_t n = 0; n < count; ++n) {
        const auto& word = words[n];
        if (raw[n] == (word.is_signed ? 0x7fffU : 0xffffU)) {
            fields &= std::uint16_t(~(1U << word.field));
            continue;
        }
        value[word.field] =
            (word.is_signed ? std::int32_t(std::int16_t(raw[n])) : std::int32_t(raw[n])) *
            word.scale;
    }
    const unsigned ambient = 3U << (dew_point - 2U); // Temperature and humidity.
    if ((fields & ambient) != ambient)
        fields &= std::uint16_t(~(1U << dew_point));
    if (!fields)
        return Read::wait;
    dev.valid = fields;
    return Read::partial;
}

std::uint8_t crc8_sensirion(
    const std::uint8_t* const data, const std::size_t size, const std::uint8_t init) {
    std::uint8_t crc = init;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = static_cast<std::uint8_t>(crc & 0x80 ? (crc << 1) ^ 0x31 : crc << 1);
    }
    return crc;
}
} // namespace newmota::i2c_sensor
