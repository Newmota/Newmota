/*
  shutter_motion.cpp - shutter position arithmetic for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  Adapted from Tasmota xdrv_27_esp32_shutter.ino,
  Copyright (C) 2024 Stefan Bode
  SPDX-License-Identifier: GPL-3.0-or-later

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file shutter_motion.cpp
 * @brief Tasmota's calibration, tilt and ramp formulas.
 */
#include "drivers/shutter/shutter_motion.h"

#include <algorithm>

namespace newmota::shutter {
namespace {
constexpr std::array<std::int32_t, 6> kCalibrationPoints{0, 30, 50, 70, 90, 100};

[[nodiscard]] std::int32_t delay_steps(const Config& config) {
    return std::max<std::int32_t>(config.motor_delay, 1);
}

[[nodiscard]] std::int32_t velocity_limit(const Motion& motion, const std::int8_t direction) {
    return direction == 1 ? motion.open_velocity_max : motion.close_velocity_max;
}

/** @brief Milliseconds the shutter really moved after the motor delay and @p steps more. */
[[nodiscard]] std::int64_t moving_time(
    const Config& config, const std::uint32_t elapsed, const std::int32_t steps) {
    return std::max<std::int64_t>(0, static_cast<std::int64_t>(elapsed) -
                                         static_cast<std::int64_t>(config.motor_delay + steps) *
                                             kStepMilliseconds);
}
} // namespace

Motion derive(Config& config, const Mode mode, const std::uint16_t frequency) {
    if (config.open_time == 0U)
        config.open_time = 100U;
    if (config.close_time == 0U)
        config.close_time = 100U;
    if (config.halfway == 0U)
        config.halfway = 50U;
    if (config.pwm_closed == 0U)
        config.pwm_closed = 90U;
    if (config.pwm_open == 0U)
        config.pwm_open = 500U;
    if (std::any_of(config.calibration.begin(), config.calibration.end(),
            [](const std::int16_t value) { return value == 0; })) {
        for (std::size_t i = 0U; i < config.calibration.size(); ++i)
            config.calibration[i] = static_cast<std::int16_t>(kCalibrationPoints[i + 1U] * 10);
    }
    if (config.tilt[kTiltMinimum] >= config.tilt[kTiltMaximum] || config.tilt[kTiltDuration] < 0)
        config.tilt[kTiltDuration] = 0;

    Motion motion{};
    motion.open_max = kStepsPerSecond * kResolution * config.open_time / 10;
    motion.close_velocity = motion.open_max / config.close_time / 2;
    if (config.halfway != 50U) {
        // Tasmota's coefficients only work from about 50 up; the lower half is its mirror image.
        const auto halfway = std::max<std::int32_t>(config.halfway, 100 - config.halfway);
        auto& factor = motion.halfway;
        factor[1] = motion.open_max / 10 * (100 - halfway) / 5000;
        factor[0] = motion.open_max / 100 - factor[1] * 10;
        factor[2] = (factor[0] * 10 + 5 * factor[1]) / 5;
        if (factor[1] == 0) // ShutterSetHalfway 100
            factor[1] = 1;
        if (factor[2] == 0)
            factor[2] = 1;
    }
    motion.open_velocity_max = mode == Mode::counter ? frequency : kResolution;
    motion.close_velocity_max =
        std::max<std::int32_t>(1, motion.open_velocity_max * config.open_time / config.close_time);
    const auto tilt_velocity = config.tilt[kTiltDuration] > 0
                                   ? (config.tilt[kTiltMaximum] - config.tilt[kTiltMinimum]) /
                                             config.tilt[kTiltDuration] +
                                         1
                                   : 1;
    motion.minimum_tilt = 2 * tilt_velocity;
    motion.minimum_move = 2 * std::max<std::int32_t>(motion.open_velocity_max, motion.close_velocity_max);
    if (mode == Mode::pwm_value)
        motion.minimum_move = 0;
    else if (mode == Mode::counter)
        motion.minimum_move =
            static_cast<std::int32_t>(divide_round(motion.minimum_move, delay_steps(config)));
    return motion;
}

std::int32_t to_real(
    const Config& config, const Motion& motion, const std::int32_t percent) {
    if (config.halfway != 50U) {
        const auto& factor = motion.halfway;
        const bool mirrored = config.halfway < 50U;
        const auto shown = mirrored ? 100 - percent : percent;
        const auto real =
            shown <= 5 ? factor[2] * shown * 10 : (factor[1] * shown + factor[0] * 10) * 10;
        return std::clamp<std::int32_t>(mirrored ? motion.open_max - real : real, 0, motion.open_max);
    }
    const auto& points = config.calibration;
    std::int64_t real = 0;
    for (std::size_t k = 0U; k < points.size(); ++k) {
        if (percent * 10 >= points[k]) {
            real = divide_round(
                static_cast<std::int64_t>(motion.open_max) * kCalibrationPoints[k + 1U], 100);
            continue;
        }
        const std::int64_t base = k == 0U ? 0 : points[k - 1U];
        const auto part = (static_cast<std::int64_t>(percent) * 10 - base) * motion.open_max *
                          (kCalibrationPoints[k + 1U] - kCalibrationPoints[k]);
        real += divide_round(part, (points[k] - base) * 100);
        break;
    }
    return static_cast<std::int32_t>(std::max<std::int64_t>(0, real));
}

std::uint8_t to_percent(const Config& config, const Motion& motion, const std::int32_t real) {
    std::int64_t percent = 0;
    if (config.halfway != 50U) {
        const auto& factor = motion.halfway;
        const bool mirrored = config.halfway < 50U;
        const auto way = (mirrored ? motion.open_max - real : real) / 10;
        percent = factor[2] * 5 > way ? divide_round(way, factor[2])
                                      : divide_round(way - factor[0] * 10, factor[1]);
        if (mirrored)
            percent = 100 - percent;
    } else {
        const auto& points = config.calibration;
        for (std::size_t j = 0U; j < points.size(); ++j) {
            const auto open_max = static_cast<std::int64_t>(motion.open_max);
            if (real >= open_max * kCalibrationPoints[j + 1U] / 100) {
                percent = divide_round(points[j], 10);
                continue;
            }
            const auto from = divide_round(open_max * kCalibrationPoints[j], 100);
            const auto base = j == 0U ? 0 : points[j - 1U];
            percent += divide_round((real - from) * (points[j] - base),
                (kCalibrationPoints[j + 1U] - kCalibrationPoints[j]) / 10 * open_max);
            break;
        }
    }
    return static_cast<std::uint8_t>(std::clamp<std::int64_t>(percent, 0, 100));
}

std::int32_t timed_position(const Config& config, const Motion& motion, const std::int32_t start,
    const std::int8_t direction, const std::uint32_t elapsed, const std::int32_t tilt_steps) {
    const auto way = moving_time(config, elapsed, tilt_steps) *
                     (direction > 0 ? kResolution : -motion.close_velocity) / kStepMilliseconds;
    // Two seconds past either end cover the end stop time; more would only overflow.
    return static_cast<std::int32_t>(std::clamp<std::int64_t>(start + way,
        -2 * kStepsPerSecond * kResolution,
        static_cast<std::int64_t>(motion.open_max) + 2 * kStepsPerSecond * kResolution));
}

std::int8_t timed_tilt(const Config& config, const std::int8_t start, const std::int8_t direction,
    const std::uint32_t elapsed) {
    if (config.tilt[kTiltDuration] <= 0)
        return start;
    const std::int64_t range = config.tilt[kTiltMaximum] - config.tilt[kTiltMinimum];
    const auto turned = moving_time(config, elapsed, 0) * range /
                        (config.tilt[kTiltDuration] * kStepMilliseconds);
    return static_cast<std::int8_t>(std::clamp<std::int64_t>(
        start + direction * turned, config.tilt[kTiltMinimum], config.tilt[kTiltMaximum]));
}

std::int32_t tilt_steps(
    const Config& config, const std::int8_t tilt, const std::int8_t direction) {
    if (config.tilt[kTiltDuration] <= 0)
        return 0;
    const auto range = config.tilt[kTiltMaximum] - config.tilt[kTiltMinimum];
    const auto left = direction > 0 ? config.tilt[kTiltMaximum] - tilt
                                    : tilt - config.tilt[kTiltMinimum];
    return static_cast<std::int32_t>(divide_round(left * config.tilt[kTiltDuration], range));
}

std::int32_t ramp_change(
    const Config& config, const Motion& motion, const std::int8_t direction) {
    return std::max<std::int32_t>(1, velocity_limit(motion, direction) / delay_steps(config));
}

void plan_ramp(const Config& config, const Motion& motion, const std::int32_t real,
    const std::int32_t target, const std::int8_t direction, Ramp& ramp) {
    const std::int64_t change = ramp_change(config, motion, direction);
    const std::int64_t runtime_ms = ramp.velocity * 1000LL / kStepsPerSecond / change;
    const auto stop_way =
        runtime_ms * kStepsPerSecond * (ramp.velocity + change) * direction / 2 /
            motion.open_velocity_max -
        (ramp.accelerator < 0
                ? direction * 1000LL * ramp.velocity / motion.open_velocity_max
                : 0);
    const auto stop_at = (real + stop_way) * direction;
    const std::int64_t goal = static_cast<std::int64_t>(target) * direction;
    if (ramp.accelerator < 0 || stop_at > goal) {
        if (stop_at + 200 < goal)
            ramp.accelerator = static_cast<std::int32_t>(-change * 9 / 10);
        else if (stop_at > goal && ramp.accelerator < 0)
            ramp.accelerator = static_cast<std::int32_t>(-change * 11 / 10);
        else
            ramp.accelerator = static_cast<std::int32_t>(-change);
    } else if (ramp.accelerator > 0 && ramp.velocity == velocity_limit(motion, direction)) {
        ramp.accelerator = 0;
    }
}

void step_ramp(const Config& config, const Motion& motion, const Mode mode,
    const std::int8_t direction, Ramp& ramp) {
    const auto limit = velocity_limit(motion, direction);
    ramp.velocity = std::min<std::int32_t>(
        limit, std::max<std::int32_t>(ramp_change(config, motion, direction), ramp.velocity + ramp.accelerator));
    if (mode == Mode::counter)
        ramp.velocity = std::max<std::int32_t>(kMinimumFrequency, ramp.velocity);
}

std::int32_t counted_position(const Motion& motion, const std::int32_t start,
    const std::int8_t direction, const std::uint32_t pulses) {
    const auto way = static_cast<std::int64_t>(pulses) * direction * kStepsPerSecond * kResolution /
                     motion.open_velocity_max;
    return static_cast<std::int32_t>(std::clamp<std::int64_t>(start + way,
        -2 * kStepsPerSecond * kResolution,
        static_cast<std::int64_t>(motion.open_max) + 2 * kStepsPerSecond * kResolution));
}

std::int32_t pulses_to(const Motion& motion, const std::int32_t start, const std::int32_t target,
    const std::int8_t direction) {
    return static_cast<std::int32_t>(static_cast<std::int64_t>(target - start) * direction *
                                     motion.open_velocity_max / kResolution / kStepsPerSecond);
}

std::uint16_t servo_duty(const Config& config, const Motion& motion, const std::int32_t real) {
    const auto range = static_cast<std::int64_t>(config.pwm_open) - config.pwm_closed;
    const auto duty =
        config.pwm_closed +
        (range < 0 ? -divide_round(-range * real, motion.open_max)
                   : divide_round(range * real, motion.open_max));
    return static_cast<std::uint16_t>(std::clamp<std::int64_t>(duty, 0, 1023));
}

} // namespace newmota::shutter
