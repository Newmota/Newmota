/*
  shutter.h - shutter and blind control for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  Adapted from Tasmota xdrv_27_esp32_shutter.ino,
  Copyright (C) 2023-2024 Stefan Bode, Theo Arends
  SPDX-License-Identifier: GPL-3.0-or-later

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file shutter.h
 * @brief Shutters on relays, a stepper or a servo, as Tasmota's xdrv_27_esp32_shutter.
 *
 * SetOption80 enables the driver. Without it, or without a ShutterRelay, nothing is allocated.
 * Everything runs on the main loop. A move is a small state machine that poll() advances, so no
 * call here waits for the motor stop time, the direction relay or a speed ramp.
 */
#pragma once

#include "core/command/command.h"
#include "services/power/power_service.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace newmota {
class Settings;
} // namespace newmota

namespace newmota::shutter {

inline constexpr std::uint8_t kMaximumShutters = 16U;
inline constexpr std::uint8_t kMaximumButtons = 32U;

/** @brief Option bits of a shutter, as Tasmota stores and prints them. */
enum Option : std::uint8_t {
    kInvert = 1U,
    kLock = 2U,
    kOpenEndStop = 4U,
    kInvertWebButtons = 8U,
    kStopRelay = 16U,
    kCloseEndStop = 32U,
};

/** @brief State of one shutter for other services; positions are not inverted. */
struct View final {
    std::uint8_t relay{};      /**< One-based first relay. */
    std::uint8_t options{};    /**< Option bits. */
    std::uint8_t position{};   /**< Percent open. */
    std::uint8_t target{};     /**< Percent open the move ends at. */
    std::int8_t direction{};   /**< 1 opening, -1 closing, 0 stopped. */
    std::int8_t tilt{};        /**< Slat angle. */
    std::int8_t tilt_target{}; /**< Slat angle the move ends at. */
    std::int8_t tilt_minimum{};
    std::int8_t tilt_maximum{};
    std::int8_t tilt_open{};   /**< Angle after opening completely. */
    std::int8_t tilt_closed{}; /**< Angle after closing completely. */
    bool has_tilt{};
};

/** @brief Where one pending message goes. */
enum class Topic : std::uint8_t {
    result, /**< stat/<topic>/RESULT, or the name with SetOption4. */
    state,  /**< stat/<topic>/<name>, retained with PowerRetain. */
    group,  /**< cmnd/<grouptopic>/<name>. */
};

/** @brief Loads the settings and reserves the shutter relays. Call before
 * PowerService::initialize(), which then starts them off: a relay that PowerOnState switches on
 * would move the shutter without its position following.
 */
void prepare(Settings& settings, PowerService& power);
/** @brief Configures the shutters. Call after relays, PWM outputs and counters are ready. */
void start();
/** @brief Advances moves. Call on each pass of the main loop and in its idle slices. */
void poll();
/** @brief Reports running moves and saves positions SaveData seconds after the last stop. */
void every_second();
/** @brief Applies a changed SetOption80. */
void enable(bool enabled);
/** @brief Stops all shutters and derives their settings again, after Interlock or PulseTime. */
void configuration_changed();
/** @brief Stops all shutters and saves their positions, before a restart or deep sleep. */
void stop_and_save();

/** @brief Whether SetOption80 is on. */
[[nodiscard]] bool enabled();
/** @brief Whether a motor runs or waits to start; the main loop then polls each millisecond. */
[[nodiscard]] bool moving();
/** @brief Number of configured shutters. */
[[nodiscard]] std::uint8_t count();
/** @brief Reads one shutter.
 * @param index Zero-based shutter.
 */
[[nodiscard]] bool view(std::uint8_t index, View& result);

/** @brief Moves one shutter for Matter or the web page.
 * @param index Zero-based shutter.
 * @param percent Position that is not inverted, 0 closed.
 */
void move(std::uint8_t index, std::uint8_t percent);
/** @brief Turns the slats of one shutter. */
void tilt(std::uint8_t index, std::int16_t angle);
/** @brief Stops one shutter. */
void stop(std::uint8_t index);

/** @brief Handles a Power operation on a shutter relay that this driver did not make.
 * Tasmota's ShutterRelayChanged: the relay names the direction and the driver does the move.
 * @return false when PowerService must switch the relay itself.
 */
[[nodiscard]] bool relay_request(std::uint8_t instance, bool on, PowerChangeResult& result);

/** @brief Whether ShutterButton assigns this one-based button. */
[[nodiscard]] bool button_assigned(std::uint8_t instance);
/** @brief Handles a release.
 * @param pending Presses waiting for the end of the multi-press window.
 * @return true when it stopped the shutter; the presses are then used up.
 */
[[nodiscard]] bool button_released(std::uint8_t instance, std::uint8_t pending);
/** @brief Handles the end of the multi-press window.
 * @param count Presses in the window; set to 0 when they are used up.
 * @param held The button is still pressed.
 * @return false when the default button handling applies.
 */
[[nodiscard]] bool button_pressed(std::uint8_t instance, std::uint8_t& count, bool held);

/** @brief Handles the Shutter commands; unknown for others and with SetOption80 0. */
[[nodiscard]] CommandStatus command(const CommandRequest& request, CommandOutput& output);
/** @brief Writes the StatusSHT object of Status 13. */
[[nodiscard]] bool write_status(CommandOutput& output);
/** @brief Writes the shutters of a SENSOR document.
 * @param comma Whether a field precedes them.
 * @param room Bytes they may take; shutters that do not fit are left out.
 */
[[nodiscard]] bool write_sensor_fields(CommandOutput& output, bool comma, std::size_t room);

/** @brief Publishes stat/SHUTTER<n> of all shutters, for a new Home Assistant entity. */
void report_positions();
/** @brief Sends one message; false keeps it for the next call. */
using Sender = bool (*)(
    void* context, Topic topic, std::string_view name, std::string_view payload);
/** @brief Hands pending messages to @p sender until it refuses one. */
void publish(Sender sender, void* context);

} // namespace newmota::shutter
