/*
  shutter_buttons.cpp - buttons that control shutters for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  Adapted from Tasmota xdrv_27_esp32_shutter.ino,
  Copyright (C) 2023-2024 Stefan Bode, Theo Arends
  SPDX-License-Identifier: GPL-3.0-or-later

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file shutter_buttons.cpp
 * @brief ShutterButton: presses, holding and MQTT group messages.
 */
#include "drivers/shutter/shutter_internal.h"

#include <algorithm>

namespace newmota::shutter {
namespace {
[[nodiscard]] Button* assigned(const std::uint8_t instance) {
    if (instance == 0U || instance > state.stored_buttons)
        return nullptr;
    auto& button = state.buttons[instance - 1U];
    return button.enabled && button.shutter < state.present ? &button : nullptr;
}

/** @brief Whether another button of the shutter was held for more than half as long. */
[[nodiscard]] bool other_held(const std::uint8_t instance, const std::uint8_t shutter) {
    const auto held = state.power->button_held_milliseconds(instance);
    for (std::uint8_t i = 1U; i <= state.stored_buttons; ++i) {
        const auto* const other = i == instance ? nullptr : assigned(i);
        if (other != nullptr && other->shutter == shutter) {
            const auto time = state.power->button_held_milliseconds(i);
            if (time != 0U && time > held / 2U)
                return true;
        }
    }
    return false;
}

/** @brief Whether a shutter has only one button. */
[[nodiscard]] bool only_button(const std::uint8_t shutter) {
    std::uint8_t count = 0U;
    for (std::uint8_t i = 1U; i <= state.stored_buttons; ++i) {
        const auto* const button = assigned(i);
        if (button != nullptr && button->shutter == shutter)
            ++count;
    }
    return count == 1U;
}

/** @brief Forgets the presses of all buttons of one shutter. */
void clear_presses(const std::uint8_t shutter) {
    std::uint32_t mask = 0U;
    for (std::uint8_t i = 1U; i <= state.stored_buttons; ++i) {
        const auto* const button = assigned(i);
        if (button != nullptr && button->shutter == shutter)
            mask |= 1U << (i - 1U);
    }
    state.power->clear_button_presses(mask);
}

/** @brief Moves the shutter as one ShutterButton action says. */
void act(const Button& button, const PressAction& action) {
    auto& shutter = state.shutters[button.shutter];
    const auto& config = shutter.config;
    if ((config.options & kLock) != 0U) {
        state.report_all = true;
        return;
    }
    if (action.position == PressAction::kToggle) {
        toggle(shutter, false);
        shutter.report = true;
        return;
    }
    const bool inverted = (config.options & kInvert) != 0U;
    const std::int32_t present = percent_now(shutter);
    std::int32_t percent = present;
    if (action.position >= 0) // ShutterButton also takes 101, which is 100.
        percent =
            std::clamp<std::int32_t>(inverted ? 100 - action.position : action.position, 0, 100);
    else
        percent = std::clamp<std::int32_t>(
            present + (inverted ? -action.position_change : action.position_change), 0, 100);
    std::int16_t tilt = action.tilt;
    if (action.tilt == PressAction::kTiltRelative)
        tilt = static_cast<std::int16_t>(shutter.tilt + action.tilt_change);
    else if (action.tilt == kNoTilt && percent == present && (percent == 0 || percent == 100))
        tilt = config.tilt[percent == 0 ? kTiltMinimum : kTiltMaximum]; // Presses on at an end.
    request(shutter, percent, tilt);
    shutter.report = true;
}

/** @brief The position that other devices of the group are to take. */
[[nodiscard]] std::uint8_t broadcast_position(const Button& button, const PressAction& action) {
    auto& shutter = state.shutters[button.shutter];
    if (action.position >= 0 && action.position <= 100)
        return static_cast<std::uint8_t>(action.position);
    return shown(shutter, to_percent(shutter.config, shutter.motion, shutter.target));
}
} // namespace

bool button_assigned(const std::uint8_t instance) {
    return assigned(instance) != nullptr;
}

bool button_released(const std::uint8_t instance, const std::uint8_t pending) {
    const auto* const button = assigned(instance);
    if (button == nullptr)
        return false;
    auto& shutter = state.shutters[button->shutter];
    if (pending != 0U && other_held(instance, button->shutter))
        shutter.both_buttons = true;
    // A held button that sends its position to a group leaves the shutter running.
    if (button->actions[3].broadcast || shutter.direction == 0)
        return false;
    if ((shutter.config.options & kLock) == 0U)
        stop(shutter);
    return true;
}

bool button_pressed(const std::uint8_t instance, std::uint8_t& count, const bool held) {
    const auto* const button = assigned(instance);
    if (button == nullptr)
        return false;
    auto& shutter = state.shutters[button->shutter];
    const bool both = shutter.both_buttons || other_held(instance, button->shutter);
    if (held && !both && shutter.direction != 0)
        return true; // The release will stop it.
    if (held)
        count = both ? 0U : 4U;
    if (count > 4U) {
        // Tasmota's xdrv_27_shutter.ino opens the Wi-Fi setup after five to seven presses of both
        // buttons together or of the only one.
        if (count > 7U || (!both && !only_button(button->shutter)))
            return false;
        state.power->start_wifi_setup();
        shutter.both_buttons = false;
        count = 0U;
        clear_presses(button->shutter);
        return true;
    }
    state.button_shutter = static_cast<std::uint8_t>(button->shutter + 1U);
    state.button_number = both ? 0U : instance;
    state.button_count = count;
    if (!both && count != 0U) {
        const auto& action = button->actions[count - 1U];
        act(*button, action);
        if (action.broadcast) {
            state.broadcast_position = broadcast_position(*button, action);
            for (std::uint8_t i = 0U; i < state.present; ++i)
                if ((i == button->shutter || button->broadcast_all) &&
                    (state.shutters[i].config.options & kLock) == 0U)
                    state.broadcast_shutters |= static_cast<std::uint16_t>(1U << i);
        }
    }
    shutter.both_buttons = false;
    count = 0U;
    clear_presses(button->shutter);
    return true;
}

} // namespace newmota::shutter
