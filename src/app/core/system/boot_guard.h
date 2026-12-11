/*
  boot_guard.h - quick-restart tracking for the boot-loop fallback in Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <cstdint>

#include "core/system/boot_counter.h"
#include "newmota/platform/platform.h"

namespace newmota {

/** @brief Quick restarts from which this boot skips BLE, Matter, LVGL autostart, Berry extensions
 * and autoexec. */
inline constexpr std::uint8_t kBootLoopReducedCount = 4U;
/** @brief Quick restarts from which this boot also starts without the user GPIO overrides. */
inline constexpr std::uint8_t kBootLoopNoGpioCount = 5U;
/** @brief Quick restarts from which the application restarts into the paired Safeboot. */
inline constexpr std::uint8_t kBootLoopSafebootCount = 10U;

/**
 * @brief Counts consecutive quick application restarts in retained platform state and on flash.
 *
 * Tasmota's fast-reboot counter: begin() runs first in the application, so a crash anywhere
 * in startup counts, and ten seconds of runtime clear the count. Power-on and brownout resets
 * clear the retained count, so count_persisted() adds a count kept on the filesystem once the
 * settings are loaded (SetOption65 decides whether power cycles count). Consumers skip features
 * for this boot only from the count; nothing here writes settings.
 */
class BootGuard final {
  public:
    /**
     * @brief Increments the retained count for this boot and starts the stable window.
     * @param now Current wrapping monotonic milliseconds.
     */
    void begin(std::uint32_t now);

    /**
     * @brief Counts this boot in the persisted count too; needs the mounted filesystem.
     *
     * See QuickRestartRecord::begin(): warm restarts keep the retained count, a deep-sleep wake
     * is not counted, and power-on and brownout resets count only with @p count_power_cycles.
     * @param count_power_cycles SetOption65 0, Tasmota's default.
     */
    void count_persisted(bool count_power_cycles);

    /** @brief Clears both counts once the boot has run for the stable window. */
    void poll(std::uint32_t now);

    /** @brief Clears both counts now, before a deliberate restart into Safeboot. */
    void clear();

    /** @brief Returns this boot's count, 1 for a normal start, and whether it is kept. */
    [[nodiscard]] platform::FastRestartInfo restart() const { return restart_; }

    /** @brief Reports a kept count that reached @p threshold quick restarts. */
    [[nodiscard]] bool reached(const std::uint8_t threshold) const {
        return restart_.available && restart_.count >= threshold;
    }

    /** @brief Reports a kept count that reached kBootLoopReducedCount. */
    [[nodiscard]] bool reduced() const { return reached(kBootLoopReducedCount); }

  private:
    std::uint32_t stable_deadline_{};
    platform::FastRestartInfo restart_{};
    QuickRestartRecord persisted_{};
    bool stable_{};
};

/** @brief Returns the application's boot guard; never begun in Safeboot. */
BootGuard& boot_guard();

} // namespace newmota
