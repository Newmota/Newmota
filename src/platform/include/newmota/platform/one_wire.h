/*
  one_wire.h - Native 1-Wire GPIO slots

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file one_wire.h
 * @brief Native 1-Wire GPIO slots.
 */
#pragma once

#include "newmota/core/hardware/pin.h"
#include "newmota/platform/platform.h"

#include <cstdint>

namespace newmota::platform {
/** @brief A preconfigured input with either a low output latch on the same pad or a
 * separate, high-idle output to a bus interface. The bus needs an external pull-up.
 */
struct OneWire {
    PinId input, output;

    /** @brief Resets the bus; true when a device answered and released it again. */
    bool reset() const;
    /** @brief Writes one bit and returns the level sampled after it; a written 1 is a read. */
    bool bit(bool value) const;
};

/** @brief Pin access for the slots below. Each platform derives its own, adds drive(low),
 * high(), lock() and unlock(saved), and may hide the members here.
 */
struct OneWireLine {
    const OneWire& bus;

    /** @brief Nominal delay from releasing the bus to the sample. With the 3 us low pulse and
     * the call overhead, the sample must be at most 15 us after the falling edge.
     */
    static constexpr std::uint32_t sample_delay = 9;

    static void delay(std::uint32_t microseconds) { delay_microseconds(microseconds); }

    bool split() const { return bus.output.value() != bus.input.value(); }
};

// Only the low pulse of a bit, the release of a reset and the sample after either need
// protection. The other delays leave interrupts on, except on Beken, where the SDK delay turns
// them off itself. Never hold a lock across a byte.

/** @brief Implements OneWire::reset() on a platform's line. */
template <class Line> bool one_wire_reset(const Line& line) {
    if (!line.high())
        return false;
    line.drive(true);
    line.delay(500);
    const auto saved = line.lock();
    line.drive(false);
    line.delay(68);
    const bool present = !line.high();
    line.unlock(saved);
    line.delay(415);
    return present && line.high();
}

/** @brief Implements OneWire::bit() on a platform's line. */
template <class Line> bool one_wire_bit(const Line& line, const bool value) {
    const auto saved = line.lock();
    line.drive(true);
    line.delay(value ? 3 : 62);
    line.drive(false);
    line.delay(Line::sample_delay);
    const bool high = line.high();
    line.unlock(saved);
    if (value)
        line.delay(65);
    return high;
}
} // namespace newmota::platform
