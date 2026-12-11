/*
  led_strip_power.cpp - host tests for the LED strip power limiter and wire scaling

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "drivers/led_strip/led_strip.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace {

namespace native = newmota::platform::led_strip;

/** @brief Records one failed expectation. */
void expect(const bool condition, const char* const message, int& failures) {
    if (!condition) {
        std::fprintf(stderr, "led strip power: %s\n", message);
        ++failures;
    }
}

} // namespace

int main() {
    using namespace newmota::led_strip;
    int failures = 0;

    // WLED: 256 white RGB LEDs at 55 mA draw 55 mA each plus 1 mA standby.
    std::array<std::uint8_t, 256U * 3U> white{};
    white.fill(255U);
    expect(estimate_milliamps(channel_sum(white.data(), white.size()), 256U, 3U, 55U) == 256U * 56U,
        "full white estimates the LED current plus standby", failures);
    std::array<std::uint8_t, 4U * 4U> rgbw{};
    rgbw[0] = 255U; // one white channel of four
    expect(estimate_milliamps(channel_sum(rgbw.data(), rgbw.size()), 4U, 4U, 60U) == 15U + 4U,
        "RGBW channels share the LED current by four", failures);
    const std::array<std::uint8_t, 3> black{};
    expect(estimate_milliamps(channel_sum(black.data(), black.size()), 1U, 3U, 55U) == 1U,
        "black is standby only", failures);

    expect(limit_scale(100000U, 0U) == 255U, "limit 0 turns the limiter off", failures);
    expect(limit_scale(730U, 850U) == 255U, "a frame within the budget is not scaled", failures);
    expect(limit_scale(256U * 56U, 850U) == 730U * 255U / (256U * 56U) + 1U,
        "an over-budget frame scales as WLED's applyABL", failures);
    expect(limit_scale(100000U, 100U) == 1U, "a limit below the controller current scales to 1",
        failures);

    // Scaling happens on the wire only; 255 is exact and 0 is black.
    const std::array<std::uint8_t, 3> pixel{{255U, 128U, 1U}};
    std::array<std::uint8_t, 3> wire{};
    expect(native::encode(pixel.data(), 1U, native::Order::rgb, false, wire.data(), wire.size(),
               false, false, native::Wire::bytes, 255U) == native::Result::success &&
               wire[0] == 255U && wire[1] == 128U && wire[2] == 1U,
        "scale 255 sends the pixels unchanged", failures);
    expect(native::encode(pixel.data(), 1U, native::Order::rgb, false, wire.data(), wire.size(),
               false, false, native::Wire::bytes, 127U) == native::Result::success &&
               wire[0] == 127U && wire[1] == 64U && wire[2] == 0U,
        "scale 127 halves every channel", failures);
    expect(native::encode(pixel.data(), 1U, native::Order::rgb, false, wire.data(), wire.size(),
               false, false, native::Wire::bytes, 0U) == native::Result::success &&
               wire[0] == 0U && wire[1] == 0U && wire[2] == 0U,
        "scale 0 sends black", failures);
    expect(pixel[0] == 255U && pixel[1] == 128U && pixel[2] == 1U,
        "the work buffer is never changed", failures);
    std::array<std::uint8_t, native::wire_size(1U, false, native::Wire::symbols)> symbols{};
    expect(
        native::encode(pixel.data(), 1U, native::Order::rgb, false, symbols.data(), symbols.size(),
            false, false, native::Wire::symbols, 0U) == native::Result::success &&
            symbols[native::kResetBytes] == 0x88U,
        "symbol frames carry the scaled value", failures);

    // A resend rescales the wire bytes alone; from 255 it matches a new encode exactly.
    std::array<std::uint8_t, native::wire_size(1U, false, native::Wire::symbols)> direct{};
    expect(
        native::encode(pixel.data(), 1U, native::Order::rgb, false, symbols.data(), symbols.size(),
            false, false, native::Wire::symbols, 255U) == native::Result::success &&
            native::rescale(symbols.data(), 3U, native::Wire::symbols, 255U, 127U) ==
                native::Result::success &&
            native::encode(pixel.data(), 1U, native::Order::rgb, false, direct.data(),
                direct.size(), false, false, native::Wire::symbols,
                127U) == native::Result::success &&
            symbols == direct,
        "rescaling a symbol frame matches encoding at the new scale", failures);
    expect(native::rescale(symbols.data(), 3U, native::Wire::symbols, 127U, 0U) ==
                   native::Result::success &&
               symbols[native::kResetBytes] == 0x88U,
        "rescaling to 0 sends black", failures);

    if (failures == 0) {
        std::puts("LED strip power tests passed");
    }
    return failures == 0 ? 0 : 1;
}
