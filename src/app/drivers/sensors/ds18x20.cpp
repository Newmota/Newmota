/*
  ds18x20.cpp - Shared 1-Wire temperature driver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file ds18x20.cpp
 * @brief Shared 1-Wire temperature driver.
 */
#include "drivers/sensors/sensor_service.h"
#include "core/hardware/hardware.h"
#include "gpio_ids.h"
#include "newmota/log.h"
#include "newmota/platform/gpio.h"
#include "newmota/platform/one_wire.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <new>

namespace newmota {
namespace {
using platform::OneWire;
using Rom = std::array<std::uint8_t, 8>;

enum Code : std::uint8_t { ds18s20 = 0x10, ds1822 = 0x22, ds18b20 = 0x28, max31850 = 0x3b };

struct Family {
    std::uint8_t code;
    const char* name;
};

constexpr Family families[]{
    {ds18s20, "DS18S20"}, {ds1822, "DS1822"}, {ds18b20, "DS18B20"}, {max31850, "MAX31850"}};
// Tasmota sorts the M1601 under this code, which really belongs to the DS2408.
constexpr Family m1601{ds18b20 + 1, "M1601"};

constexpr std::uint8_t kMaxMisses = 5;

struct Device {
    Rom rom{};
    std::uint8_t bus{};
    const Family* family{};
    std::uint8_t valid{}; ///< Misses left before the temperature expires.
    std::int32_t temperature{};
};

struct State {
    std::array<OneWire, 4> buses{};
    std::array<Device, 8> devices{};
    std::uint8_t bus_count{}, count{};
    Rom path{};
    std::uint8_t searching{}, branch{};
    std::uint8_t converting{}, next{};
    bool started_cycle{};
    std::uint32_t started{};
};

std::unique_ptr<State> state;

void write_byte(const OneWire& bus, std::uint8_t value) {
    for (unsigned i = 0; i < 8; ++i) {
        bus.bit(value & 1);
        value >>= 1;
    }
}

bool valid_crc(const std::uint8_t* bytes, unsigned size) {
    std::uint8_t crc = 0;
    while (size--) {
        crc ^= *bytes++;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0x8c : 0);
    }
    return crc == 0;
}

/** @brief Finds the next ROM: follows the previous one up to its last fork taken as zero, takes
 * the one there and zeros at the forks behind it. Bit positions are one-based.
 *
 * As in Tasmota, the search ends when no device answers a bit, and a lone answer overrides the
 * path, so a read error costs as little as possible. Once the answers are consistent, each ROM is
 * greater than the one before, in search order, and the search ends. Before that, a ROM can come
 * twice. The caller skips an invalid one. Family code 0 ends the bus, as in Tasmota: a missing or
 * weak pull-up reads every bit low and would step through all paths.
 */
bool search(const OneWire& bus, Rom& path, std::uint8_t& branch) {
    if (!bus.reset())
        return false;
    write_byte(bus, 0xf0);
    std::uint8_t next = 0;
    for (std::uint8_t i = 1; i <= 64; ++i) {
        const bool no_zero = bus.bit(true);
        const bool no_one = bus.bit(true);
        auto& byte = path[(i - 1U) / 8U];
        const auto mask = 1U << ((i - 1U) % 8U);
        if (no_zero && no_one)
            return false;
        bool one = no_zero;
        if (!no_zero && !no_one) {
            one = i == branch || (i < branch && (byte & mask));
            if (!one)
                next = i;
        }
        byte = static_cast<std::uint8_t>(one ? byte | mask : byte & ~mask);
        bus.bit(one);
    }
    branch = next;
    return path[0] != 0;
}

/** @brief Returns the family of a supported sensor. An M1601 has the DS18B20 family code and zero
 * in place of the ROM CRC.
 */
const Family* identify(const Rom& rom) {
    if (!valid_crc(rom.data(), 8))
        return rom[0] == ds18b20 && rom[7] == 0 ? &m1601 : nullptr;
    for (const auto& family : families)
        if (family.code == rom[0])
            return &family;
    return nullptr;
}

/** @brief Tasmota's order: family code, then serial number. */
bool precedes(const Device& a, const Device& b) {
    if (a.family != b.family)
        return a.family->code < b.family->code;
    for (unsigned i = 6; i > 0; --i)
        if (a.rom[i] != b.rom[i])
            return a.rom[i] < b.rom[i];
    return false;
}

/** @brief Tasmota naming: the model alone, else with the position as suffix. */
void name(const State& s, unsigned index, char (&out)[kSensorNameCapacity]) {
    const char* model = s.devices[index].family->name;
    if (s.count == 1)
        std::snprintf(out, sizeof out, "%s", model);
    else
        std::snprintf(out, sizeof out, "%s-%u", model, index + 1);
}

void discover(State& s) {
    const bool found = search(s.buses[s.searching], s.path, s.branch);
    const Device device{s.path, s.searching, found ? identify(s.path) : nullptr};
    const auto end = s.devices.begin() + s.count;
    const bool known = std::any_of(s.devices.begin(), end,
        [&](const Device& d) { return d.bus == device.bus && d.rom == device.rom; });
    if (device.family && !known) {
        auto pos = s.count++;
        while (pos && precedes(device, s.devices[pos - 1])) {
            s.devices[pos] = s.devices[pos - 1];
            --pos;
        }
        s.devices[pos] = device;
    }
    if (!found || !s.branch) {
        ++s.searching;
        s.branch = 0;
    }
    if (s.count == s.devices.size())
        s.searching = s.bus_count;
    if (s.searching == s.bus_count)
        AddLog(LogLevel::info, "DSB: %u sensors found", unsigned(s.count));
}

/** @brief Convert a verified scratchpad to signed milli-Celsius, preserving the
 * configured resolution and ignoring the undefined low bits at lower resolutions.
 */
bool decode(Device& device, const std::uint8_t* data) {
    int raw = static_cast<std::int16_t>(data[0] | (data[1] << 8));
    switch (device.family->code) {
    case ds18s20:
        if (!data[7] || data[6] > data[7])
            return false;
        device.temperature = (raw & ~1) * 500 - 250 + (data[7] - data[6]) * 1000 / data[7];
        return true;
    case m1601.code:
        device.temperature = 40000 + raw * 1000 / 256;
        return true;
    case max31850:
        if (raw & 1)
            return false;
        raw &= ~3;
        break;
    case ds1822:
    case ds18b20:
        raw &= ~(7 >> ((data[4] >> 5) & 3));
        break;
    }
    device.temperature = raw * 1000 / 16;
    return true;
}

bool read_temperature(const OneWire& bus, Device& device) {
    if (!bus.reset())
        return false;
    write_byte(bus, 0x55); // Match ROM
    for (auto byte : device.rom)
        write_byte(bus, byte);
    write_byte(bus, 0xbe); // Read Scratchpad
    std::uint8_t data[9]{};
    bool any = false;
    for (auto& byte : data) {
        for (unsigned bit = 0; bit < 8; ++bit)
            if (bus.bit(true))
                byte |= static_cast<std::uint8_t>(1U << bit);
        any |= byte != 0;
    }
    return any && valid_crc(data, 9) && decode(device, data);
}

void reset() {
    state.reset();
}

void initialize(std::uint32_t, const Hardware* hardware) {
    if (!hardware)
        return;
    using namespace generated::gpio;
    for (unsigned i = 0; i < 4; ++i) {
        OneWire bus{hardware->assigned_pin(static_cast<std::uint16_t>(kGpioDsb + i)),
            hardware->assigned_pin(static_cast<std::uint16_t>(kGpioDsbOut + i))};
        bool split = false; // An output whose pin is inactive still makes the input sense-only.
        for (unsigned j = 0; j < hardware->binding_count(); ++j)
            split = split || hardware->binding(j)->function == kGpioDsbOut + i;
        if (!bus.input.valid() || (split && !bus.output.valid()))
            continue;
        if (!split)
            bus.output = bus.input;
        if (!state)
            state.reset(new (std::nothrow) State{});
        if (!state) {
            AddLog(LogLevel::error, "DSB: allocation failed");
            return;
        }
        using platform::GpioResult;
        auto result = platform::gpio_configure_input(bus.input, platform::GpioPull::none);
        if (result == GpioResult::success && split)
            result = platform::gpio_configure_output(bus.output, true);
        // Preload the single-pin latch LOW. A split interface idles HIGH.
        if (result == GpioResult::success)
            result = platform::gpio_write(bus.output, split);
        if (result == GpioResult::success)
            state->buses[state->bus_count++] = bus;
        else
            AddLog(LogLevel::error, "DSB: bus %u on GPIO%u/%u failed (%u)", i + 1,
                unsigned(bus.input.value()), unsigned(bus.output.value()), unsigned(result));
    }
}

bool visit(SensorReadingVisitor visitor, void* context) {
    if (!state)
        return true;
    for (unsigned i = 0; i < state->count; ++i) {
        const auto& device = state->devices[i];
        if (!device.valid)
            continue;
        char sensor[kSensorNameCapacity];
        name(*state, i, sensor);
        const auto& r = device.rom;
        char id[20];
        std::snprintf(id, sizeof id, "\"Id\":\"%02X%02X%02X%02X%02X%02X\"", r[6], r[5], r[4], r[3],
            r[2], r[1]);
        if (!visitor(context, {sensor, "Temperature", SensorQuantity::temperature,
                                  device.temperature, false, id}))
            return false;
    }
    return true;
}
} // namespace

void ds18x20_tick(std::uint32_t now) {
    if (!state)
        return;
    auto& s = *state;
    if (s.searching < s.bus_count) {
        discover(s);
        return;
    }
    if (!s.count)
        return;
    if (s.started_cycle && s.next < s.count) {
        if (now - s.started < 750)
            return;
        const unsigned index = s.next++;
        auto& device = s.devices[index];
        if ((s.converting & (1U << device.bus)) && read_temperature(s.buses[device.bus], device)) {
            device.valid = kMaxMisses;
            return;
        }
        if (device.valid)
            --device.valid;
        char sensor[kSensorNameCapacity];
        name(s, index, sensor);
        AddLog(LogLevel::debug, "SNS: %s missed %u", sensor, unsigned(kMaxMisses - device.valid));
        return;
    }
    if (s.started_cycle && now - s.started < 2000)
        return;
    s.next = 0;
    s.converting = 0;
    for (unsigned i = 0; i < s.bus_count; ++i) {
        const auto& bus = s.buses[i];
        if (bus.reset()) {
            write_byte(bus, 0xcc); // Skip ROM
            write_byte(bus, 0x44); // Convert T
            s.converting |= static_cast<std::uint8_t>(1U << i);
        }
    }
    s.started = platform::monotonic_milliseconds();
    s.started_cycle = true;
}

extern const SensorDriverHooks ds18x20_driver{reset, initialize, [](std::uint32_t) {}, visit};
} // namespace newmota
