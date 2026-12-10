/*
  led_strip_service.cpp - Portable LED strip state and frame service

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file led_strip_service.cpp
 * @brief Portable LED strip state and frame service.
 */

#include "drivers/led_strip/led_strip.h"
#include "core/hardware/runtime_pin_claims.h"
#include "newmota/platform/gpio.h"
#include "newmota/platform/platform.h"
#include "support/slot_table.h"
#include <algorithm>
#include <cstdlib>
#include <limits>

namespace newmota::led_strip {
namespace native = platform::led_strip;

namespace {
struct State {
    Config config{};
    Handle handle{};
    native::Port port{};
    std::uint8_t* pixels{};
    std::uint8_t* wire{};
    void* allocation{};
    std::size_t capacity{};   // pixels the port and the wire buffer hold
    std::size_t bytes{};      // size of the work buffer
    std::size_t wire_bytes{}; // size of the wire buffer and the port's largest frame
    bool faulted{}, pending{};
    void* fault_context{};
    FaultHandler fault_handler{};
};

/** Held from the first open on: strips are never closed, as in Tasmota. Its frame buffers are
 * separate allocations owned by each state. */
support::SlotTable<State, kCapacity> states;
BufferHook buffer_hook{};
// Never reuse generations within this service.
std::uint32_t generation{1};
// The longest frame, with its reset, takes about 21 ms.
constexpr unsigned kIdleWaitMilliseconds = 50U;

constexpr runtime_pins::Owner pin_owner(const std::uint32_t instance) {
    return {runtime_pins::OwnerKind::led_strip, instance};
}

State* state(Handle h) {
    if (h.slot >= states.size() || !h.generation)
        return nullptr;
    auto& s = states[h.slot];
    return s.handle.generation == h.generation ? &s : nullptr;
}

void release_unused() {
    states.release_unused([](const State& s) { return s.handle.generation != 0U; });
}

void fault(State& s) {
    if (s.faulted)
        return;
    s.faulted = true;
    if (s.fault_handler)
        s.fault_handler(s.fault_context);
}

void report_buffer(const State& s) {
    if (buffer_hook && s.pixels)
        buffer_hook(s.handle.slot, {s.pixels, s.config.count, native::pixel_size(s.config.rgbw)});
}

Result readiness(State& s) {
    if (s.faulted)
        return Result::failed;
    const auto result = native::readiness(s.port);
    if (result == Result::failed)
        fault(s);
    return result;
}

void store(std::uint8_t* at, const Pixel pixel, const bool rgbw) {
    if (rgbw)
        *at++ = pixel.w;
    at[0] = pixel.r;
    at[1] = pixel.g;
    at[2] = pixel.b;
}

/** Allocates the work and wire buffers for capacity pixels of the given layout; the wire buffer
 * holds wire_bytes, the native adapter's frame size for that layout. */
bool allocate(const std::size_t capacity, const bool rgbw, std::uint8_t*& pixels, void*& allocation,
    std::uint8_t*& wire, std::size_t& wire_bytes) {
    wire_bytes = native::wire_size(capacity, rgbw, native::wire());
    pixels = static_cast<std::uint8_t*>(std::calloc(capacity, native::pixel_size(rgbw)));
    // DMA adapters need at least 32-byte alignment. Keep the original pointer.
    // Extra tail padding also contains cache-line rounding by native cache clean.
    allocation = std::calloc(1, wire_bytes + 63);
    if (!pixels || !allocation) {
        std::free(pixels);
        std::free(allocation);
        pixels = nullptr;
        allocation = nullptr;
        return false;
    }
    wire = reinterpret_cast<std::uint8_t*>(
        (reinterpret_cast<std::uintptr_t>(allocation) + 31) & ~std::uintptr_t{31});
    return true;
}

/** Makes room for count pixels of the given layout. Waits for a running frame and restarts the
 * native port. Any failure other than `failed` leaves the strip working at its old size. */
Result grow(State& s, const std::size_t count, const bool rgbw) {
    if (count <= s.capacity && count * native::pixel_size(rgbw) <= s.bytes &&
        native::wire_size(count, rgbw, native::wire()) <= s.wire_bytes)
        return Result::success;
    const auto capacity = std::max(count, s.capacity);
    auto idle = readiness(s);
    for (unsigned waited = 0U; idle == Result::busy && waited < kIdleWaitMilliseconds; ++waited) {
        platform::delay_microseconds(1000U);
        idle = readiness(s);
    }
    if (idle != Result::success)
        return idle;
    // The adapter buffer goes first, because it is the largest and the new one may need its room.
    if (const auto closed = native::close(s.port); closed != Result::success) {
        fault(s);
        return closed;
    }
    std::uint8_t* pixels{};
    void* allocation{};
    std::uint8_t* wire{};
    std::size_t wire_bytes{};
    native::Port port{};
    const auto result = allocate(capacity, rgbw, pixels, allocation, wire, wire_bytes)
                            ? native::open(s.config.pin, wire_bytes, port)
                            : Result::no_memory;
    if (result == Result::success) {
        const auto bytes = capacity * native::pixel_size(rgbw);
        std::copy_n(s.pixels, std::min(s.bytes, bytes), pixels);
        std::free(s.pixels);
        std::free(s.allocation);
        s.pixels = pixels;
        s.wire = wire;
        s.allocation = allocation;
        s.capacity = capacity;
        s.bytes = bytes;
        s.wire_bytes = wire_bytes;
        s.port = port;
        return result;
    }
    std::free(pixels);
    std::free(allocation);
    // The old buffers are still here, so the strip carries on at its old size.
    if (result != Result::failed &&
        native::open(s.config.pin, s.wire_bytes, port) == Result::success) {
        s.port = port;
        return result;
    }
    fault(s);
    return Result::failed;
}
} // namespace

Result open(const Config& c, Handle& out) {
    out = {};
    if (!c.pin.valid() || !c.count || c.count > native::kMaximumPixels || unsigned(c.order) > 5)
        return Result::invalid_argument;
    // Without the table no strip is open, so the shared-strip search finds nothing.
    for (auto& s : states)
        if (s.handle.generation && s.config.pin.value() == c.pin.value()) {
            if (c.managed)
                return Result::busy; // The pad is already driven.
            if (s.faulted)
                return Result::failed;
            if (s.config.managed) {
                if (c.rgbw != s.config.rgbw || (c.rgbw && c.white_first != s.config.white_first) ||
                    c.count != s.config.count || c.order != s.config.order ||
                    c.reverse != s.config.reverse)
                    return Result::invalid_argument;
            } else {
                // A strip opened again, by a script run again, takes the new settings.
                if (const auto result = grow(s, c.count, c.rgbw); result != Result::success)
                    return result;
                s.config = c;
                report_buffer(s);
            }
            out = s.handle;
            return Result::success;
        }
    if (!(platform::gpio_capabilities(c.pin) & capability_mask(PinCapability::output)))
        return Result::unsupported;
    if (!states.acquire())
        return Result::no_memory;
    std::size_t index{};
    while (index < states.size() && states[index].handle.generation)
        ++index;
    // Berry handles store generations in a positive signed 32-bit integer.
    if (index == states.size() ||
        generation >= static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
        release_unused();
        return Result::busy;
    }
    const auto token = ++generation;
    // Designated GPIO_WS2812 pads use their own explicit binding owner path.
    if (!runtime_pins::claim_led_strip(pin_owner(token), c.pin)) {
        release_unused();
        return Result::busy;
    }
    std::uint8_t* pixels{};
    void* allocation{};
    std::uint8_t* wire{};
    std::size_t wire_bytes{};
    if (!allocate(c.count, c.rgbw, pixels, allocation, wire, wire_bytes)) {
        runtime_pins::release(pin_owner(token));
        release_unused();
        return Result::no_memory;
    }
    native::Port port{};
    const auto result = native::open(c.pin, wire_bytes, port);
    if (result != Result::success) {
        std::free(pixels);
        std::free(allocation);
        if (result == Result::failed)
            states[index] = {c, {token, static_cast<std::uint8_t>(index)}, port, nullptr, nullptr,
                nullptr, 0U, true};
        else
            runtime_pins::release(pin_owner(token));
        release_unused();
        return result;
    }
    out = {token, static_cast<std::uint8_t>(index)};
    states[index] = {c, out, port, pixels, wire, allocation, c.count,
        c.count * native::pixel_size(c.rgbw), wire_bytes};
    return Result::success;
}

bool active(Handle h) {
    return state(h) != nullptr;
}

bool managed(Handle h) {
    const auto* s = state(h);
    return s && s->config.managed;
}

Result set_fault_handler(Handle h, void* context, FaultHandler fault_handler) {
    auto* s = state(h);
    if (!s || !s->config.managed)
        return Result::invalid_argument;
    s->fault_context = context;
    s->fault_handler = fault_handler;
    return Result::success;
}

void set_buffer_hook(BufferHook hook) {
    buffer_hook = hook;
}

Result reserve(Handle h, const std::size_t count) {
    auto* s = state(h);
    if (!s || !s->config.managed || !count || count > native::kMaximumPixels)
        return Result::invalid_argument;
    if (s->faulted)
        return Result::failed;
    const auto result = grow(*s, count, s->config.rgbw);
    if (result == Result::success)
        report_buffer(*s);
    return result;
}

Result configure(Handle h, const Config& config) {
    auto* s = state(h);
    if (!s || !s->config.managed || config.pin.value() != s->config.pin.value() || !config.count ||
        config.count > s->capacity || unsigned(config.order) > 5U ||
        config.rgbw != s->config.rgbw) // The pixel size is fixed by the buffers.
        return Result::invalid_argument;
    if (s->faulted)
        return Result::failed;
    s->config = config;
    s->config.managed = true;
    report_buffer(*s);
    return Result::success;
}

Result frame(Handle h, const Pixel* pixels, std::size_t count) {
    auto* s = state(h);
    if (!s || !s->config.managed || !pixels || count != s->config.count)
        return Result::invalid_argument;
    if (s->faulted)
        return Result::failed;
    const auto size = native::pixel_size(s->config.rgbw);
    for (std::size_t i = 0; i < count; ++i)
        store(s->pixels + i * size, pixels[i], s->config.rgbw);
    s->pending = true;
    const auto result = show(h);
    return result == Result::busy ? Result::success : result;
}

Result busy(Handle h, bool& out) {
    auto* s = state(h);
    if (!s)
        return Result::invalid_argument;
    const auto result = readiness(*s);
    out = result == Result::busy;
    return result == Result::busy ? Result::success : result;
}

Result buffer(Handle h, Buffer& out) {
    out = {};
    const auto* s = state(h);
    if (!s || !s->pixels)
        return Result::invalid_argument;
    out = {s->pixels, s->config.count, native::pixel_size(s->config.rgbw)};
    return Result::success;
}

Result show(Handle h) {
    auto* s = state(h);
    if (!s)
        return Result::invalid_argument;
    if (const auto result = readiness(*s); result != Result::success)
        return result;
    const auto format = native::wire();
    const auto size = native::wire_size(s->config.count, s->config.rgbw, format);
    auto result = native::encode(s->pixels, s->config.count, s->config.order, s->config.reverse,
        s->wire, size, s->config.rgbw, s->config.white_first, format);
    if (result == Result::success)
        result = native::transmit(s->port, s->wire, size);
    if (result == Result::failed)
        fault(*s);
    if (result == Result::success)
        s->pending = false;
    return result;
}

void poll() {
    for (auto& s : states)
        if (s.handle.generation && s.pending && !s.faulted && readiness(s) == Result::success)
            (void)show(s.handle);
}
} // namespace newmota::led_strip
