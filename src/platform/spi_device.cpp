/*
  spi_device.cpp - shared-bus SPI devices on Bouffalo, AmebaD, Pico and BK7258

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file spi_device.cpp
 * @brief spi_device.h over the shared SPI controller owner.
 */
#include "newmota/platform/spi_controller.h"
#include "newmota/platform/spi_device_frame.h"

#include <algorithm>
#include <array>
#include <new>

namespace newmota::platform::spi_device {

struct Device final {
    Config config{};
    spi_controller::Format format{};
    spi_controller::Lease lease{};
};

namespace {

[[nodiscard]] Result native(const spi_controller::Result value) {
    switch (value) {
    case spi_controller::Result::success:
        return Result::success;
    case spi_controller::Result::unsupported:
        return Result::unsupported;
    case spi_controller::Result::busy:
    case spi_controller::Result::conflict:
        return Result::busy;
    case spi_controller::Result::timeout:
    case spi_controller::Result::failed:
        break;
    }
    return Result::failed;
}

[[nodiscard]] constexpr std::uint8_t reversed(std::uint8_t value) {
    value = static_cast<std::uint8_t>((value & 0x55U) << 1U | (value >> 1U & 0x55U));
    value = static_cast<std::uint8_t>((value & 0x33U) << 2U | (value >> 2U & 0x33U));
    return static_cast<std::uint8_t>(value << 4U | value >> 4U);
}

[[nodiscard]] Result clock_segment(Device& device, const Segment& segment) {
    const auto exchange = [&](const std::uint8_t* tx, std::uint8_t* rx, std::size_t size) {
        return native(spi_controller::exchange(device.lease, device.format, tx, rx, size));
    };
    const bool lsb_first = device.config.lsb_first;
    if (segment.tx != nullptr && !lsb_first)
        return exchange(segment.tx, segment.rx, segment.size);
    // The controllers send the highest bit first, and 0xff without data.
    std::array<std::uint8_t, 64> chunk{};
    for (std::size_t done = 0; done < segment.size;) {
        const auto size = std::min(segment.size - done, chunk.size());
        for (std::size_t index = 0; index < size; ++index)
            chunk[index] = segment.tx != nullptr ? reversed(segment.tx[done + index]) : 0U;
        auto* const rx = segment.rx != nullptr ? segment.rx + done : nullptr;
        const auto result = exchange(chunk.data(), rx, size);
        if (result != Result::success)
            return result;
        if (rx != nullptr && lsb_first)
            std::transform(rx, rx + size, rx, reversed);
        done += size;
    }
    return Result::success;
}

} // namespace

bool miso_readable() {
    return spi_controller::miso_readable();
}

Result open(const Config& config, Device*& device) {
    device = nullptr;
    const spi_controller::Wiring wiring{config.bus, config.clock, config.mosi, config.miso};
    // Every controller has the rate that an SD card starts with.
    if (spi_controller::preflight(wiring, {400000U, 0U, 8U}) != spi_controller::Result::success)
        return Result::unsupported;
    const spi_controller::Format format{
        std::min(config.hz, spi_controller::maximum_hz(config.bus)), config.mode, 8U};
    if (spi_controller::preflight(wiring, format) != spi_controller::Result::success)
        return Result::unsupported_rate;
    auto* const opened = new (std::nothrow) Device{config, format, {}};
    if (opened == nullptr)
        return Result::no_memory;
    const auto acquired = native(spi_controller::acquire(wiring, opened->lease));
    if (acquired != Result::success) {
        delete opened;
        return acquired;
    }
    device = opened;
    return Result::success;
}

void close(Device*& device) {
    if (device == nullptr)
        return;
    (void)spi_controller::release(device->lease);
    delete device;
    device = nullptr;
}

Result transfer(Device& device, const Segment* const segments, const std::size_t count) {
    const auto prepared = native(spi_controller::prepare(device.lease, device.format));
    if (prepared != Result::success)
        return prepared;
    return detail::run_frame(device.config, segments, count,
        [&](const Segment& segment) { return clock_segment(device, segment); });
}

} // namespace newmota::platform::spi_device
