/*
  spi_device.h - one device on a shared hardware SPI bus

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file spi_device.h
 * @brief A device with its own chip select on an SPI bus that displays, SD cards and Ethernet share.
 *
 * ESP-IDF attaches the device to the host of `esp-idf/spi_host.h`; the other families use
 * `spi_controller.h`. The caller owns the chip select pin: it claims it, drives it high before the
 * first transfer and keeps it for the life of the device. Calls belong to the application task and
 * return after the last bit left the wire.
 */
#pragma once

#include "newmota/platform/gpio.h"

#include <cstddef>
#include <cstdint>

namespace newmota::platform::spi_device {

/** @brief Wiring and framing of one device; @ref bus is zero-based (Tasmota's SPI bus 1 is 0). */
struct Config final {
    std::uint8_t bus{};
    int clock{-1}, mosi{-1}, miso{-1}; ///< SDK pins, or -1.
    PinId cs{};
    std::uint32_t hz{};   ///< Upper clock; the nearest rate that does not exceed it is used.
    std::uint8_t mode{};  ///< SPI mode 0 to 3.
    bool lsb_first{};
    PinId ready{};        ///< Input to wait for after CS goes low; invalid for none.
    bool ready_high{};    ///< Level that means ready.
    std::uint32_t ready_timeout_us{};
};

/** @brief One part of a transfer. Null @ref tx sends zeros, null @ref rx discards the reply; both
 * may be the same buffer. */
struct Segment final {
    const std::uint8_t* tx{};
    std::uint8_t* rx{};
    std::size_t size{};
};

enum class Result : std::uint8_t {
    success,
    unsupported,      /**< The chip has no such bus, or the pins do not reach it. */
    unsupported_rate, /**< The clock divider does not reach down to this rate. */
    busy,             /**< The bus is in use with other pins or by one exclusive user. */
    no_memory,
    timeout, /**< The device did not become ready; nothing was clocked. */
    failed,
};

/** @brief Reports whether @ref Config::ready may be the MISO pin of the bus. */
[[nodiscard]] bool miso_readable();

/** @brief An open device; the definition belongs to the adapter. */
struct Device;

/** @brief Joins the bus without touching the chip select. @p device stays null on failure. */
[[nodiscard]] Result open(const Config& config, Device*& device);

/** @brief Leaves the bus and clears @p device; the last device releases the bus pins. */
void close(Device*& device);

/** @brief Clocks all segments under one chip select, after the optional wait for ready. */
[[nodiscard]] Result transfer(Device& device, const Segment* segments, std::size_t count);

} // namespace newmota::platform::spi_device
