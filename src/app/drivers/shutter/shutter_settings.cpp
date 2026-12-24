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
 * Record: magic (4), version (1), generation (4), mode (1), motor stop (2), frequency (2),
 * shutter count (1), button count (1), shutters, buttons and CRC-32 of everything before it,
 * all little endian. Its length follows the counts, so an unused shutter costs nothing.
 */
#include "drivers/shutter/shutter_internal.h"

#include "core/storage/filesystem.h"
#include "core/storage/record_slots.h"
#include "newmota/log.h"
#include "support/crc32.h"

#include <cstring>
#include <new>
#include <utility>

namespace newmota::shutter {
namespace {
constexpr RecordSlots kSlots{"/.newmota/shutter.a", "/.newmota/shutter.b"};
constexpr std::uint8_t kMagic[4]{'N', 'M', 'S', 'H'};
constexpr std::uint8_t kVersion = 1U;
constexpr std::size_t kGenerationAt = 5U;
constexpr std::size_t kHeaderSize = 16U;
constexpr std::size_t kShutterSize = 30U;
constexpr std::size_t kButtonSize = 18U;
constexpr std::size_t kCrcSize = 4U;
constexpr std::size_t kMaximumSize = kHeaderSize + kMaximumShutters * kShutterSize +
                                     kMaximumButtons * kButtonSize + kCrcSize;

std::uint8_t loaded_slot = kNoRecordSlot;
std::uint32_t loaded_generation;
std::uint32_t saved_crc; ///< Of the saved record without its generation.

/** @brief Writes little-endian fields. */
class Writer final {
  public:
    explicit Writer(std::uint8_t* const data) : data_(data) {}

    void u8(const std::uint32_t value) { data_[size_++] = static_cast<std::uint8_t>(value); }

    void u16(const std::uint32_t value) {
        u8(value);
        u8(value >> 8U);
    }

    void u32(const std::uint32_t value) {
        u16(value);
        u16(value >> 16U);
    }

    [[nodiscard]] std::size_t size() const { return size_; }

  private:
    std::uint8_t* data_;
    std::size_t size_{};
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

[[nodiscard]] std::size_t record_size(const std::uint8_t shutters, const std::uint8_t buttons) {
    return kHeaderSize + shutters * kShutterSize + buttons * kButtonSize + kCrcSize;
}

[[nodiscard]] std::uint32_t crc(const std::uint8_t* const data, const std::size_t size) {
    return support::crc32_finalize(support::crc32_update(support::kCrc32InitialState, data, size));
}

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

/** @brief Accepts records of this version and keeps the newest one. */
class Loader final : public RecordSlotReader {
  public:
    [[nodiscard]] bool check(const std::uint8_t, const std::uint8_t* const bytes,
        const std::size_t size, std::uint32_t& generation) override {
        if (size < kHeaderSize + kCrcSize || std::memcmp(bytes, kMagic, sizeof(kMagic)) != 0 ||
            bytes[4] != kVersion || bytes[14] > kMaximumShutters || bytes[15] > kMaximumButtons ||
            size != record_size(bytes[14], bytes[15]))
            return false;
        Reader stored(bytes + size - kCrcSize);
        if (stored.u32() != crc(bytes, size - kCrcSize))
            return false;
        Reader field(bytes + kGenerationAt);
        generation = field.u32();
        return true;
    }

    void keep(const std::uint8_t, const std::uint8_t* const bytes,
        const std::size_t size) override {
        // As save_settings() calculates it, with generation 0.
        constexpr std::uint8_t kNoGeneration[4]{};
        constexpr auto kContentAt = kGenerationAt + sizeof(kNoGeneration);
        auto sum = support::crc32_update(support::kCrc32InitialState, bytes, kGenerationAt);
        sum = support::crc32_update(sum, kNoGeneration, sizeof(kNoGeneration));
        sum = support::crc32_update(sum, bytes + kContentAt, size - kCrcSize - kContentAt);
        saved_crc = support::crc32_finalize(sum);
        Reader in(bytes + kContentAt);
        state.mode = static_cast<Mode>(in.u8());
        state.motor_stop = in.u16();
        state.frequency = in.u16();
        const auto shutters = in.u8();
        const auto buttons = in.u8();
        state.shutters.reset();
        state.buttons.reset();
        state.stored_shutters = state.stored_buttons = 0U;
        if ((shutters != 0U && !reserve_shutter(shutters)) ||
            (buttons != 0U && !reserve_button(buttons)))
            return;
        for (std::uint8_t i = 0U; i < shutters; ++i)
            decode(in, state.shutters[i].config);
        for (std::uint8_t i = 0U; i < buttons; ++i)
            decode(in, state.buttons[i]);
    }
};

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
    std::unique_ptr<std::uint8_t[]> buffer{new (std::nothrow) std::uint8_t[kMaximumSize]};
    if (!buffer) {
        AddLog(LogLevel::error, "SHT: Out of memory");
        return false;
    }
    Loader loader;
    const auto loaded = kSlots.load(buffer.get(), kMaximumSize, loader);
    loaded_slot = loaded.slot;
    loaded_generation = loaded.generation;
    if (!loaded.clean() || !loaded.readable())
        AddLog(LogLevel::error, "SHT: Settings file unreadable");
    return loaded.loaded();
}

bool save_settings() {
    const auto size = record_size(state.stored_shutters, state.stored_buttons);
    std::unique_ptr<std::uint8_t[]> buffer{new (std::nothrow) std::uint8_t[size]};
    if (!buffer) {
        AddLog(LogLevel::error, "SHT: Out of memory");
        return false;
    }
    std::memcpy(buffer.get(), kMagic, sizeof(kMagic));
    Writer out(buffer.get() + sizeof(kMagic));
    out.u8(kVersion);
    out.u32(0U);
    out.u8(static_cast<std::uint8_t>(state.mode));
    out.u16(state.motor_stop);
    out.u16(state.frequency);
    out.u8(state.stored_shutters);
    out.u8(state.stored_buttons);
    for (std::uint8_t i = 0U; i < state.stored_shutters; ++i)
        encode(out, state.shutters[i].config);
    for (std::uint8_t i = 0U; i < state.stored_buttons; ++i)
        encode(out, state.buttons[i]);
    const auto content = crc(buffer.get(), size - kCrcSize);
    if (loaded_slot != kNoRecordSlot && content == saved_crc)
        return true;
    const auto generation = next_generation(loaded_generation);
    Writer(buffer.get() + kGenerationAt).u32(generation);
    Writer(buffer.get() + size - kCrcSize).u32(crc(buffer.get(), size - kCrcSize));
    if (filesystem::ensure_directory("/.newmota") != filesystem::MutationResult::succeeded ||
        kSlots.write(loaded_slot, buffer.get(), size) != filesystem::MutationResult::succeeded) {
        AddLog(LogLevel::error, "SHT: Settings not saved");
        return false;
    }
    loaded_slot = RecordSlots::target(loaded_slot);
    loaded_generation = generation;
    saved_crc = content;
    return true;
}

} // namespace newmota::shutter
