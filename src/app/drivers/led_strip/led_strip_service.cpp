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
    // The newest frame sent: its channel sum, pixels (0 before one) and channels, for its estimate.
    std::uint32_t sent_sum{};
    std::size_t sent_pixels{};
    std::uint8_t sent_channels{};
    std::uint8_t scale{255U}; // brightness scale the wire buffer holds
    bool sent{};              // the wire buffer still holds that frame
    bool rescale{};           // that frame waits to be sent again at a new scale
    bool faulted{}, pending{};
    void* fault_context{};
    FaultHandler fault_handler{};
};

/** Held from the first open on: strips are never closed, as in Tasmota. Its frame buffers are
 * separate allocations owned by each state. */
support::SlotTable<State, kCapacity> states;
BufferHook buffer_hook{};
std::uint16_t limit_milliamps{kDefaultLimitMilliamps};
std::uint8_t led_milliamps{kDefaultLedMilliamps};
bool dark_frames{};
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

/** @brief The estimated current of a strip's newest frame; 0 before one. */
std::uint32_t frame_milliamps(const State& s) {
    return s.sent_pixels
               ? estimate_milliamps(s.sent_sum, s.sent_pixels, s.sent_channels, led_milliamps)
               : 0U;
}

/** @brief The scale for every strip: WLED's global ABL over the newest frame of each strip,
 * with @p frame taking the place of @p replaced's. */
std::uint8_t budget_scale(const State* const replaced, const std::uint32_t frame) {
    if (dark_frames)
        return 0U;
    std::uint32_t milliamps = frame;
    for (const auto& s : states)
        if (&s != replaced && s.handle.generation && !s.faulted)
            milliamps += frame_milliamps(s);
    return limit_scale(milliamps, limit_milliamps);
}

/** @brief Marks every strip whose wire buffer holds a frame at another scale than @p scale for
 * sending again; @p except has just been sent. */
void mark_rescale(const State* const except, const std::uint8_t scale) {
    for (auto& s : states)
        if (&s != except && s.handle.generation && !s.faulted && s.sent && s.scale != scale)
            s.rescale = true;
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

Pixel load(const std::uint8_t* at, const bool rgbw) {
    Pixel pixel{};
    if (rgbw)
        pixel.w = *at++;
    pixel.r = at[0];
    pixel.g = at[1];
    pixel.b = at[2];
    return pixel;
}

/** Waits up to kIdleWaitMilliseconds for a running frame to end. */
Result wait_idle(State& s) {
    auto idle = readiness(s);
    for (unsigned waited = 0U; idle == Result::busy && waited < kIdleWaitMilliseconds; ++waited) {
        platform::delay_microseconds(1000U);
        idle = readiness(s);
    }
    return idle;
}

/** Sends the work buffer, or leaves it pending for poll() while a frame is in transfer. */
Result queue(State& s) {
    s.pending = true;
    const auto result = show(s.handle);
    return result == Result::busy ? Result::success : result;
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
    if (const auto idle = wait_idle(s); idle != Result::success)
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
        // The new wire buffer holds no frame; the estimate stays until the next one.
        s.sent = false;
        s.rescale = false;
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
        if (result == Result::failed) {
            states[index] = {c, {token, static_cast<std::uint8_t>(index)}, port};
            states[index].faulted = true;
        } else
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
    return queue(*s);
}

Result write_pixels(
    Handle h, const std::size_t index, const Pixel* pixels, const std::size_t count) {
    auto* s = state(h);
    if (!s || !s->config.managed || !pixels || !count || index >= s->config.count ||
        count > s->config.count - index)
        return Result::invalid_argument;
    if (s->faulted)
        return Result::failed;
    const auto size = native::pixel_size(s->config.rgbw);
    for (std::size_t i = 0; i < count; ++i)
        store(s->pixels + (index + i) * size, pixels[i], s->config.rgbw);
    return queue(*s);
}

Result read_pixel(Handle h, const std::size_t index, Pixel& out) {
    const auto* s = state(h);
    if (!s || !s->pixels || index >= s->config.count)
        return Result::invalid_argument;
    out = load(s->pixels + index * native::pixel_size(s->config.rgbw), s->config.rgbw);
    return Result::success;
}

Result clear(Handle h) {
    auto* s = state(h);
    if (!s || !s->config.managed)
        return Result::invalid_argument;
    if (const auto idle = wait_idle(*s); idle != Result::success)
        return idle;
    std::fill_n(s->pixels, s->config.count * native::pixel_size(s->config.rgbw), std::uint8_t{});
    if (const auto result = show(h); result != Result::success)
        return result;
    return wait_idle(*s);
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
    // WLED's global ABL: one scale from this frame and the newest frame of every other strip.
    const auto channels = native::pixel_size(s->config.rgbw);
    const auto sum = channel_sum(s->pixels, s->config.count * channels);
    const auto scale =
        budget_scale(s, estimate_milliamps(sum, s->config.count, channels, led_milliamps));
    auto result = native::encode(s->pixels, s->config.count, s->config.order, s->config.reverse,
        s->wire, size, s->config.rgbw, s->config.white_first, format, scale);
    if (result == Result::success)
        result = native::transmit(s->port, s->wire, size);
    if (result == Result::failed)
        fault(*s);
    if (result == Result::success) {
        s->pending = false;
        s->rescale = false;
        s->sent = true;
        s->sent_sum = sum;
        s->sent_pixels = s->config.count;
        s->sent_channels = static_cast<std::uint8_t>(channels);
        s->scale = scale;
        // Only a new frame marks the others; a resend marks nobody, so nothing ping-pongs.
        mark_rescale(s, scale);
    }
    return result;
}

void set_power_limit(const std::uint16_t limit, const std::uint8_t led) {
    if (limit == limit_milliamps && led == led_milliamps)
        return;
    limit_milliamps = limit;
    led_milliamps = led;
    mark_rescale(nullptr, budget_scale(nullptr, 0U));
}

void set_dark(const bool dark) {
    if (dark == dark_frames)
        return;
    dark_frames = dark;
    mark_rescale(nullptr, budget_scale(nullptr, 0U));
}

/** @brief Sends a strip's last frame again at the current scale from the wire buffer alone, as
 * the work buffer may be half drawn. Nothing is estimated and no other strip is marked. */
void resend(State& s) {
    s.rescale = false;
    const auto scale = budget_scale(nullptr, 0U);
    if (!s.sent || scale == s.scale)
        return;
    const auto format = native::wire();
    const auto values = s.sent_pixels * s.sent_channels;
    const auto size =
        format == native::Wire::bytes ? values : values * 4U + 2U * native::kResetBytes;
    auto result = native::rescale(s.wire, values, format, s.scale, scale);
    if (result == Result::success) {
        s.scale = scale;
        result = native::transmit(s.port, s.wire, size);
    }
    if (result == Result::failed)
        fault(s);
}

void poll() {
    for (auto& s : states) {
        if (!s.handle.generation || s.faulted || !(s.pending || s.rescale) ||
            readiness(s) != Result::success)
            continue;
        // A queued frame is new and takes the current scale itself.
        if (s.pending)
            (void)show(s.handle);
        else
            resend(s);
    }
}
} // namespace newmota::led_strip
