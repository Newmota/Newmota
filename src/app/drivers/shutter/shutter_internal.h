/*
  shutter_internal.h - shared state of the shutter driver for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  Adapted from Tasmota xdrv_27_esp32_shutter.ino,
  Copyright (C) 2023-2024 Stefan Bode, Theo Arends
  SPDX-License-Identifier: GPL-3.0-or-later

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file shutter_internal.h
 * @brief State shared by the motion, command, button and settings parts of the driver.
 */
#pragma once

#include "drivers/shutter/shutter.h"
#include "drivers/shutter/shutter_motion.h"

#include <array>
#include <cstdint>
#include <memory>

namespace newmota::shutter {

/** @brief Tilt value meaning "leave the slats as they are". */
inline constexpr std::int16_t kNoTilt = -128;
/** @brief Percent value meaning "stay at the present position". */
inline constexpr std::int32_t kNoPercent = -1;

/** @brief Stored reaction to 1, 2 or 3 presses, or to holding a button. */
struct PressAction final {
    static constexpr std::int8_t kRelative = -1; /**< Move by position_change. */
    static constexpr std::int8_t kToggle = 102;
    static constexpr std::int8_t kTiltRelative = 127; /**< Turn by tilt_change. */

    std::int8_t position{kRelative};
    std::int8_t tilt{kNoTilt};
    std::int8_t position_change{};
    std::int8_t tilt_change{};
    bool broadcast{};
};

/** @brief Stored ShutterButton assignment. */
struct Button final {
    std::array<PressAction, 4> actions{};
    std::uint8_t shutter{};
    bool enabled{};
    bool broadcast_all{};
};

/** @brief What the motor and its relays do now. */
enum class Phase : std::uint8_t {
    idle,
    waiting,         /**< For the end of ShutterMotorStop since the last stop. */
    direction_relay, /**< The direction relay is set; power follows after 100 ms. */
    garage_on,       /**< An extra pulse changes the direction the next start takes. */
    garage_off,
    running,
    ramping,  /**< Stepper or servo slows down to stop. */
    settling, /**< Stepper makes its last pulses at low speed. */
};

/** @brief One shutter. */
struct Shutter final {
    Config config{};
    Motion motion{};
    std::int32_t real{}; /**< Position now. */
    std::int32_t start{};
    std::int32_t target{};
    std::uint32_t started{}; /**< Time the motor was switched on; of the last pulse of a stepper. */
    std::uint32_t stopped{}; /**< Time the motor was switched off. */
    std::uint32_t phase_at{}; /**< Start of the phase, or the last ramp step. */
    Ramp ramp{};
    std::int16_t tilt_steps{}; /**< Steps the slats turn before the shutter moves. */
    std::int8_t tilt{};
    std::int8_t tilt_start{};
    std::int8_t tilt_target{};
    std::int8_t direction{};      /**< Wanted and reported direction. */
    std::int8_t motor{};          /**< Direction the motor runs in; 0 while it is off. */
    std::int8_t last_direction{}; /**< Of the last run; a garage door alternates. */
    Phase phase{Phase::idle};
    std::uint8_t extra_pulses{};
    bool pulse{};        /**< PulseTime is set: a pulse starts and a pulse stops the motor. */
    bool tilt_moving{};  /**< The move only turns the slats. */
    bool restart{};      /**< Go on to the target after the stop. */
    bool ran{};          /**< The motor ran and the end of the move is not reported yet. */
    bool report{};       /**< Position JSON is to be published. */
    bool arrived{};      /**< stat/SHUTTER<n> is to be published. */
    bool both_buttons{}; /**< Two buttons of this shutter were pressed together. */
};

/** @brief Driver state; the arrays exist only while SetOption80 is on and something is stored. */
struct State final {
    Settings* settings{};
    PowerService* power{};
    std::unique_ptr<Shutter[]> shutters;
    std::unique_ptr<Button[]> buttons;
    std::uint8_t stored_shutters{};
    std::uint8_t stored_buttons{};
    std::uint8_t present{}; /**< Working shutters: those before the first without a relay. */
    Mode mode{Mode::undefined};
    std::uint16_t motor_stop{500U}; /**< Milliseconds. */
    std::uint16_t frequency{1000U}; /**< Stepper pulses per second at full speed. */
    std::uint16_t save_countdown{};
    std::array<std::uint16_t, 5> measured{
        30U, 50U, 70U, 90U, 100U}; /**< ShutterCalibration input. */
    bool enabled{};
    bool loaded{};
    bool ready{}; /**< start() ran: relays, PWM outputs and counters exist. */
    bool report_all{};
    // One pending message for each kind of button event.
    std::uint16_t broadcast_shutters{};
    std::uint8_t broadcast_position{};
    std::uint8_t button_shutter{}; /**< One-based; 0 without a pending event. */
    std::uint8_t button_number{};
    std::uint8_t button_count{};
};

extern State state;

/** @brief Stops all shutters at once and settles their positions, before a setting changes. */
void halt_all();
/** @brief Stops all shutters and derives everything from the settings again. */
void initialize_shutters();
/** @brief Moves a shutter as ShutterPosition does.
 * @param percent Position that is not inverted, or kNoPercent.
 * @param tilt Angle, or kNoTilt.
 */
void request(Shutter& shutter, std::int32_t percent, std::int16_t tilt);
/** @brief Moves to the other end, by position or by the last direction. */
void toggle(Shutter& shutter, bool by_direction);
/** @brief Stops as ShutterStop does: slats return to their angle afterwards. */
void stop(Shutter& shutter);
/** @brief Brings the position up to date and returns it in percent, not inverted. */
[[nodiscard]] std::uint8_t percent_now(Shutter& shutter);
/** @brief Percent as shown to users. */
[[nodiscard]] std::uint8_t shown(const Shutter& shutter, std::uint8_t percent);
/** @brief Writes "ShutterN":{...} as Tasmota's JSON_SHUTTER_POS. */
[[nodiscard]] bool write_position(CommandOutput& output, std::uint8_t index);
/** @brief Whether this build and the configured pins can run a mode for shutter @p index. */
[[nodiscard]] bool mode_supported(Mode mode);

/** @brief Loads the settings file. @return false when no usable file exists. */
[[nodiscard]] bool load_settings();
/** @brief Saves the settings when they changed; failures are logged. */
bool save_settings();
/** @brief Makes room for a one-based shutter; false when out of memory. */
[[nodiscard]] bool reserve_shutter(std::uint8_t number);
/** @brief Makes room for a one-based button; false when out of memory. */
[[nodiscard]] bool reserve_button(std::uint8_t number);

} // namespace newmota::shutter
