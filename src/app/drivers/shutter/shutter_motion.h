/*
  shutter_motion.h - shutter position arithmetic for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  Adapted from Tasmota xdrv_27_esp32_shutter.ino,
  Copyright (C) 2024 Stefan Bode
  SPDX-License-Identifier: GPL-3.0-or-later

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file shutter_motion.h
 * @brief Tasmota's shutter position model without hardware, time source or settings storage.
 *
 * A position counts kResolution units per 50 ms of opening at full speed, from 0 (closed) to
 * Motion::open_max. Percent values here are never inverted: 0 is closed and 100 open.
 */
#pragma once

#include <array>
#include <cstdint>

namespace newmota::shutter {

inline constexpr std::int32_t kResolution = 1000;
inline constexpr std::int32_t kStepsPerSecond = 20;
inline constexpr std::int32_t kStepMilliseconds = 1000 / kStepsPerSecond;
/** @brief Lowest stepper frequency of a ramp, Tasmota's PWM_MIN on ESP32. */
inline constexpr std::int32_t kMinimumFrequency = 2;

/** @brief How the driver switches the motor and knows the position; Tasmota's ShutterMode. */
enum class Mode : std::uint8_t {
    undefined = 0,    /**< Chosen from Interlock: time or up_down. */
    time = 1,         /**< One relay per direction, in one interlock group. */
    up_down = 2,      /**< First relay is power, second relay the direction. */
    garage = 3,       /**< One relay; each start reverses the direction. */
    counter = 4,      /**< Stepper: PWM pulses that a counter pin counts back. */
    pwm_value = 5,    /**< Servo: the PWM duty is the position. */
    autoconfigure = 7 /**< As undefined, but waits for the interlock group. */
};

/** @brief Positions in Config::tilt. */
enum Tilt : std::uint8_t {
    kTiltMinimum,
    kTiltMaximum,
    kTiltDuration, /**< 50 ms steps from minimum to maximum; 0 without tilt. */
    kTiltOpen,     /**< Angle after opening completely. */
    kTiltClosed,   /**< Angle after closing completely. */
};

/** @brief Stored settings of one shutter. */
struct Config final {
    /** @brief Per mille of the way at 30, 50, 70, 90 and 100 % of the time; all 0 is linear. */
    std::array<std::int16_t, 5> calibration{};
    std::array<std::int8_t, 5> tilt{};
    std::int8_t tilt_position{};
    std::uint16_t open_time{100U};  /**< Tenths of a second. */
    std::uint16_t close_time{100U}; /**< Tenths of a second. */
    std::uint16_t pwm_closed{90U};
    std::uint16_t pwm_open{500U};
    std::int16_t motor_delay{}; /**< 50 ms steps; negative when the motor stops late. */
    std::uint8_t options{};
    std::uint8_t halfway{50U}; /**< Percent shown at half of the way; 50 uses calibration. */
    std::uint8_t position{};   /**< Percent at the last stop. */
    std::uint8_t relay{};      /**< One-based first relay; 0 ends the list of shutters. */
};

/** @brief Values derived from Config when it changes. */
struct Motion final {
    std::int32_t open_max{};
    std::int32_t close_velocity{};     /**< Units per step while closing; opening has kResolution. */
    std::int32_t open_velocity_max{};  /**< Units, or stepper Hz, at full opening speed. */
    std::int32_t close_velocity_max{}; /**< As open_velocity_max for closing. */
    std::int32_t minimum_move{};       /**< Smaller position differences do not start the motor. */
    std::int32_t minimum_tilt{};       /**< Smaller tilt differences do not start the motor. */
    std::array<std::int32_t, 3> halfway{}; /**< Coefficients for Config::halfway other than 50. */
};

/** @brief Speed ramp of a stepper or servo. */
struct Ramp final {
    std::int32_t velocity{};
    std::int32_t accelerator{};
};

/** @brief Divides rounding half away from zero for non-negative values, as Tasmota does. */
[[nodiscard]] constexpr std::int64_t divide_round(
    const std::int64_t value, const std::int64_t divisor) {
    return (value + divisor / 2) / divisor;
}

/** @brief Fills in defaults for unset values and derives the motion.
 * @param frequency ShutterFrequency; used by the stepper mode only.
 */
[[nodiscard]] Motion derive(Config& config, Mode mode, std::uint16_t frequency);

/** @brief Converts percent 0..100 to a position. */
[[nodiscard]] std::int32_t to_real(const Config& config, const Motion& motion, std::int32_t percent);
/** @brief Converts a position to percent 0..100. */
[[nodiscard]] std::uint8_t to_percent(
    const Config& config, const Motion& motion, std::int32_t real);

/** @brief Position after a time-based move ran for @p elapsed milliseconds.
 * @param tilt_steps Steps the slats turn before the shutter moves.
 */
[[nodiscard]] std::int32_t timed_position(const Config& config, const Motion& motion,
    std::int32_t start, std::int8_t direction, std::uint32_t elapsed, std::int32_t tilt_steps);
/** @brief Slat angle after a time-based move ran for @p elapsed milliseconds. */
[[nodiscard]] std::int8_t timed_tilt(const Config& config, std::int8_t start,
    std::int8_t direction, std::uint32_t elapsed);
/** @brief Steps the slats need from @p tilt to their end in @p direction. */
[[nodiscard]] std::int32_t tilt_steps(
    const Config& config, std::int8_t tilt, std::int8_t direction);

/** @brief Speed gained per step. */
[[nodiscard]] std::int32_t ramp_change(
    const Config& config, const Motion& motion, std::int8_t direction);
/** @brief Plans the acceleration of the next step so that the motor stops at @p target. */
void plan_ramp(const Config& config, const Motion& motion, std::int32_t real, std::int32_t target,
    std::int8_t direction, Ramp& ramp);
/** @brief Applies one step of acceleration within the speed limits. */
void step_ramp(
    const Config& config, const Motion& motion, Mode mode, std::int8_t direction, Ramp& ramp);

/** @brief Position of a stepper after @p pulses. */
[[nodiscard]] std::int32_t counted_position(
    const Motion& motion, std::int32_t start, std::int8_t direction, std::uint32_t pulses);
/** @brief Pulses a stepper needs from @p start to @p target; negative when it is behind. */
[[nodiscard]] std::int32_t pulses_to(
    const Motion& motion, std::int32_t start, std::int32_t target, std::int8_t direction);
/** @brief Servo duty of a position, in PwmRange units. */
[[nodiscard]] std::uint16_t servo_duty(
    const Config& config, const Motion& motion, std::int32_t real);

} // namespace newmota::shutter
