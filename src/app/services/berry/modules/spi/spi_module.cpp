/*
  spi_module.cpp - Berry spi module for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file spi_module.cpp
 * @brief Berry `spi.device`: transfers on the configured hardware SPI buses.
 *
 * The interface is Tasmota's, with `read()`, `write()` and a reply buffer for `transfer()` added.
 * Arguments are checked and replies allocated before a transfer starts, so no Berry code or
 * exception runs while the chip select is low.
 */
#include "services/berry/modules/spi/spi_module.h"

#include "core/hardware/hardware.h"
#include "core/hardware/runtime_pin_claims.h"
#include "gpio_ids.h"
#include "newmota/platform/spi_device.h"
#include "newmota_features.h"
#if USE_BERRY_GPIO
#include "services/berry/modules/gpio/gpio_module.h"
#endif

extern "C" {
#include "be_byteslib.h"
#include "be_constobj.h"
#include "be_object.h"
#include "be_vm.h"
#include "berry.h"
}

#include <cstring>
#include <new>

namespace {

namespace gpio_ids = newmota::generated::gpio;
namespace pins = newmota::runtime_pins;
namespace platform = newmota::platform;
namespace spi = newmota::platform::spi_device;
using newmota::PinId;

const newmota::Hardware* hardware = nullptr;
std::uint32_t device_generation = 0;

/** @brief Native part of a Berry device; its chip select claim lasts as long as @ref device. */
struct DeviceOwner {
    spi::Device* device{};
    pins::Owner claim{};
};

/** @brief Leaves the bus. The chip select stays high; an unassigned pin becomes free. */
void close_device(DeviceOwner& value) {
    if (value.device == nullptr)
        return;
    spi::close(value.device);
    pins::release(value.claim);
}

int Destroy(bvm* const vm) {
    auto* const value = static_cast<DeviceOwner*>(be_tocomptr(vm, 1));
    if (value != nullptr)
        close_device(*value);
    delete value;
    be_return_nil(vm);
}

/** @brief Returns the native part, or nullptr before init(). */
DeviceOwner* owner(bvm* const vm) {
    be_getmember(vm, 1, ".p");
    const auto* const object =
        be_iscomobj(vm, -1) ? static_cast<bcommomobj*>(var_toobj(be_indexof(vm, -1))) : nullptr;
    be_pop(vm, 1);
    return object != nullptr && object->destroy == Destroy ? static_cast<DeviceOwner*>(object->data)
                                                           : nullptr;
}

/** @brief Options of a device as the script gave them. */
struct Options {
    bint bus{1};
    bint cs{-1};
    bint hz{1000000};
    bint mode{0};
    bool lsb_first{};
    bint ready_pin{-1};
    bint ready_level{0};
    bint ready_timeout_us{2000};
};

/** @brief Pushes map entry @p name; the caller pops it together with its key. */
bool push_option(bvm* const vm, const int map, const char* const name) {
    be_pushstring(vm, name);
    be_getindex(vm, map);
    return !be_isnil(vm, -1);
}

void read_option(bvm* const vm, const int map, const char* const name, bint& value) {
    if (push_option(vm, map, name)) {
        if (be_isint(vm, -1))
            value = be_toint(vm, -1);
        else if (be_isreal(vm, -1))
            value = static_cast<bint>(be_toreal(vm, -1));
        else
            be_raise(vm, "type_error", "an spi option has the wrong type");
    }
    be_pop(vm, 2);
}

void read_option(bvm* const vm, const int map, const char* const name, bool& value) {
    if (push_option(vm, map, name)) {
        if (!be_isbool(vm, -1))
            be_raise(vm, "type_error", "an spi option has the wrong type");
        value = be_tobool(vm, -1);
    }
    be_pop(vm, 2);
}

/** @brief Reads (cs [, hz [, mode]]) or a map with the names of @ref Options. */
Options read_options(bvm* const vm) {
    Options options{};
    const int count = be_top(vm);
    if (count == 2 && be_ismapinstance(vm, 2)) {
        be_getmember(vm, 2, ".p");
        const int map = be_absindex(vm, -1);
        read_option(vm, map, "bus", options.bus);
        read_option(vm, map, "cs", options.cs);
        read_option(vm, map, "hz", options.hz);
        read_option(vm, map, "mode", options.mode);
        read_option(vm, map, "lsb_first", options.lsb_first);
        read_option(vm, map, "ready_pin", options.ready_pin);
        read_option(vm, map, "ready_level", options.ready_level);
        read_option(vm, map, "ready_timeout_us", options.ready_timeout_us);
        be_pop(vm, 1);
        return options;
    }
    bint* const values[]{&options.cs, &options.hz, &options.mode};
    if (count < 2 || count > 4)
        be_raise(vm, "type_error", "spi.device(cs [, hz [, mode]]) or spi.device(map)");
    for (int index = 2; index <= count; ++index) {
        if (!be_isint(vm, index))
            be_raise(vm, "type_error", "spi.device(cs [, hz [, mode]]) or spi.device(map)");
        *values[index - 2] = be_toint(vm, index);
    }
    return options;
}

/** @brief Returns the SDK pin of an SPI function on a bus, or -1. */
int bus_pin(const std::uint16_t base, const bint bus) {
    const auto pin =
        hardware->assigned_pin(gpio_ids::encode(base, static_cast<std::uint16_t>(bus)));
    return pin.valid() ? pin.value() : -1;
}

PinId pin_id(const bint value) {
    return value >= 0 && value < PinId::kInvalid ? PinId{static_cast<std::uint16_t>(value)}
                                                 : PinId{};
}

/**
 * @brief Reports whether the template selects an ADE7953 on SPI.
 *
 * That driver takes the bus pins as plain GPIOs, possibly after a script opened the bus. The
 * variants are those of the IRQ function: 3 Pro 1PM, 4 Pro 2PM, 5 Pro 4PM.
 */
bool energy_meter_on_spi() {
#if USE_ADE7953_PRO1PM || USE_ADE7953_PRO2PM || USE_ADE7953_PRO4PM
    for (std::size_t index = 0; index < hardware->active_count(); ++index) {
        const auto function = hardware->function_binding(index)->function;
        if (function >> gpio_ids::kEncodingShift != gpio_ids::kGpioAde7953IrqBase)
            continue;
        switch (function & gpio_ids::kInstanceMask) {
#if USE_ADE7953_PRO1PM
        case 3:
            return true;
#endif
#if USE_ADE7953_PRO2PM
        case 4:
            return true;
#endif
#if USE_ADE7953_PRO4PM
        case 5:
            return true;
#endif
        default:
            break;
        }
    }
#endif
    return false;
}

/** @brief Accepts an Input pin of the template, or MISO where it stays readable. */
bool ready_pin_usable(const PinId pin, const int miso) {
    if (pin.valid() && pin.value() == miso)
        return spi::miso_readable();
    const auto* const binding = hardware->find_pin(pin);
    return binding != nullptr &&
           binding->function >> gpio_ids::kEncodingShift == gpio_ids::kGpioInputBase;
}

spi::Config configuration(bvm* const vm, const Options& options) {
    if (options.bus < 1 || options.bus > 2 || options.hz <= 0 || options.mode < 0 ||
        options.mode > 3 || options.ready_level < 0 || options.ready_level > 1 ||
        options.ready_timeout_us < 0)
        be_raise(vm, "value_error", "invalid SPI bus, hz, mode, ready_level or ready_timeout_us");
    if (hardware == nullptr)
        be_raise(vm, "configuration_error", "GPIO hardware is unavailable");
    spi::Config config{};
    config.bus = static_cast<std::uint8_t>(options.bus - 1);
    config.clock = bus_pin(gpio_ids::kGpioSpiClkBase, options.bus);
    config.mosi = bus_pin(gpio_ids::kGpioSpiMosiBase, options.bus);
    config.miso = bus_pin(gpio_ids::kGpioSpiMisoBase, options.bus);
    config.cs = pin_id(options.cs);
    config.hz = static_cast<std::uint32_t>(options.hz);
    config.mode = static_cast<std::uint8_t>(options.mode);
    config.lsb_first = options.lsb_first;
    config.ready = pin_id(options.ready_pin);
    config.ready_high = options.ready_level != 0;
    config.ready_timeout_us = static_cast<std::uint32_t>(options.ready_timeout_us);
    if (config.clock < 0 || (config.mosi < 0 && config.miso < 0))
        be_raise(vm, "configuration_error", "the template has no pins for this SPI bus");
    if (energy_meter_on_spi())
        be_raise(vm, "configuration_error", "the ADE7953 energy meter uses the SPI pins");
    if (options.ready_pin != -1 && !ready_pin_usable(config.ready, config.miso))
        be_raise(vm, "configuration_error", "ready_pin must be an Input pin or a readable MISO");
    return config;
}

/** @brief Drives the pin high; one that is an output already keeps its level meanwhile. */
bool drive_high(const PinId pin, const bool output) {
    return (output ? platform::gpio_write(pin, true)
                   : platform::gpio_configure_output(pin, true)) == platform::GpioResult::success;
}

/** @brief Claims an Output Hi pin, a free pin, or one that the script set up through `gpio`. */
bool take_chip_select(const pins::Owner token, const PinId pin) {
#if USE_BERRY_GPIO
    if (pins::owner(pin) == pins::kGpio) {
        const auto state = newmota::gpio_script_pin(pin);
        if (state == newmota::ScriptPinState::held || pins::configured(pin) ||
            !drive_high(pin, state == newmota::ScriptPinState::output))
            return false;
        newmota::release_gpio_script_pin(pin);
        return pins::claim(token, &pin, 1);
    }
#endif
    if (!pins::claim(token, &pin, 1))
        return false;
    if (drive_high(pin, pins::configured(pin)))
        return true;
    pins::release(token);
    return false;
}

void check_open(bvm* const vm, const spi::Result result) {
    switch (result) {
    case spi::Result::success:
        return;
    case spi::Result::unsupported:
        be_raise(vm, "configuration_error", "the chip has no SPI bus on these pins");
        break;
    case spi::Result::unsupported_rate:
        be_raise(vm, "value_error", "hz is below the slowest SPI clock");
        break;
    case spi::Result::busy:
        be_raise(vm, "configuration_error", "the SPI bus is in use with other pins");
        break;
    case spi::Result::no_memory:
        be_raise(vm, "memory_error", "SPI device allocation failed");
        break;
    case spi::Result::timeout:
    case spi::Result::failed:
        be_raise(vm, "io_error", "the SPI bus cannot be started");
        break;
    }
}

int Init(bvm* const vm) {
    const auto config = configuration(vm, read_options(vm));
    // Let Berry allocate and root the GC object before allocating the native part.
    be_newcomobj(vm, nullptr, Destroy);
    auto* const value = new (std::nothrow) DeviceOwner;
    if (value == nullptr)
        be_raise(vm, "memory_error", "SPI device allocation failed");
    static_cast<bcommomobj*>(var_toobj(be_indexof(vm, -1)))->data = value;
    be_setmember(vm, 1, ".p");
    check_open(vm, spi::open(config, value->device));
    value->claim = {pins::OwnerKind::berry_spi, ++device_generation};
    if (!take_chip_select(value->claim, config.cs)) {
        close_device(*value);
        be_raise(vm, "configuration_error", "cs must be an Output Hi pin or a free pin");
    }
    be_return_nil(vm);
}

int Close(bvm* const vm) {
    if (auto* const value = owner(vm))
        close_device(*value);
    be_return_nil(vm);
}

spi::Device& open_device(bvm* const vm) {
    auto* const value = owner(vm);
    if (value == nullptr || value->device == nullptr)
        be_raise(vm, "io_error", "the SPI device is closed");
    return *value->device;
}

/** @brief Borrows a bytes argument; Berry keeps it in place while it is on the stack. */
spi::Segment sent(bvm* const vm, const int index) {
    spi::Segment segment{};
    segment.tx = static_cast<const std::uint8_t*>(be_tobytes(vm, index, &segment.size));
    return segment;
}

/** @brief Pushes the reply buffer of @p size bytes. */
std::uint8_t* push_reply(bvm* const vm, const std::size_t size) {
    std::size_t pushed{};
    const void* data = nullptr;
    if (size <= static_cast<std::size_t>(vm->bytesmaxsize)) {
        be_pushbytes(vm, nullptr, size);
        data = be_tobytes(vm, -1, &pushed);
    }
    if (data == nullptr || pushed != size)
        be_raise(vm, "memory_error", "SPI reply allocation failed");
    return static_cast<std::uint8_t*>(const_cast<void*>(data));
}

void run(bvm* const vm, spi::Device& device, const spi::Segment* const segments,
    const std::size_t count) {
    std::size_t size = 0;
    for (std::size_t index = 0; index < count; ++index)
        size += segments[index].size;
    if (size == 0U)
        return;
    const auto result = spi::transfer(device, segments, count);
    if (result == spi::Result::timeout)
        be_raise(vm, "timeout_error", "the SPI device is not ready");
    if (result != spi::Result::success)
        be_raise(vm, "io_error", "SPI transfer failed");
}

/** @brief `transfer(tx [, rx])`: returns the reply, in `rx` when given, which may be `tx`. */
int Transfer(bvm* const vm) {
    const int count = be_top(vm);
    if (count < 2 || count > 3 || !be_isbytes(vm, 2) || (count == 3 && !be_isbytes(vm, 3)))
        be_raise(vm, "type_error", "transfer(tx [, rx]) expects bytes");
    auto& device = open_device(vm);
    auto segment = sent(vm, 2);
    if (count == 3) {
        const auto reply = sent(vm, 3);
        be_getmember(vm, 3, ".size");
        const bool read_only = be_toint(vm, -1) == BYTES_SIZE_SOLIDIFIED;
        be_pop(vm, 1);
        if (read_only || reply.size != segment.size)
            be_raise(vm, "value_error", "rx must be writable and as long as tx");
        segment.rx = const_cast<std::uint8_t*>(reply.tx);
    } else {
        segment.rx = push_reply(vm, segment.size);
    }
    run(vm, device, &segment, 1);
    be_return(vm);
}

/** @brief `write(data [, more])`: sends both under one chip select and drops the reply. */
int Write(bvm* const vm) {
    const int count = be_top(vm);
    if (count < 2 || count > 3 || !be_isbytes(vm, 2) || (count == 3 && !be_isbytes(vm, 3)))
        be_raise(vm, "type_error", "write(data [, more]) expects bytes");
    auto& device = open_device(vm);
    const spi::Segment segments[]{sent(vm, 2), count == 3 ? sent(vm, 3) : spi::Segment{}};
    run(vm, device, segments, 2);
    be_return_nil(vm);
}

/** @brief `read(command, count)`: sends the command and returns the bytes that follow it. */
int Read(bvm* const vm) {
    if (be_top(vm) != 3 || !be_isbytes(vm, 2) || !be_isint(vm, 3))
        be_raise(vm, "type_error", "read(command, count) expects bytes and an integer");
    const auto count = be_toint(vm, 3);
    if (count < 0)
        be_raise(vm, "value_error", "count must not be negative");
    auto& device = open_device(vm);
    spi::Segment reply{};
    reply.size = static_cast<std::size_t>(count);
    reply.rx = push_reply(vm, reply.size);
    const spi::Segment segments[]{sent(vm, 2), reply};
    run(vm, device, segments, 2);
    be_return(vm);
}

} // namespace

#include "be_fixed_nm_class_spi_device.h"

namespace {

/** @brief Resolves `spi.device`; the class is constant, so an import takes no memory for it. */
int Member(bvm* const vm) {
    if (be_isstring(vm, 1) && std::strcmp(be_tostring(vm, 1), "device") == 0)
        be_pushntvclass(vm, &nm_class_spi_device);
    else
        be_getmodule(vm, "undefined");
    be_return(vm);
}

} // namespace

namespace newmota {

void install_spi_module(const Hardware* const view) {
    hardware = view;
}

void remove_spi_module() {
    hardware = nullptr;
}

} // namespace newmota

extern "C" {
be_native_module_attr_table(spi){be_native_module_function("member", Member)};
extern const bntvmodule_t be_native_module_spi = {
    "spi", spi_attrs, sizeof(spi_attrs) / sizeof(spi_attrs[0]), nullptr};
}
// clang-format off
/* @const_object_info_begin
class nm_class_spi_device (scope: global, name: device, depend: USE_BERRY_SPI) {
    .p, var
    init, func(Init)
    close, func(Close)
    transfer, func(Transfer)
    write, func(Write)
    read, func(Read)
}
@const_object_info_end */
// clang-format on
