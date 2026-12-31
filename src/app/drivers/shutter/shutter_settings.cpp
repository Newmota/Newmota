/*
  shutter_settings.cpp - stored shutter settings for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file shutter_settings.cpp
 * @brief Loads and saves `/.newmota/shutter.a`/`.b`.
 *
 * Payload: mode (1), motor stop (2), frequency (2), shutter count (1), button count (1), shutters
 * and buttons, all little endian. Its length follows the counts, so an unused shutter costs
 * nothing.
 */
#include "drivers/shutter/shutter_internal.h"

#include "core/storage/record_file.h"
#include "newmota/log.h"

#include <new>
#include <utility>

namespace newmota::shutter {
namespace {
constexpr std::size_t kFixedSize = 7U;
constexpr std::size_t kShutterSize = 30U;
constexpr std::size_t kButtonSize = 18U;

[[nodiscard]] constexpr std::size_t payload_size(
    const std::uint8_t shutters, const std::uint8_t buttons) {
    return kFixedSize + shutters * kShutterSize + buttons * kButtonSize;
}

constexpr RecordSpec kSpec{"/.newmota/shutter.a", {'N', 'M', 'S', 'H'}, 1, RecordClass::config, 0,
    [](const std::uint8_t* const payload, const std::size_t size, void*) {
        return size >= kFixedSize && payload[5] <= kMaximumShutters &&
               payload[6] <= kMaximumButtons && size == payload_size(payload[5], payload[6]);
    }};
OwnedRecord file{kSpec};

/** @brief Writes little-endian fields. */
class Writer final {
  public:
    explicit Writer(std::uint8_t* const data) : data_(data) {}

    void u8(const std::uint32_t value) { *data_++ = static_cast<std::uint8_t>(value); }

    void u16(const std::uint32_t value) {
        u8(value);
        u8(value >> 8U);
    }

    void u32(const std::uint32_t value) {
        u16(value);
        u16(value >> 16U);
    }

  private:
    std::uint8_t* data_;
};

/** @brief Reads little-endian fields of a record whose length was checked. */
class Reader final {
  public:
    explicit Reader(const std::uint8_t* const data) : data_(data) {}

    [[nodiscard]] std::uint8_t u8() { return *data_++; }

    [[nodiscard]] std::int8_t i8() { return static_cast<std::int8_t>(u8()); }

    [[nodiscard]] std::uint16_t u16() {
        const std::uint32_t low = u8();
        return static_cast<std::uint16_t>(low | static_cast<std::uint32_t>(u8()) << 8U);
    }

    [[nodiscard]] std::uint32_t u32() {
        const std::uint32_t low = u16();
        return low | static_cast<std::uint32_t>(u16()) << 16U;
    }

  private:
    const std::uint8_t* data_;
};

void encode(Writer& out, const Config& config) {
    for (const auto value : config.calibration)
        out.u16(static_cast<std::uint16_t>(value));
    for (const auto value : config.tilt)
        out.u8(static_cast<std::uint8_t>(value));
    out.u8(static_cast<std::uint8_t>(config.tilt_position));
    out.u16(config.open_time);
    out.u16(config.close_time);
    out.u16(config.pwm_closed);
    out.u16(config.pwm_open);
    out.u16(static_cast<std::uint16_t>(config.motor_delay));
    out.u8(config.options);
    out.u8(config.halfway);
    out.u8(config.position);
    out.u8(config.relay);
}

void decode(Reader& in, Config& config) {
    for (auto& value : config.calibration)
        value = static_cast<std::int16_t>(in.u16());
    for (auto& value : config.tilt)
        value = in.i8();
    config.tilt_position = in.i8();
    config.open_time = in.u16();
    config.close_time = in.u16();
    config.pwm_closed = in.u16();
    config.pwm_open = in.u16();
    config.motor_delay = static_cast<std::int16_t>(in.u16());
    config.options = in.u8();
    config.halfway = in.u8();
    config.position = in.u8();
    config.relay = in.u8();
}

void encode(Writer& out, const Button& button) {
    std::uint32_t flags = button.enabled ? 1U : 0U;
    flags |= button.broadcast_all ? 2U : 0U;
    for (std::size_t i = 0U; i < button.actions.size(); ++i)
        flags |= button.actions[i].broadcast ? 4U << i : 0U;
    out.u8(flags);
    out.u8(button.shutter);
    for (const auto& action : button.actions) {
        out.u8(static_cast<std::uint8_t>(action.position));
        out.u8(static_cast<std::uint8_t>(action.tilt));
        out.u8(static_cast<std::uint8_t>(action.position_change));
        out.u8(static_cast<std::uint8_t>(action.tilt_change));
    }
}

void decode(Reader& in, Button& button) {
    const std::uint32_t flags = in.u8();
    button.enabled = (flags & 1U) != 0U;
    button.broadcast_all = (flags & 2U) != 0U;
    button.shutter = in.u8();
    for (std::size_t i = 0U; i < button.actions.size(); ++i) {
        auto& action = button.actions[i];
        action.position = in.i8();
        action.tilt = in.i8();
        action.position_change = in.i8();
        action.tilt_change = in.i8();
        action.broadcast = (flags & (4U << i)) != 0U;
    }
}

/** @brief Replaces @p items by a longer array with the same first entries. */
template <typename Item>
[[nodiscard]] bool grow(
    std::unique_ptr<Item[]>& items, std::uint8_t& count, const std::uint8_t number) {
    if (number <= count)
        return true;
    std::unique_ptr<Item[]> next{new (std::nothrow) Item[number]{}};
    if (!next) {
        AddLog(LogLevel::error, "SHT: Out of memory");
        return false;
    }
    for (std::uint8_t i = 0U; i < count; ++i)
        next[i] = items[i];
    items = std::move(next);
    count = number;
    return true;
}
} // namespace

bool reserve_shutter(const std::uint8_t number) {
    return grow(state.shutters, state.stored_shutters, number);
}

bool reserve_button(const std::uint8_t number) {
    return grow(state.buttons, state.stored_buttons, number);
}

bool load_settings() {
    const auto loaded = file.load();
    if (loaded.state != RecordState::loaded && loaded.state != RecordState::absent)
        AddLog(LogLevel::error, "SHT: Settings file damaged or unreadable");
    if (loaded.payload() == nullptr)
        return false;
    Reader in(loaded.payload());
    state.mode = static_cast<Mode>(in.u8());
    state.motor_stop = in.u16();
    state.frequency = in.u16();
    const auto shutters = in.u8();
    const auto buttons = in.u8();
    state.shutters.reset();
    state.buttons.reset();
    state.stored_shutters = state.stored_buttons = 0U;
    if ((shutters != 0U && !reserve_shutter(shutters)) ||
        (buttons != 0U && !reserve_button(buttons))) {
        state.shutters.reset(); // Nothing to save over the stored settings.
        state.stored_shutters = 0U;
        return false;
    }
    for (std::uint8_t i = 0U; i < shutters; ++i)
        decode(in, state.shutters[i].config);
    for (std::uint8_t i = 0U; i < buttons; ++i)
        decode(in, state.buttons[i]);
    return true;
}

bool save_settings() {
    const auto size = payload_size(state.stored_shutters, state.stored_buttons);
    std::unique_ptr<std::uint8_t[]> record{
        new (std::nothrow) std::uint8_t[kRecordHeaderSize + size]};
    if (!record) {
        AddLog(LogLevel::error, "SHT: Out of memory");
        return false;
    }
    Writer out(record.get() + kRecordHeaderSize);
    out.u8(static_cast<std::uint8_t>(state.mode));
    out.u16(state.motor_stop);
    out.u16(state.frequency);
    out.u8(state.stored_shutters);
    out.u8(state.stored_buttons);
    for (std::uint8_t i = 0U; i < state.stored_shutters; ++i)
        encode(out, state.shutters[i].config);
    for (std::uint8_t i = 0U; i < state.stored_buttons; ++i)
        encode(out, state.buttons[i]);
    if (file.save(record.get(), size))
        return true;
    AddLog(LogLevel::error, "SHT: Settings not saved");
    return false;
}

} // namespace newmota::shutter
