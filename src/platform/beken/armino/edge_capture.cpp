/*
  edge_capture.cpp - Armino edge capture adapter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file edge_capture.cpp
 * @brief Per-pin edge capture on the SDK's GPIO interrupt.
 *
 * The timestamp is the always-on RTC, which counts at 32 kHz: one step is about 31 us. The error
 * does not add up over successive edges.
 */

#include "newmota/platform/edge_capture_state.h"
#include "spinlock_guard.h"

extern "C" {
#include <driver/aon_rtc.h>
#include <driver/gpio.h>
}

namespace newmota::platform::edge_capture {
namespace {

detail::Slots slots;
// The interrupt may run on the core that is not running the Newmota task.
SPINLOCK_SECTION volatile spinlock_t slots_lock = SPIN_LOCK_INIT;

void interrupt(const gpio_id_t pin) {
    armino::SpinlockGuard guard{slots_lock};
    const auto now = monotonic_microseconds();
    for (auto& state : slots.states)
        if (state.active && state.configuration.pin.value() == pin)
            detail::record(state, now);
}

[[nodiscard]] bool start(const gpio_id_t pin, const Edge edge) {
    return bk_gpio_register_isr(pin, interrupt) == BK_OK &&
           bk_gpio_set_interrupt_type(pin, edge == Edge::rising ? GPIO_INT_TYPE_RISING_EDGE
                                                                : GPIO_INT_TYPE_FALLING_EDGE) ==
               BK_OK &&
           bk_gpio_clear_interrupt(pin) == BK_OK && bk_gpio_enable_interrupt(pin) == BK_OK;
}

/** @brief Silences a pin. Its callback stays registered and finds no state: the SDK's handler may
 * be about to call it on the other core. */
void stop(const gpio_id_t pin) {
    (void)bk_gpio_disable_interrupt(pin);
    (void)bk_gpio_clear_interrupt(pin);
}

} // namespace

std::uint64_t monotonic_microseconds() {
    return bk_aon_rtc_get_us();
}

Result open(const Configuration& config, Handle& handle) {
    handle = {};
    // The interrupt type is a level or one edge.
    if (config.edge == Edge::both)
        return Result::unsupported;
    detail::State* state{};
    {
        armino::SpinlockGuard guard{slots_lock};
        const auto result = slots.reserve(config, handle);
        if (result != Result::success)
            return result;
        state = slots.find(handle);
        const auto configured = detail::configure_input(*state);
        if (configured != Result::success) {
            handle = {};
            return configured;
        }
    }
    // Outside the lock: enabling waits in a loop before it sets the bit.
    const auto pin = static_cast<gpio_id_t>(config.pin.value());
    if (start(pin, config.edge))
        return Result::success;
    stop(pin);
    armino::SpinlockGuard guard{slots_lock};
    *state = {};
    handle = {};
    return Result::failed;
}

Result window(const Handle handle, const Window& config) {
    armino::SpinlockGuard guard{slots_lock};
    return detail::window(slots.find(handle), config);
}

Result raw_view(const Handle handle, const std::uint16_t consumed, RawView& output) {
    armino::SpinlockGuard guard{slots_lock};
    return detail::raw_view(slots.find(handle), consumed, output);
}

Result snapshot(const Handle handle, Snapshot& snapshot) {
    armino::SpinlockGuard guard{slots_lock};
    const auto* state = slots.find(handle);
    if (!state || !state->active || state->faulted)
        return Result::invalid_argument;
    snapshot = state->captured;
    return Result::success;
}

Result close(const Handle handle) {
    armino::SpinlockGuard guard{slots_lock};
    auto* state = slots.find(handle);
    if (!state)
        return Result::success;
    stop(static_cast<gpio_id_t>(state->configuration.pin.value()));
    *state = {};
    return Result::success;
}

} // namespace newmota::platform::edge_capture
