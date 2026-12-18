/*
  led_strip_module.cpp - Berry LED strip module bindings

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file led_strip_module.cpp
 * @brief Berry LED strip module bindings.
 */

#include "services/berry/modules/led_strip/led_strip_module.h"
#include "drivers/led_strip/led_strip.h"
#include <array>
#include <cstring>
extern "C" {
#include "be_gc.h"
#include "be_list.h"
#include "berry.h"
}

namespace {
namespace strip = newmota::led_strip;
std::array<strip::Handle, strip::kCapacity> handles{};
bvm* module_vm{};
/** One mapped bytes object per strip slot, nil until buffer() first asks, rooted natively. Strips
 * are never freed, so the object outlives every led_strip instance and every script run, and
 * buffer() always returns it. The buffer hook re-points it when the strip's buffer moves. */
blist* buffers{};

int integer(bvm* vm, int at, int low, int high) {
    if (!be_isint(vm, at))
        be_raise(vm, "type_error", "led_strip expects integer arguments");
    const auto value = be_toint(vm, at);
    if (value < low || value > high)
        be_raise(vm, "value_error", "led_strip argument out of range");
    return static_cast<int>(value);
}

void check(bvm* vm, strip::Result result) {
    if (result == strip::Result::success)
        return;
    if (result == strip::Result::busy)
        be_raise(vm, "runtime_error", "led_strip is busy or its pad is reserved");
    if (result == strip::Result::unsupported)
        be_raise(vm, "value_error", "unsupported led_strip hardware route");
    if (result == strip::Result::invalid_argument)
        be_raise(vm, "value_error", "invalid led_strip argument");
    if (result == strip::Result::no_memory)
        be_raise(vm, "memory_error", "led_strip allocation failed");
    be_raise(vm, "runtime_error", "led_strip hardware failure; ownership retained");
}

strip::Handle handle(bvm* vm) {
    be_getmember(vm, 1, ".generation");
    const auto generation = be_isint(vm, -1) ? static_cast<std::uint32_t>(be_toint(vm, -1)) : 0;
    be_pop(vm, 1);
    for (auto& h : handles)
        if (generation && h.generation == generation) {
            if (strip::active(h))
                return h;
            h = {};
            break;
        }
    return {};
}

/** An argument given and not nil, as Tasmota's Leds() reads its optional arguments. */
bool given(bvm* vm, int at) {
    return be_top(vm) >= at && !be_isnil(vm, at);
}

/** Without a pin, or on the configured WS2812 pin, the Light's strip as it is, as Tasmota's
 * Leds(): count, order and reverse are then ignored (see strip::open). */
int Init(bvm* vm) {
    if (be_top(vm) > 5)
        be_raise(vm, "type_error", "led_strip([pin, count, order, reverse])");
    strip::Config config{};
    if (given(vm, 2))
        config.pin = newmota::PinId{static_cast<std::uint16_t>(integer(vm, 2, 0, 65534))};
    if (given(vm, 3)) // strip::open() range-checks it after the borrow search, as Leds(0).
        config.count = static_cast<std::size_t>(be_toint(vm, 3));
    if (given(vm, 4)) {
        if (!be_isstring(vm, 4))
            be_raise(vm, "type_error", "led_strip order expects a string");
        const char* orders[] = {"RGB", "GRB", "RBG", "GBR", "BRG", "BGR"};
        const auto* text = be_tostring(vm, 4);
        char rgb[4]{};
        const auto length = std::strlen(text);
        if (length == 4U && (text[0] == 'W' || text[3] == 'W')) {
            config.rgbw = true;
            config.white_first = text[0] == 'W';
            std::memcpy(rgb, text + (config.white_first ? 1 : 0), 3);
        } else if (length == 3U) {
            std::memcpy(rgb, text, 3);
        } else {
            be_raise(vm, "value_error", "invalid led_strip color order");
        }
        unsigned order{};
        while (order < 6 && std::strcmp(rgb, orders[order]))
            ++order;
        if (order == 6)
            be_raise(vm, "value_error", "invalid led_strip color order");
        config.order = static_cast<strip::Order>(order);
    }
    if (given(vm, 5)) {
        if (!be_isbool(vm, 5))
            be_raise(vm, "type_error", "led_strip reverse expects bool");
        config.reverse = be_tobool(vm, 5);
    }
    strip::Handle opened{};
    check(vm, strip::open(config, opened));
    handles[opened.slot] = opened;
    be_pushint(vm, static_cast<bint>(opened.generation));
    be_setmember(vm, 1, ".generation");
    be_pop(vm, 1);
    be_return_nil(vm);
}

int Show(bvm* vm) {
    const auto h = handle(vm);
    if (h.generation)
        check(vm, strip::show(h));
    be_return_nil(vm);
}

int Busy(bvm* vm) {
    const auto h = handle(vm);
    if (!h.generation)
        be_return_nil(vm);
    bool busy{};
    check(vm, strip::busy(h, busy));
    be_pushbool(vm, busy);
    be_return(vm);
}

/** Tasmota's pixel_count() and pixel_size(): the strip's pixels and bytes per pixel. */
int Layout(bvm* vm, const bool size) {
    const auto h = handle(vm);
    strip::Buffer buffer{};
    if (!h.generation || strip::buffer(h, buffer) != strip::Result::success)
        be_return_nil(vm);
    be_pushint(vm, static_cast<bint>(size ? buffer.pixel_size : buffer.count));
    be_return(vm);
}

int PixelCount(bvm* vm) {
    return Layout(vm, false);
}

int PixelSize(bvm* vm) {
    return Layout(vm, true);
}

void push_value(bvm* vm, const bvalue& value) {
    be_pushnil(vm);
    var_setval(be_indexof(vm, -1), &value);
}

/** Re-points a slot's bytes object at the strip's buffer, so wrapping pixmats follow at once. */
void buffer_changed(const std::uint8_t slot, const strip::Buffer& buffer) {
    if (!module_vm || !buffers || slot >= be_list_count(buffers) ||
        !var_isinstance(be_list_at(buffers, slot)))
        return;
    push_value(module_vm, *be_list_at(buffers, slot));
    be_pushcomptr(module_vm, buffer.pixels);
    be_setmember(module_vm, -2, ".p");
    be_pop(module_vm, 1);
    be_pushint(module_vm, static_cast<bint>(buffer.count * buffer.pixel_size));
    be_setmember(module_vm, -2, ".len");
    be_pop(module_vm, 2);
}

/** Maps the work buffer into a Berry bytes object without copying, as a pixmat's _buf. */
int Buffer(bvm* vm) {
    if (be_top(vm) != 1)
        be_raise(vm, "type_error", "buffer()");
    const auto h = handle(vm);
    strip::Buffer buffer{};
    if (!h.generation || strip::buffer(h, buffer) != strip::Result::success)
        be_return_nil(vm);
    if (!buffers) {
        auto* list = be_list_new(vm);
        be_pushnil(vm);
        var_setlist(be_indexof(vm, -1), list);
        be_list_resize(vm, list, static_cast<int>(strip::kCapacity));
        for (int i = 0; i < be_list_count(list); ++i)
            var_setnil(be_list_at(list, i));
        be_gc_fix(vm, reinterpret_cast<bgcobject*>(list));
        be_pop(vm, 1);
        buffers = list;
    }
    if (var_isinstance(be_list_at(buffers, h.slot))) {
        buffer_changed(h.slot, buffer);
        push_value(vm, *be_list_at(buffers, h.slot));
        be_return(vm);
    }
    (void)be_getbuiltin(vm, "bytes");
    be_pushcomptr(vm, buffer.pixels);
    be_pushint(vm, static_cast<bint>(buffer.count * buffer.pixel_size));
    be_call(vm, 2); // a mapped, fixed-size bytes object that does not own the memory
    be_pop(vm, 2);
    var_setval(be_list_at(buffers, h.slot), be_indexof(vm, -1));
    be_return(vm);
}

const bnfuncinfo methods[] = {{".generation", nullptr}, {"init", Init}, {"show", Show},
    {"busy", Busy}, {"buffer", Buffer}, {"pixel_count", PixelCount}, {"pixel_size", PixelSize},
    {nullptr, nullptr}};
} // namespace

namespace newmota {
bool install_led_strip_module(bvm* vm) {
    module_vm = vm;
    strip::set_buffer_hook(buffer_changed);
    be_pushclass(vm, "led_strip", methods);
    be_setglobal(vm, "led_strip");
    be_pop(vm, 1);
    return true;
}

void remove_led_strip_module() {
    // The strips stay open; a new VM finds them again by pin.
    strip::set_buffer_hook(nullptr);
    if (buffers && module_vm)
        be_gc_unfix(module_vm, reinterpret_cast<bgcobject*>(buffers));
    buffers = nullptr;
    module_vm = nullptr;
    handles = {};
}
} // namespace newmota
