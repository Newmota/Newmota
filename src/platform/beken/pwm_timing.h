/*
  pwm_timing.h - Period selection of the Beken 26 MHz PWM timers

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include "newmota/platform/pwm_detail.h"

#include <cstdint>

namespace newmota::platform::detail {

constexpr std::uint32_t kPwmClockHz = 26'000'000U;
constexpr std::uint32_t kMaximumPeriod = kPwmClockHz;

/** @brief One accepted period with its exact frequency and error. */
struct Timing {
    bool valid{};
    std::uint32_t period{};
    std::uint8_t resolution{};
    PwmFrequency frequency{};
    std::uint64_t error_numerator{};
    std::uint64_t error_denominator{1U};
};

/** @brief Keeps the more accurate, then finer, of the selected and the offered period. */
inline void consider_period(
    const PwmRequest& request, const std::uint32_t period, Timing& selected) {
    if (period < 2U || period > kMaximumPeriod) {
        return;
    }
    const PwmFrequency frequency{kPwmClockHz, period};
    if (!pwm_frequency_meets_request(frequency, request)) {
        return;
    }
    const auto target = static_cast<std::uint64_t>(request.frequency_hz) * period;
    const auto error = kPwmClockHz > target ? kPwmClockHz - target : target - kPwmClockHz;
    const auto resolution = pwm_resolution_bits(period);
    if (resolution < request.min_resolution_bits) {
        return;
    }
    const auto error_order =
        compare_fractions(error, target, selected.error_numerator, selected.error_denominator);
    const bool better =
        !selected.valid || error_order < 0 ||
        (error_order == 0 && (resolution > selected.resolution ||
                                 (resolution == selected.resolution && period > selected.period)));
    if (better) {
        selected = {true, period, resolution, frequency, error, target};
    }
}

/** @brief Selects the most accurate accepted 26 MHz period. */
[[nodiscard]] inline bool plan_timing(const PwmRequest& request, Timing& selected) {
    const auto ideal = static_cast<std::uint64_t>(kPwmClockHz) / request.frequency_hz;
    const auto resolution_floor = pwm_minimum_intervals(request.min_resolution_bits);
    const auto minimum_period = resolution_floor < 2U ? 2U : resolution_floor;
    if (ideal < 2U) {
        consider_period(request, minimum_period, selected);
        return selected.valid;
    }
    if (ideal > kMaximumPeriod) {
        consider_period(request, kMaximumPeriod, selected);
        return selected.valid;
    }
    if (ideal < minimum_period) {
        consider_period(request, minimum_period, selected);
        return selected.valid;
    }
    consider_period(request, static_cast<std::uint32_t>(ideal), selected);
    if (ideal < kMaximumPeriod) {
        consider_period(request, static_cast<std::uint32_t>(ideal + 1U), selected);
    }
    return selected.valid;
}

} // namespace newmota::platform::detail
