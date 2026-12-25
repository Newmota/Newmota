/*
  spi_device_frame.h - chip select and ready handling of one SPI transfer

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file spi_device_frame.h
 * @brief The part of a transfer that both adapters of spi_device.h share.
 */
#pragma once

#include "newmota/platform/platform.h"
#include "newmota/platform/spi_device.h"

namespace newmota::platform::spi_device::detail {

/** @brief Waits for the ready level; the time counts from the falling chip select. */
[[nodiscard]] inline Result wait_ready(const Config& config) {
    const auto start = monotonic_microseconds();
    while (true) {
        bool high{};
        if (gpio_read(config.ready, high) != GpioResult::success)
            return Result::failed;
        if (high == config.ready_high)
            return Result::success;
        if (monotonic_microseconds() - start >= config.ready_timeout_us)
            return Result::timeout;
    }
}

/**
 * @brief Runs @p clock for each segment between the edges of the chip select.
 * The caller has reserved the bus and set the idle level of the clock.
 */
template <typename Clock>
[[nodiscard]] Result run_frame(
    const Config& config, const Segment* const segments, const std::size_t count, Clock clock) {
    auto result =
        gpio_write(config.cs, false) == GpioResult::success ? Result::success : Result::failed;
    if (result == Result::success && config.ready.valid())
        result = wait_ready(config);
    for (std::size_t index = 0; result == Result::success && index < count; ++index)
        result = clock(segments[index]);
    if (gpio_write(config.cs, true) != GpioResult::success)
        result = Result::failed;
    return result;
}

} // namespace newmota::platform::spi_device::detail
