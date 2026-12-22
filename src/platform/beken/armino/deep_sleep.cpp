/*
  deep_sleep.cpp - Armino deep sleep adapter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file deep_sleep.cpp
 * @brief Deep sleep with a timed wake, entered by the CP image at the AP's request.
 *
 * The wake is a reset that the CP records as RESET_SOURCE_DEEPPS_RTC. RAM is lost, so no state is
 * kept.
 */

#include "newmota/platform/deep_sleep.h"

#include <algorithm>
#include <cstdint>

extern "C" {
#include <driver/pm_ap_core.h>
#include <modules/pm.h>
#include <os/os.h>
}

namespace newmota::platform::deep_sleep {
namespace {
/** @brief The CP converts the time to RTC ticks in 32 bits; an external crystal gives 32,768 of
 * them per second, the internal clock 32,000. */
constexpr std::uint32_t kMaximumSeconds = UINT32_MAX / 32768U;
} // namespace

bool load(Retained&) {
    return false;
}

void store(const Retained&) {}

bool retained() {
    return false;
}

std::uint32_t maximum_seconds() {
    return kMaximumSeconds;
}

void enter(const std::uint64_t microseconds, bool) {
    if (microseconds != 0U) {
        // Rounded up, so a short request still sets a wake.
        const std::uint64_t milliseconds = (microseconds + 999U) / 1000U;
        pm_ap_rtc_info_t wake{};
        wake.period_tick = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(milliseconds, kMaximumSeconds * 1000ULL));
        wake.period_cnt = 1U;
        (void)bk_pm_ap_rtc_regsiter_wakeup(PM_MODE_DEEP_SLEEP, &wake);
    }
    // The plain mode waits until the audio, video, Bluetooth and Wi-Fi domains are off, the forced
    // mode does not. The CP answers before it checks for a busy bus and for audio and video power,
    // and then drops a refused request without a word (cp/components/bk_pm), so ask again.
    while (true) {
        (void)bk_pm_ap_sleep_mode_set(PM_MODE_FORCE_DEEP_SLEEP);
        (void)rtos_delay_milliseconds(1000U);
    }
}

} // namespace newmota::platform::deep_sleep
