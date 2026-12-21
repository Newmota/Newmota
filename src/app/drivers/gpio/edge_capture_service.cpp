/*
  edge_capture_service.cpp - Exclusive application GPIO edge capture ownership

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file edge_capture_service.cpp
 * @brief Exclusive application GPIO edge capture ownership.
 */

#include "drivers/gpio/edge_capture_service.h"
#include "core/hardware/runtime_pin_claims.h"
#include "newmota/platform/platform.h"
#include "support/slot_table.h"
#include <limits>

namespace newmota::edges {
namespace native = platform::edge_capture;

namespace {
struct State {
    native::Handle native_handle{};
    PinId pin{};
    std::uint32_t generation{};
    bool active{}, faulted{};
};

/** Held from the first open until the last close; a faulted slot keeps it. */
support::SlotTable<State, 16> states;
std::uint32_t generation{1};
std::uint64_t poll_us{};

void release_unused() {
    states.release_unused([](const State& entry) { return entry.active || entry.faulted; });
}

State* state(Handle handle) {
    if (handle.slot >= states.size())
        return nullptr;
    auto& entry = states[handle.slot];
    return entry.active && entry.generation == handle.generation ? &entry : nullptr;
}

runtime_pins::Owner token(std::uint32_t generation) {
    return {runtime_pins::OwnerKind::edge_capture, generation};
}
} // namespace

Result RawInput::open(PinId pin, std::uint16_t capacity) {
    if (ring_.samples)
        return Result::busy;
    if (capacity < 2 || (capacity & (capacity - 1U)))
        return Result::invalid_argument;
    ring_.samples = native::allocate_samples(capacity);
    if (!ring_.samples)
        return Result::busy;
    ring_.mask = capacity - 1U;
    Configuration config{pin, native::Edge::both};
    config.raw = &ring_;
    const auto result = edges::open(config, handle_);
    if (result != Result::success && result != Result::failed) {
        std::free(ring_.samples);
        ring_ = {};
    }
    return result;
}

RawView RawInput::read(std::uint16_t consumed) {
    RawView view{};
    if (auto* entry = state(handle_); entry && !entry->faulted)
        (void)native::raw_view(entry->native_handle, consumed, view);
    return view;
}

void RawInput::discard() {
    if (*this)
        (void)read(UINT16_MAX);
}

void RawInput::close() {
    if (!*this)
        return;
    if (edges::close(handle_) == Result::success) {
        std::free(ring_.samples);
        ring_ = {};
    }
    handle_ = {};
}

void poll() {
    poll_us = native::monotonic_microseconds();
}

bool idle_low(const RawView& view, std::uint32_t minimum_us) {
    return idle_level(view, false, minimum_us);
}

bool idle_level(const RawView& view, bool high, std::uint32_t minimum_us) {
    // An edge between the handoff and a later clock read could otherwise look like idle.
    return view.high(view.count) == high && poll_us >= view.last_edge_us &&
           poll_us - view.last_edge_us >= minimum_us;
}

void hold(std::uint32_t microseconds) {
    constexpr std::uint32_t step = 1500;
    if (microseconds > step) {
        // The clock absorbs the interrupts and tasks that run between two steps.
        const auto end = native::monotonic_microseconds() + microseconds;
        while (microseconds > step) {
            platform::delay_microseconds(step);
            const auto now = native::monotonic_microseconds();
            microseconds = now < end ? static_cast<std::uint32_t>(end - now) : 0;
        }
    }
    platform::delay_microseconds(microseconds);
}

Result open(const Configuration& configuration, Handle& handle) {
    handle = {};
    if (!states.acquire())
        return Result::busy; // No memory for the slot table.
    std::size_t slot{};
    while (slot < states.size() && (states[slot].active || states[slot].faulted))
        ++slot;
    if (slot == states.size() || generation == std::numeric_limits<std::uint32_t>::max())
        return Result::busy;
    const auto id = ++generation;
    if (!runtime_pins::claim(token(id), &configuration.pin, 1)) {
        release_unused();
        return Result::busy;
    }
    native::Handle native_handle{};
    const auto result = native::open(configuration, native_handle);
    if (result != Result::success) {
        if (result == Result::failed)
            states[slot].faulted = true;
        else
            runtime_pins::release(token(id));
        release_unused();
        return result;
    }
    states[slot] = {native_handle, configuration.pin, id, true, false};
    handle = {id, static_cast<std::uint8_t>(slot)};
    return Result::success;
}

Result window(Handle handle, const Window& configuration) {
    auto* entry = state(handle);
    return entry && !entry->faulted ? native::window(entry->native_handle, configuration)
                                    : Result::invalid_argument;
}

Result snapshot(Handle handle, Snapshot& value) {
    auto* entry = state(handle);
    if (!entry || entry->faulted)
        return Result::invalid_argument;
    return native::snapshot(entry->native_handle, value);
}

Result close(Handle handle) {
    auto* entry = state(handle);
    if (!entry)
        return Result::success;
    const auto result = native::close(entry->native_handle);
    if (result != Result::success) {
        entry->faulted = true;
        return result;
    }
    runtime_pins::release(token(entry->generation));
    *entry = {};
    release_unused();
    return Result::success;
}
} // namespace newmota::edges
