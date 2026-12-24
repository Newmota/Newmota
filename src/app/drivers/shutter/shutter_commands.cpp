/*
  shutter_commands.cpp - the Shutter commands for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  Adapted from Tasmota xdrv_27_esp32_shutter.ino,
  Copyright (C) 2023-2024 Stefan Bode, Theo Arends
  SPDX-License-Identifier: GPL-3.0-or-later

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file shutter_commands.cpp
 * @brief Tasmota's Shutter commands, their index rules and replies.
 *
 * Input is read as Tasmota reads it: text after a number is ignored, and a value that a setting
 * does not take leaves it as it is, so the reply shows the present one.
 */
#include "drivers/shutter/shutter_internal.h"

#include "support/number.h"
#include "support/text.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <string_view>

namespace newmota::shutter {

#define NEWMOTA_SHUTTER_COMMANDS(X)                                                                \
    X(ShutterOpen)                                                                                 \
    X(ShutterClose)                                                                                \
    X(ShutterToggle)                                                                               \
    X(ShutterToggleDir)                                                                            \
    X(ShutterStop)                                                                                 \
    X(ShutterPosition)                                                                             \
    X(ShutterStopOpen)                                                                             \
    X(ShutterStopClose)                                                                            \
    X(ShutterStopToggle)                                                                           \
    X(ShutterStopToggleDir)                                                                        \
    X(ShutterStopPosition)                                                                         \
    X(ShutterChange)                                                                               \
    X(ShutterTilt)                                                                                 \
    X(ShutterTiltChange)                                                                           \
    X(ShutterSetPosition)                                                                          \
    X(ShutterSetClose)                                                                             \
    X(ShutterSetOpen)                                                                              \
    X(ShutterRelay)                                                                                \
    X(ShutterMode)                                                                                 \
    X(ShutterOpenDuration)                                                                         \
    X(ShutterCloseDuration)                                                                        \
    X(ShutterMotorDelay)                                                                           \
    X(ShutterMotorStop)                                                                            \
    X(ShutterSetHalfway)                                                                           \
    X(ShutterCalibration)                                                                          \
    X(ShutterTiltConfig)                                                                           \
    X(ShutterInvert)                                                                               \
    X(ShutterInvertWebButtons)                                                                     \
    X(ShutterLock)                                                                                 \
    X(ShutterOpenEndStopTime)                                                                      \
    X(ShutterCloseEndStopTime)                                                                     \
    X(ShutterStopRelay)                                                                            \
    X(ShutterPWMRange)                                                                             \
    X(ShutterFrequency)                                                                            \
    X(ShutterButton)

NEWMOTA_LISTED_COMMAND_TABLE(ShutterCommand, kShutterCommands, NEWMOTA_SHUTTER_COMMANDS);

namespace {
using Command = ShutterCommand;

[[nodiscard]] CommandStatus written(const bool success) {
    return success ? CommandStatus::handled : CommandStatus::failed;
}

[[nodiscard]] Shutter& at(const std::uint16_t number) {
    return state.shutters[number - 1U];
}

/** @brief Payload without a number, Tasmota's -99. */
constexpr std::int32_t kNoNumber = -99;

[[nodiscard]] unsigned digit(const char value) {
    const char lower = support::ascii_lower(value);
    return lower >= '0' && lower <= '9'   ? static_cast<unsigned>(lower - '0')
           : lower >= 'a' && lower <= 'f' ? static_cast<unsigned>(lower - 'a') + 10U
                                          : 16U;
}

/** @brief Reads the digits at the start of @p text and removes them; large values saturate. */
[[nodiscard]] std::int32_t take_digits(std::string_view& text, const unsigned base) {
    std::int64_t value = 0;
    for (; !text.empty() && digit(text.front()) < base; text.remove_prefix(1U))
        value = std::min<std::int64_t>(value * base + digit(text.front()), INT32_MAX);
    return static_cast<std::int32_t>(value);
}

[[nodiscard]] bool take_sign(std::string_view& text) {
    const bool negative = !text.empty() && text.front() == '-';
    if (negative || (!text.empty() && text.front() == '+'))
        text.remove_prefix(1U);
    return negative;
}

/** @brief The decimal number at the start of a field, 0 without one, as atoi(). */
[[nodiscard]] std::int32_t leading_decimal(std::string_view text) {
    text = support::trim_ascii(text);
    const bool negative = take_sign(text);
    const auto value = take_digits(text, 10U);
    return negative ? -value : value;
}

/** @brief The decimal fraction at the start of @p text, scaled; further decimals are dropped. */
[[nodiscard]] std::int32_t leading_fraction(std::string_view text, unsigned decimals) {
    text = support::trim_ascii(text);
    const bool negative = take_sign(text);
    std::int64_t value = take_digits(text, 10U);
    bool fraction = !text.empty() && text.front() == '.';
    if (fraction)
        text.remove_prefix(1U);
    for (; decimals != 0U; --decimals) {
        fraction = fraction && !text.empty() && digit(text.front()) < 10U;
        value = value * 10 + (fraction ? digit(text.front()) : 0U);
        if (fraction)
            text.remove_prefix(1U);
    }
    value = std::min<std::int64_t>(value, INT32_MAX);
    return static_cast<std::int32_t>(negative ? -value : value);
}

/** @brief The number Tasmota's command parser makes of a payload: a state word, or the decimal,
 * octal (0) or hexadecimal (0x) number at its start, otherwise kNoNumber.
 */
[[nodiscard]] std::int32_t number_in(std::string_view text) {
    struct Word final {
        const char* text;
        std::int32_t value;
    };

    constexpr Word kWords[] = {{"off", 0}, {"false", 0}, {"stop", 0}, {"celsius", 0}, {"down", 0},
        {"close", 0}, {"on", 1}, {"true", 1}, {"start", 1}, {"fahrenheit", 1}, {"user", 1},
        {"toggle", 2}, {"admin", 2}, {"blink", 3}, {"blinkoff", 4}, {"up", 100}, {"open", 100},
        {"all", 255}};
    text = support::trim_ascii(text);
    for (const auto& word : kWords)
        if (support::ascii_iequals(text, word.text))
            return word.value;
    const bool negative = take_sign(text);
    if (text.empty() || digit(text.front()) >= 10U)
        return kNoNumber;
    unsigned base = text.front() == '0' ? 8U : 10U;
    if (base == 8U && text.size() > 2U && support::ascii_lower(text[1]) == 'x' &&
        digit(text[2]) < 16U) {
        base = 16U;
        text.remove_prefix(2U);
    }
    const auto value = take_digits(text, base);
    return negative ? -value : value;
}

/** @brief One command with the shutter it names. */
struct Call final {
    const CommandRequest& request;
    CommandOutput& output;
    const char* name;
    std::uint16_t number; /**< One-based shutter, checked for commands that need one. */

    [[nodiscard]] Shutter& shutter() const { return at(number); }

    [[nodiscard]] bool query() const { return request.is_query(); }

    [[nodiscard]] std::int32_t payload() const { return number_in(request.payload); }

    [[nodiscard]] CommandStatus text(const char* const value) const {
        return written(output.format("{\"%s%u\":\"%s\"}", name, unsigned(number), value));
    }

    [[nodiscard]] CommandStatus integer(const int value) const {
        return written(output.format("{\"%s%u\":%d}", name, unsigned(number), value));
    }
};

/** @brief Takes the next field of a list, as strtok(); empty at the end. */
[[nodiscard]] std::string_view next_field(
    std::string_view& text, const std::string_view separators = " ,") {
    const auto begin = text.find_first_not_of(separators);
    if (begin == std::string_view::npos) {
        text = {};
        return {};
    }
    text.remove_prefix(begin);
    const auto field = text.substr(0U, text.find_first_of(separators));
    text.remove_prefix(field.size());
    return field;
}

/** @brief Reports the shutters a move command concerns: the one named, or all. */
[[nodiscard]] CommandStatus report(const Call& call) {
    const bool all = !call.request.has_index && call.query();
    if (!call.output.write("{"))
        return CommandStatus::failed;
    const auto first = static_cast<std::uint8_t>(all ? 0U : call.number - 1U);
    const auto last = all ? state.present : static_cast<std::uint8_t>(call.number);
    for (std::uint8_t i = first; i < last; ++i)
        if ((i != first && !call.output.write(",")) || !write_position(call.output, i))
            return CommandStatus::failed;
    return written(call.output.write("}"));
}

[[nodiscard]] bool locked(const Call& call) {
    return (call.shutter().config.options & kLock) != 0U;
}

[[nodiscard]] CommandStatus refuse_locked(const Call& call) {
    state.report_all = true;
    return call.text("Locked");
}

[[nodiscard]] CommandStatus move(
    const Call& call, const std::int32_t percent, const std::int16_t tilt = kNoTilt) {
    if (locked(call))
        return refuse_locked(call);
    request(call.shutter(), percent, tilt);
    return report(call);
}

[[nodiscard]] CommandStatus flip(const Call& call, const bool by_direction) {
    if (locked(call))
        return refuse_locked(call);
    toggle(call.shutter(), by_direction);
    return report(call);
}

[[nodiscard]] CommandStatus halt(const Call& call) {
    if (locked(call))
        return call.text("Locked");
    stop(call.shutter());
    return written(call.output.format("{\"%s\":\"Done\"}", call.name)); // No index, as in Tasmota.
}

/** @brief Positions from the serial port and HTTP commands are not inverted, as in Tasmota. */
[[nodiscard]] bool inverts(const Call& call) {
    return (call.shutter().config.options & kInvert) != 0U &&
           call.request.source != CommandSource::serial &&
           call.request.source != CommandSource::http;
}

[[nodiscard]] CommandStatus position(const Call& call) {
    if (locked(call))
        return refuse_locked(call);
    const auto text = support::trim_ascii(call.request.payload);
    const bool running = call.shutter().direction != 0;
    const auto is = [text](
                        const std::string_view word) { return support::ascii_iequals(text, word); };
    const bool stop_open = is("StopOpen");
    const bool stop_close = is("StopClose");
    if (is("Stop") || (running && (stop_open || stop_close)))
        return halt(call);
    if (is("Up") || is("Open") || stop_open)
        return move(call, 100);
    if (is("Down") || is("Close") || stop_close)
        return move(call, 0);
    if (is("Toggle") || is("ToggleDir"))
        return flip(call, is("ToggleDir"));
    std::int32_t percent = number_in(text);
    std::int32_t tilt = kNoTilt;
    if (text.size() >= 3U) { // "50,30"; from here on, other words count as 0.
        auto rest = text;
        auto field = next_field(rest, ",");
        if (!field.empty())
            percent = leading_decimal(field);
        field = next_field(rest, ",");
        if (!field.empty())
            tilt = static_cast<std::int8_t>(leading_decimal(field));
    }
    if (percent == kNoNumber)
        return move(call, kNoPercent, static_cast<std::int16_t>(tilt));
    percent = std::clamp<std::int32_t>(percent, 0, 100);
    return move(call, inverts(call) ? 100 - percent : percent, static_cast<std::int16_t>(tilt));
}

/** @brief ShutterChange: moves the target by a difference, in percent as shown. */
[[nodiscard]] CommandStatus change(const Call& call) {
    if (call.query())
        return CommandStatus::invalid;
    auto difference = std::clamp<std::int32_t>(call.payload(), -100, 100);
    auto& shutter = call.shutter();
    const std::int32_t target = to_percent(shutter.config, shutter.motion, shutter.target);
    if ((shutter.config.options & kInvert) != 0U)
        difference = -difference;
    return move(call, std::clamp<std::int32_t>(target + difference, 0, 100));
}

[[nodiscard]] CommandStatus slats(const Call& call, const bool relative) {
    auto& shutter = call.shutter();
    if (call.query())
        return relative ? call.integer(shutter.tilt_target) : move(call, kNoPercent);
    auto angle = std::clamp<std::int32_t>(call.payload(), -255, 255);
    if (relative)
        angle += shutter.tilt_target;
    if (angle == kNoNumber)
        return move(call, kNoPercent);
    if (!relative && angle >= 0 && support::trim_ascii(call.request.payload).size() > 3U) // A word.
        angle = shutter.config.tilt[angle == 0 ? kTiltClosed : kTiltOpen];
    angle = std::clamp<std::int32_t>(angle, -127, 127);
    return move(call, kNoPercent, static_cast<std::int16_t>(angle));
}

/** @brief Declares where the shutter stands, without moving it. */
[[nodiscard]] CommandStatus declare_position(const Call& call, std::int32_t percent) {
    auto& shutter = call.shutter();
    auto& config = shutter.config;
    halt_all();
    percent = shown(shutter, static_cast<std::uint8_t>(percent));
    shutter.real = shutter.start = shutter.target =
        std::min<std::int32_t>(to_real(config, shutter.motion, percent), shutter.motion.open_max);
    if (percent == 0 || percent == 100) {
        shutter.tilt = config.tilt[percent == 0 ? kTiltMinimum : kTiltMaximum];
        shutter.last_direction = percent == 0 ? -1 : 1;
    }
    shutter.tilt_target = shutter.tilt;
    config.position = static_cast<std::uint8_t>(percent);
    config.tilt_position = shutter.tilt;
    return save_settings() ? call.text("Reset") : CommandStatus::failed;
}

/** @brief Applies and stores a changed setting. */
[[nodiscard]] bool apply() {
    initialize_shutters();
    return save_settings();
}

[[nodiscard]] CommandStatus option(const Call& call, const std::uint8_t bit) {
    auto& options = call.shutter().config.options;
    if (!call.query()) {
        const auto value = call.payload();
        if (value == 0 || value == 1)
            options = static_cast<std::uint8_t>(value == 1 ? options | bit : options & ~bit);
        if (!save_settings())
            return CommandStatus::failed;
    }
    return call.integer((options & bit) != 0U ? 1 : 0);
}

[[nodiscard]] CommandStatus duration(const Call& call, std::uint16_t Config::* const field) {
    if (!call.query()) {
        halt_all();
        call.shutter().config.*field = static_cast<std::uint16_t>(
            std::clamp<std::int32_t>(leading_fraction(call.request.payload, 1U), 0, UINT16_MAX));
        if (!apply())
            return CommandStatus::failed;
    }
    const unsigned value = call.shutter().config.*field;
    return written(call.output.format(
        "{\"%s%u\":%u.%u}", call.name, unsigned(call.number), value / 10U, value % 10U));
}

[[nodiscard]] CommandStatus motor_delay(const Call& call) {
    auto& config = call.shutter().config;
    if (!call.query()) {
        halt_all();
        config.motor_delay = static_cast<std::int16_t>(std::clamp<std::int32_t>(
            leading_fraction(call.request.payload, 2U) / 5, INT16_MIN, INT16_MAX));
        if (!apply())
            return CommandStatus::failed;
    }
    const int value = config.motor_delay * 5;
    const unsigned size = static_cast<unsigned>(value < 0 ? -value : value);
    return written(call.output.format("{\"%s%u\":%s%u.%02u}", call.name, unsigned(call.number),
        value < 0 ? "-" : "", size / 100U, size % 100U));
}

[[nodiscard]] CommandStatus halfway(const Call& call) {
    auto& config = call.shutter().config;
    const auto inverted = [&config](const std::uint32_t value) {
        return (config.options & kInvert) != 0U ? 100U - value : value;
    };
    const auto payload = call.payload();
    if (payload >= 0 && payload <= 100) {
        const auto value = inverted(static_cast<std::uint32_t>(payload));
        halt_all();
        config.halfway = static_cast<std::uint8_t>(value);
        config.calibration.fill(0);
        if (value == config.position)
            config.position = 50U;
        if (!apply())
            return CommandStatus::failed;
    }
    return call.integer(static_cast<int>(inverted(config.halfway)));
}

/** @brief Stores the measured opening at 30, 50, 70, 90 and 100 % of the way, in any unit.
 * As in Tasmota, reading ends at the first value that does not rise. The values from there on
 * stay those of the last command for any shutter, at first the percentages themselves.
 */
[[nodiscard]] CommandStatus calibration(const Call& call) {
    auto& config = call.shutter().config;
    auto& factor = config.calibration;
    if (call.query()) {
        std::array<char, 40> values{};
        (void)std::snprintf(values.data(), values.size(), "%d %d %d %d %d", int(factor[0]),
            int(factor[1]), int(factor[2]), int(factor[3]), int(factor[4]));
        return call.text(values.data());
    }
    auto& measured = state.measured;
    auto text = call.request.payload;
    for (std::size_t i = 0U; i < measured.size(); ++i) {
        const auto value = leading_decimal(next_field(text)); // 0 at the end of the list.
        if (value <= (i == 0U ? 0 : measured[i - 1U]) || value > 30000)
            break;
        measured[i] = static_cast<std::uint16_t>(value);
    }
    halt_all();
    // A factor that becomes 0 selects the linear default in derive().
    for (std::size_t i = 0U; i < measured.size(); ++i)
        factor[i] = static_cast<std::int16_t>(divide_round(measured[i] * 1000LL, measured[4]));
    config.halfway = 50U;
    if (!apply())
        return CommandStatus::failed;
    return written(call.output.format("{\"%s%u\":", call.name, unsigned(call.number)) &&
                   call.output.json_string(call.request.payload) && call.output.write("}"));
}

[[nodiscard]] CommandStatus tilt_config(const Call& call) {
    auto& tilt = call.shutter().config.tilt;
    if (!call.query()) {
        halt_all();
        auto text = call.request.payload;
        for (auto& value : tilt) {
            const auto field = next_field(text);
            if (field.empty())
                break;
            value = static_cast<std::int8_t>(leading_decimal(field));
        }
        if (tilt[kTiltDuration] < 0)
            tilt[kTiltDuration] = 127;
        if (!apply())
            return CommandStatus::failed;
    }
    std::array<char, 32> values{};
    (void)std::snprintf(values.data(), values.size(), "%d %d %d %d %d", int(tilt[0]), int(tilt[1]),
        int(tilt[2]), int(tilt[3]), int(tilt[4]));
    return call.text(values.data());
}

[[nodiscard]] CommandStatus pwm_range(const Call& call) {
    auto& config = call.shutter().config;
    if (!call.query()) {
        halt_all();
        auto text = call.request.payload;
        for (auto* const duty : {&config.pwm_closed, &config.pwm_open}) {
            const auto value = static_cast<std::uint16_t>(leading_decimal(next_field(text)));
            if (value == 0U || value > 1023U)
                break;
            *duty = value;
        }
        if (!apply())
            return CommandStatus::failed;
    }
    std::array<char, 40> values{};
    (void)std::snprintf(values.data(), values.size(), "SHT %u: pwmmin:%u pwmmax:%u",
        unsigned(call.number), unsigned(config.pwm_closed), unsigned(config.pwm_open));
    return call.text(values.data());
}

[[nodiscard]] CommandStatus relay(const Call& call) {
    const bool all = !call.request.has_index && call.query();
    const auto value = call.payload();
    if (value >= 0 && value <= 32 && call.number <= kMaximumShutters) {
        if (value != 0 && !reserve_shutter(static_cast<std::uint8_t>(call.number)))
            return CommandStatus::failed;
        if (call.number <= state.stored_shutters) {
            if (call.number == 1U && at(1U).config.relay == 0U && state.mode == Mode::undefined)
                state.mode = Mode::autoconfigure;
            halt_all();
            at(call.number).config.relay = static_cast<std::uint8_t>(value);
            if (!apply())
                return CommandStatus::failed;
        }
    }
    if (!call.output.write("{"))
        return CommandStatus::failed;
    const std::uint32_t first = all ? 1U : call.number;
    const std::uint32_t last = all ? state.present : call.number;
    for (std::uint32_t i = first; i <= last; ++i)
        if (!call.output.format("%s\"%s%u\":%u", i != first ? "," : "", call.name, unsigned(i),
                i <= state.stored_shutters ? unsigned(state.shutters[i - 1U].config.relay) : 0U))
            return CommandStatus::failed;
    return written(call.output.write("}"));
}

/** @brief ShutterMode, ShutterMotorStop and ShutterFrequency apply to all shutters. */
[[nodiscard]] CommandStatus global(const Call& call, const Command command) {
    if (call.request.has_index && command != Command::ShutterFrequency)
        return CommandStatus::invalid; // As in Tasmota.
    const auto value = call.payload();
    bool accepted = false;
    if (command == Command::ShutterMode) {
        accepted = value >= 0 && value <= 8;
        if (accepted) {
            const auto mode = static_cast<Mode>(value);
            if (!mode_supported(mode)) // 6 and 8 drive nothing, 4 and 5 need PWM and counters.
                return CommandStatus::invalid;
            halt_all();
            state.mode = mode;
        }
    } else if (command == Command::ShutterMotorStop) {
        accepted = value >= 0;
        if (accepted)
            state.motor_stop = static_cast<std::uint16_t>(value);
    } else {
        accepted = value > 0 && value <= 20000;
        if (accepted) {
            halt_all();
            state.frequency = static_cast<std::uint16_t>(value);
        }
    }
    if (accepted && !apply())
        return CommandStatus::failed;
    return written(call.output.format("{\"%s\":%u}", call.name,
        command == Command::ShutterMode        ? unsigned(state.mode)
        : command == Command::ShutterMotorStop ? unsigned(state.motor_stop)
                                               : unsigned(state.frequency)));
}

/** @brief Reads the number after the first sign of "++10" or "--10"; 0 beyond @p limit. */
[[nodiscard]] std::int8_t difference_in(const std::string_view text, const std::int32_t limit) {
    const auto value = leading_decimal(text.substr(1U));
    return static_cast<std::int8_t>(value >= -limit && value <= limit ? value : 0);
}

[[nodiscard]] bool is_sign(const std::string_view text, const std::size_t at) {
    return at < text.size() && (text[at] == '+' || text[at] == '-');
}

/** @brief Reads one ShutterButton action: <position>[/<tilt>]. Other text counts as 0. */
[[nodiscard]] PressAction parse_action(std::string_view text) {
    PressAction action{};
    const auto position = next_field(text, "/");
    if (position.empty())
        return action;
    if (position.front() == 't') {
        action.position = PressAction::kToggle;
    } else if (!is_sign(position, 0U)) {
        const auto value = leading_decimal(position);
        action.position = static_cast<std::int8_t>(value <= PressAction::kToggle ? value : 0);
    } else if (is_sign(position, 1U)) {
        action.position_change = difference_in(position, 100);
    }
    const auto tilt = next_field(text, "/");
    if (tilt.empty() || tilt == "-")
        return action;
    if (tilt.front() == 't') {
        action.tilt = PressAction::kTiltRelative;
    } else if (is_sign(tilt, 0U) && is_sign(tilt, 1U)) {
        action.tilt = PressAction::kTiltRelative;
        action.tilt_change = difference_in(tilt, 90);
    } else {
        const auto value = leading_decimal(tilt);
        action.tilt = static_cast<std::int8_t>(value >= INT8_MIN && value <= INT8_MAX ? value : 0);
    }
    return action;
}

/** @brief Reads the four actions and five MQTT fields that follow the button number. */
[[nodiscard]] Button parse_button(std::string_view text) {
    constexpr std::int8_t kStay = PressAction::kRelative;

    struct Preset final {
        std::string_view name;
        std::array<std::int8_t, 4> positions;
    };

    constexpr std::array<Preset, 4> kPresets{{{"up", {100, 50, 75, 100}}, {"down", {0, 50, 25, 0}},
        {"updown", {100, 0, 50, kStay}}, {"toggle", {PressAction::kToggle, 50, kStay, kStay}}}};
    Button button{};
    bool preset = false;
    for (std::size_t i = 0U; i < 9U; ++i) {
        const auto field = next_field(text);
        if (field.empty())
            break;
        if (i == 0U) {
            const auto found = std::find_if(kPresets.begin(), kPresets.end(),
                [field](const Preset& item) { return support::ascii_iequals(item.name, field); });
            preset = found != kPresets.end();
            if (preset) {
                for (std::size_t j = 0U; j < button.actions.size(); ++j)
                    button.actions[j].position = found->positions[j];
                continue;
            }
        }
        if (i < 4U) {
            button.actions[i] = parse_action(field);
            if (preset) // As in Tasmota, a preset has no slat angles.
                button.actions[i].tilt = kNoTilt;
        } else if (leading_decimal(field) == 1) {
            if (i < 8U)
                button.actions[i - 4U].broadcast = true;
            else
                button.broadcast_all = true;
        }
    }
    return button;
}

[[nodiscard]] bool write_action(CommandOutput& output, const PressAction& action) {
    const bool success = action.position == PressAction::kToggle ? output.write(" t")
                         : action.position >= 0 ? output.format(" %d", int(action.position))
                         : action.position_change == 0
                             ? output.write(" -")
                             : output.format(action.position_change > 0 ? " ++%d" : " -%d",
                                   int(action.position_change));
    if (action.tilt == kNoTilt)
        return success;
    if (action.tilt != PressAction::kTiltRelative)
        return success && output.format("/%d", int(action.tilt));
    return success &&
           (action.tilt_change == 0 ? output.write("/t")
                                    : output.format(action.tilt_change > 0 ? "/++%d" : "/-%d",
                                          int(action.tilt_change)));
}

/** @brief ShutterButton<shutter> <button> <actions>; button 0 or - frees all of the shutter. */
[[nodiscard]] CommandStatus buttons(const Call& call) {
    if (call.number > kMaximumShutters)
        return CommandStatus::invalid;
    const auto shutter = static_cast<std::uint8_t>(call.number - 1U);
    if (!call.query()) {
        auto text = call.request.payload;
        const auto field = next_field(text);
        const auto number = is_sign(field, 0U) ? 0 : leading_decimal(field);
        if (number == 0 && !field.empty()) {
            for (std::uint8_t i = 0U; i < state.stored_buttons; ++i)
                if (state.buttons[i].shutter == shutter)
                    state.buttons[i] = {};
        } else if (number > 0 && number <= kMaximumButtons) {
            if (!reserve_button(static_cast<std::uint8_t>(number)))
                return CommandStatus::failed;
            auto& button = state.buttons[number - 1];
            button = parse_button(text);
            button.enabled = true;
            button.shutter = shutter;
        }
        if (!save_settings())
            return CommandStatus::failed;
    }
    bool success = call.output.format("{\"%s%u\":\"", call.name, unsigned(call.number));
    bool any = false;
    for (std::uint8_t i = 0U; i < state.stored_buttons && success; ++i) {
        const auto& button = state.buttons[i];
        if (!button.enabled || button.shutter != shutter)
            continue;
        success = call.output.format(any ? "|%u" : "%u", i + 1U);
        any = true;
        for (const auto& action : button.actions)
            success = success && write_action(call.output, action);
        for (const auto& action : button.actions)
            success = success && call.output.write(action.broadcast ? " 1" : " -");
        success = success && call.output.write(button.broadcast_all ? " 1" : " -");
    }
    return written(success && (any || call.output.write("-")) && call.output.write("\"}"));
}

[[nodiscard]] CommandStatus run(const Command command, const Call& call) {
    const bool running = call.shutter().direction != 0;
    switch (command) {
    case Command::ShutterOpen:
        return move(call, 100);
    case Command::ShutterClose:
        return move(call, 0);
    case Command::ShutterToggle:
        return flip(call, false);
    case Command::ShutterToggleDir:
        return flip(call, true);
    case Command::ShutterStop:
        return halt(call);
    case Command::ShutterPosition:
        return position(call);
    case Command::ShutterStopOpen:
        return running ? halt(call) : move(call, 100);
    case Command::ShutterStopClose:
        return running ? halt(call) : move(call, 0);
    case Command::ShutterStopToggle:
        return running ? halt(call) : flip(call, false);
    case Command::ShutterStopToggleDir:
        return running ? halt(call) : flip(call, true);
    case Command::ShutterStopPosition:
        return running ? halt(call) : position(call);
    case Command::ShutterChange:
        return change(call);
    case Command::ShutterTilt:
        return slats(call, false);
    case Command::ShutterTiltChange:
        return slats(call, true);
    case Command::ShutterSetPosition: // Without a number it is 0, as in Tasmota.
        return declare_position(call, std::clamp<std::int32_t>(call.payload(), 0, 100));
    case Command::ShutterSetClose:
        return declare_position(call, 0);
    case Command::ShutterSetOpen:
        return declare_position(call, 100);
    case Command::ShutterOpenDuration:
        return duration(call, &Config::open_time);
    case Command::ShutterCloseDuration:
        return duration(call, &Config::close_time);
    case Command::ShutterMotorDelay:
        return motor_delay(call);
    case Command::ShutterSetHalfway:
        return halfway(call);
    case Command::ShutterCalibration:
        return calibration(call);
    case Command::ShutterTiltConfig:
        return tilt_config(call);
    case Command::ShutterInvert:
        return option(call, kInvert);
    case Command::ShutterInvertWebButtons:
        return option(call, kInvertWebButtons);
    case Command::ShutterLock:
        return option(call, kLock);
    case Command::ShutterOpenEndStopTime:
        return option(call, kOpenEndStop);
    case Command::ShutterCloseEndStopTime:
        return option(call, kCloseEndStop);
    case Command::ShutterStopRelay:
        return option(call, kStopRelay);
    case Command::ShutterPWMRange:
        return pwm_range(call);
    case Command::ShutterRelay:
    case Command::ShutterMode:
    case Command::ShutterMotorStop:
    case Command::ShutterFrequency:
    case Command::ShutterButton:
    case Command::count_:
        break;
    }
    return CommandStatus::unknown;
}

/** @brief Loads the settings at the first command after SetOption80 1, as Tasmota does, so that
 * Interlock may be set before the mode is chosen. A new shutter gets relay 1.
 */
[[nodiscard]] bool load_once() {
    if (state.loaded)
        return true;
    (void)load_settings();
    if (!reserve_shutter(1U))
        return false;
    if (state.shutters[0].config.relay == 0U)
        state.shutters[0].config.relay = 1U;
    state.loaded = true;
    initialize_shutters();
    return true;
}
} // namespace

CommandStatus command(const CommandRequest& request, CommandOutput& output) {
    if (!state.enabled)
        return CommandStatus::unknown;
    const auto command = find_command<Command>(kShutterCommands, request.name);
    if (command == Command::count_)
        return CommandStatus::unknown;
    if (!load_once())
        return CommandStatus::failed;
    Call call{request, output, command_table_name(kShutterCommands, command), request.index};
    if (command == Command::ShutterMode || command == Command::ShutterMotorStop ||
        command == Command::ShutterFrequency)
        return global(call, command);

    // "ShutterOpen 2" names the shutter in the payload.
    const bool opens = command == Command::ShutterOpen || command == Command::ShutterClose ||
                       command == Command::ShutterStopOpen || command == Command::ShutterStopClose;
    const bool toggles =
        command == Command::ShutterToggle || command == Command::ShutterToggleDir ||
        command == Command::ShutterStopToggle || command == Command::ShutterStopToggleDir;
    const auto named = call.payload();
    if (named != kNoNumber &&
        ((toggles && request.index == 1U) ||
            (!request.has_index && (opens || command == Command::ShutterStop)))) {
        const bool exists = named > 0 && named <= state.present;
        if (exists)
            call.number = static_cast<std::uint16_t>(named);
        else if (command != Command::ShutterStop)
            return CommandStatus::invalid;
        else if (state.present != 0U) // Tasmota stops nothing and still says so.
            return written(output.format("{\"%s\":\"Done\"}", call.name));
    }

    const bool all = call.number == 0U; // Index 0 names every shutter.
    const auto last = all ? std::uint16_t{state.present} : call.number;
    if (all)
        call.number = 1U;
    if (command == Command::ShutterRelay || command == Command::ShutterButton)
        return command == Command::ShutterRelay ? relay(call) : buttons(call);
    if (last == 0U || last > state.present)
        return CommandStatus::invalid;
    for (; call.number < last; ++call.number) {
        CommandOutput discard{[](void*, std::string_view) { return true; }, nullptr};
        const auto status = run(command, {request, discard, call.name, call.number});
        if (status != CommandStatus::handled)
            return status;
        if (state.present < last)
            return CommandStatus::failed;
        if (call.shutter().direction != 0)
            call.shutter().report = true;
    }
    return run(command, call);
}

} // namespace newmota::shutter
