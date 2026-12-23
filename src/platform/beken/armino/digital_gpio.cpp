/*
  digital_gpio.cpp - Armino digital GPIO adapter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "newmota/platform/gpio.h"
#include "newmota/platform/gpio_detail.h"
#include "newmota_features.h"

#if USE_DS18X20
#include "newmota/platform/one_wire.h"
#endif

#include <cstdint>

extern "C" {
#include <driver/gpio.h>
#include <os/os.h>
#include "gpio_driver.h"
}

namespace newmota::platform {
namespace {

// The pad's register, ap/middleware/soc/bk7258_ap/soc/gpio_struct.h.
constexpr std::uint32_t kInput = 1U << 0U;
constexpr std::uint32_t kLatch = 1U << 1U;
constexpr std::uint32_t kOutputOff = 1U << 3U;

/** @brief Disconnects a pad from its peripheral and interrupt, then applies one GPIO mode.
 * The SDK refuses a GPIO mode on a pad that still carries a peripheral function. */
[[nodiscard]] GpioResult configure(
    const PinId pin, const gpio_io_mode_t mode, const gpio_pull_mode_t pull) {
    const auto id = static_cast<gpio_id_t>(pin.value());
    gpio_config_t config{};
    config.io_mode = mode;
    config.pull_mode = pull;
    config.func_mode = GPIO_SECOND_FUNC_DISABLE;
    return gpio_dev_unmap(id) == BK_OK && bk_gpio_set_config(id, &config) == BK_OK
               ? GpioResult::success
               : GpioResult::failed;
}

/** @brief Sets the output latch in either direction; bk_gpio_set_output_high() and _low() refuse a
 * pad that is not an output yet. The SDK's own setters change this register the same way. */
[[nodiscard]] bool set_latch(const PinId pin, const bool high) {
    const auto id = static_cast<gpio_id_t>(pin.value());
    const auto value = bk_gpio_get_value(id);
    return bk_gpio_set_value(id, high ? value | kLatch : value & ~kLatch) == BK_OK;
}

} // namespace

/** @brief Configures a pin as input with an explicit pull. */
GpioResult gpio_configure_input(const PinId pin, const GpioPull pull) {
    auto requirements = capability_mask(PinCapability::input);
    gpio_pull_mode_t native = GPIO_PULL_DISABLE;
    switch (pull) {
    case GpioPull::none:
        break;
    case GpioPull::up:
        native = GPIO_PULL_UP_EN;
        requirements |= capability_mask(PinCapability::pull_up);
        break;
    case GpioPull::down:
        native = GPIO_PULL_DOWN_EN;
        requirements |= capability_mask(PinCapability::pull_down);
        break;
    }
    const auto validation = detail::validate_gpio(pin, requirements);
    return validation != GpioResult::success ? validation
                                             : configure(pin, GPIO_INPUT_ENABLE, native);
}

/** @brief Configures an output after preloading its latch. */
GpioResult gpio_configure_output(const PinId pin, const bool initial_high) {
    const auto validation = detail::validate_gpio(pin, capability_mask(PinCapability::output));
    if (validation != GpioResult::success) {
        return validation;
    }
    return set_latch(pin, initial_high) ? configure(pin, GPIO_OUTPUT_ENABLE, GPIO_PULL_DISABLE)
                                        : GpioResult::failed;
}

/** @brief Reads a pin without changing its configuration. */
GpioResult gpio_read(const PinId pin, bool& high) {
    const auto validation = detail::validate_gpio(pin, capability_mask(PinCapability::input));
    if (validation != GpioResult::success) {
        return validation;
    }
    // Output mode switches the input off, so an output reads its latch.
    const auto value = bk_gpio_get_value(static_cast<gpio_id_t>(pin.value()));
    high = (value & ((value & kOutputOff) == 0U ? kLatch : kInput)) != 0U;
    return GpioResult::success;
}

/** @brief Writes the output latch of an output-capable pin. */
GpioResult gpio_write(const PinId pin, const bool high) {
    const auto validation = detail::validate_gpio(pin, capability_mask(PinCapability::output));
    if (validation != GpioResult::success) {
        return validation;
    }
    return set_latch(pin, high) ? GpioResult::success : GpioResult::failed;
}

#if USE_DS18X20
namespace {
/** @brief Open-drain line on SDK calls. Masking this core's interrupts keeps its tasks and handlers
 * out of a time slot, and the other core never touches the pad. A flash erase or write by the CP
 * can still stall code fetched from flash and stretch a slot; the CRC of the device finds that. */
struct Line : OneWireLine {
    static constexpr std::uint32_t sample_delay = 4; // As on BK7231N; not measured on this chip.

    void drive(const bool low) const {
        const auto id = static_cast<gpio_id_t>(bus.output.value());
        if (split()) {
            (void)(low ? bk_gpio_set_output_low(id) : bk_gpio_set_output_high(id));
        } else if (low) {
            // The latch is low already, and the input stays on.
            (void)bk_gpio_enable_output(id);
        } else {
            (void)bk_gpio_disable_output(id);
        }
    }

    bool high() const { return bk_gpio_get_input(static_cast<gpio_id_t>(bus.input.value())); }

    static std::uint32_t lock() { return rtos_disable_int(); }

    static void unlock(const std::uint32_t saved) { rtos_enable_int(saved); }
};
} // namespace

bool OneWire::reset() const {
    return one_wire_reset(Line{{*this}});
}

bool OneWire::bit(const bool value) const {
    return one_wire_bit(Line{{*this}}, value);
}
#endif

} // namespace newmota::platform
