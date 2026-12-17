/*
  led_strip_service.cpp - host tests for the shared LED strip power budget

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "core/hardware/runtime_pin_claims.h"
#include "drivers/led_strip/led_strip.h"
#include "newmota/platform/gpio.h"
#include "newmota/platform/platform.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
namespace native = newmota::platform::led_strip;

/** @brief The last frame each fake port sent. */
struct Sent final {
    std::array<std::uint8_t, 512U * 4U> bytes{};
    std::size_t size{};
    unsigned frames{};
};

std::array<Sent, 4> sent{};
native::Port next_port{};

/** @brief Records one failed expectation. */
void expect(const bool condition, const char* const message, int& failures) {
    if (!condition) {
        std::fprintf(stderr, "led strip service: %s\n", message);
        ++failures;
    }
}

[[nodiscard]] unsigned frames() {
    return sent[0].frames + sent[1].frames;
}
} // namespace

// Fakes for the native adapter, the pin claims and the platform: every port is idle at once.
namespace newmota::platform::led_strip {
Wire wire() {
    return Wire::bytes;
}

Result open(PinId, std::size_t, Port& port) {
    port = next_port++;
    return Result::success;
}

Result transmit(const Port port, const std::uint8_t* const data, const std::size_t size) {
    std::memcpy(sent[port].bytes.data(), data, size);
    sent[port].size = size;
    ++sent[port].frames;
    return Result::success;
}

Result readiness(Port) {
    return Result::success;
}

Result close(Port) {
    return Result::success;
}
} // namespace newmota::platform::led_strip

namespace newmota::platform {
std::uint16_t gpio_capabilities(PinId) {
    return 0xFFFFU;
}

void delay_microseconds(std::uint32_t) {}
} // namespace newmota::platform

namespace newmota::runtime_pins {
bool claim_led_strip(Owner, PinId) {
    return true;
}

void release(Owner) {}
} // namespace newmota::runtime_pins

int main() {
    using namespace newmota;
    int failures = 0;

    led_strip::set_power_limit(850U, 55U);
    led_strip::Handle a{}, b{};
    led_strip::Buffer pixels_a{}, pixels_b{};
    expect(led_strip::open({PinId{1U}, 64U}, a) == led_strip::Result::success &&
               led_strip::open({PinId{2U}, 64U}, b) == led_strip::Result::success &&
               led_strip::buffer(a, pixels_a) == led_strip::Result::success &&
               led_strip::buffer(b, pixels_b) == led_strip::Result::success,
        "two strips open", failures);

    // 64 white LEDs draw 64 * 56 = 3584 mA alone: over the 730 mA budget.
    std::memset(pixels_a.pixels, 255, 64U * 3U);
    const auto alone = led_strip::limit_scale(64U * 56U, 850U);
    expect(led_strip::show(a) == led_strip::Result::success && sent[0].frames == 1U &&
               sent[0].bytes[0] == ((255U * (alone + 1U)) >> 8U),
        "one strip is scaled to the budget alone", failures);
    led_strip::poll();
    expect(frames() == 1U, "a strip never shown is not sent by a scale change", failures);

    std::memset(pixels_b.pixels, 255, 64U * 3U);
    const auto both = led_strip::limit_scale(2U * 64U * 56U, 850U);
    expect(led_strip::show(b) == led_strip::Result::success && sent[1].frames == 1U &&
               sent[1].bytes[0] == ((255U * (both + 1U)) >> 8U),
        "the second strip shares the budget", failures);

    // A script is drawing strip A when the resend runs: the half-drawn buffer must not be sent.
    std::memset(pixels_a.pixels, 0, 32U * 3U);
    led_strip::poll();
    expect(sent[0].frames == 2U && sent[0].bytes[0] == sent[0].bytes[3U * 63U] &&
               sent[0].bytes[0] <= ((255U * (both + 1U)) >> 8U) + 1U &&
               sent[0].bytes[0] + 1U >= ((255U * (both + 1U)) >> 8U),
        "the other strip is sent again at the shared scale from its last frame", failures);
    const auto settled = frames();
    led_strip::poll();
    led_strip::poll();
    expect(frames() == settled, "resends settle without ping-pong", failures);

    // A new frame of A (half black now) raises the scale; B follows once, nothing more.
    expect(led_strip::show(a) == led_strip::Result::success, "strip A shows again", failures);
    led_strip::poll();
    led_strip::poll();
    expect(frames() == settled + 2U, "one new frame sends each other strip once", failures);

    led_strip::set_power_limit(0U, 55U);
    led_strip::poll();
    expect(frames() == settled + 4U && sent[1].bytes[0] > ((255U * (both + 1U)) >> 8U),
        "turning the limit off sends both strips again brighter", failures);

    led_strip::set_dark(true);
    led_strip::poll();
    bool black = true;
    for (std::size_t i = 0U; i < 64U * 3U; ++i)
        black = black && sent[0].bytes[i] == 0U && sent[1].bytes[i] == 0U;
    expect(black && frames() == settled + 6U, "a dark boot sends black on every strip", failures);
    expect(led_strip::show(a) == led_strip::Result::success && sent[0].bytes[3U * 63U] == 0U &&
               pixels_a.pixels[3U * 63U] == 255U,
        "new frames stay black and the work buffer stays as drawn", failures);
    led_strip::set_dark(false);

    // A managed RGBW strip, as the Light opens it: W R G B in the work buffer.
    led_strip::Handle c{};
    std::array<led_strip::Pixel, 8> frame{};
    frame.fill({1U, 2U, 3U, 4U});
    expect(led_strip::open({PinId{3U}, 8U, led_strip::Order::rgb, false, true, false, true}, c) ==
                   led_strip::Result::success &&
               led_strip::frame(c, frame.data(), frame.size()) == led_strip::Result::success,
        "a managed strip opens and sends a frame", failures);
    const std::array<led_strip::Pixel, 2> written{{{10U, 20U, 30U, 40U}, {50U, 60U, 70U, 80U}}};
    const auto frames_c = sent[2].frames;
    led_strip::Buffer pixels_c{};
    led_strip::Pixel read{}, kept{};
    expect(led_strip::write_pixels(c, 2U, written.data(), written.size()) ==
                   led_strip::Result::success &&
               sent[2].frames == frames_c + 1U &&
               led_strip::buffer(c, pixels_c) == led_strip::Result::success &&
               pixels_c.pixels[8U] == 40U && pixels_c.pixels[9U] == 10U &&
               led_strip::read_pixel(c, 3U, read) == led_strip::Result::success && read.r == 50U &&
               read.w == 80U && led_strip::read_pixel(c, 1U, kept) == led_strip::Result::success &&
               kept.r == 1U && kept.w == 4U,
        "written pixels change only themselves in the work buffer and go out", failures);
    expect(led_strip::write_pixels(c, 7U, written.data(), written.size()) ==
                   led_strip::Result::invalid_argument &&
               led_strip::read_pixel(c, 8U, read) == led_strip::Result::invalid_argument,
        "pixels beyond the count are refused", failures);
    expect(led_strip::clear(c) == led_strip::Result::success && sent[2].frames == frames_c + 2U &&
               sent[2].size == 8U * 4U &&
               std::all_of(sent[2].bytes.begin(), sent[2].bytes.begin() + 8U * 4U,
                   [](const std::uint8_t value) { return value == 0U; }) &&
               led_strip::read_pixel(c, 3U, read) == led_strip::Result::success && read.r == 0U &&
               read.w == 0U,
        "clear sends black at the current count and leaves the work buffer black", failures);

    if (failures == 0) {
        std::puts("LED strip service tests passed");
    }
    return failures == 0 ? 0 : 1;
}
