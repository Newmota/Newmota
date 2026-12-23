/*
  pads.h - Peripheral functions on BK7258 pads

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include "newmota/platform/gpio.h"

extern "C" {
#include <driver/gpio.h>
#include "gpio_driver.h"
}

namespace newmota::platform::armino {

/** @brief Connects a pad to a peripheral; a negative pin succeeds without one. The SDK leaves a pad
 * that still has a function on it, so that one goes first. */
[[nodiscard]] inline bool map_pin(const int pin, const gpio_dev_t function) {
    const auto id = static_cast<gpio_id_t>(pin);
    return pin < 0 || (gpio_dev_unmap(id) == BK_OK && gpio_dev_map(id, function) == BK_OK);
}

/** @brief Returns a pad to a floating input; a negative pin succeeds without one. */
inline bool release_pin(const int pin) {
    return pin < 0 || gpio_configure_input(PinId{static_cast<std::uint16_t>(pin)},
                          GpioPull::none) == GpioResult::success;
}

} // namespace newmota::platform::armino
