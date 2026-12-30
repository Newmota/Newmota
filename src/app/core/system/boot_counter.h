/*
  boot_counter.h - persistent application boot counter for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include "newmota/platform/platform.h"

#include <cstdint>

namespace newmota {

struct BootStatus final {
    std::uint32_t count{};
    bool available{};
};

/**
 * @brief Owns the persistent count of normal application starts.
 *
 * The counter is separate from fast-restart protection. A failed or unavailable filesystem leaves
 * the status unavailable rather than inventing a value; a damaged record starts at 1 again.
 */
class BootCounter final {
  public:
    /**
     * @brief Loads, increments, and atomically stores the application count.
     * @param increment false only loads the count, as Tasmota does while deep sleep is enabled
     *        without SetOption76.
     * @return true when the count is persistent and available.
     */
    [[nodiscard]] bool initialize(bool increment = true);
    /**
     * @brief Clears the persistent count before a deliberate restart.
     * @return true when zero was persisted.
     */
    [[nodiscard]] bool reset();

    /** @brief Returns the current count and availability state. */
    [[nodiscard]] BootStatus status() const { return {count_, available_}; }

  private:
    [[nodiscard]] bool store(std::uint32_t count);

    std::uint32_t count_{};
    bool available_{};
};

/**
 * @brief Persists the quick-restart count for resets that lose retained RAM.
 *
 * Power-on and brownout resets clear the platform's retained count, so a device that loses its
 * supply early in every boot would never reach the boot-loop fallback. A counted boot writes the
 * count, and the stable boot writes 0 once; a write that would not change the count is skipped.
 */
class QuickRestartRecord final {
  public:
    /**
     * @brief Takes this boot into the persisted count and returns the count the boot uses.
     *
     * A warm restart with a retained count uses that exact count and stores it, so a later power
     * loss counts on from it; a stale record, as after a Safeboot entered before the filesystem
     * mounted, never overrides it. Other boots count the stored count plus one. A deep-sleep
     * wake, and with @p count_power_cycles false a power-on or brownout reset, is not counted and
     * clears the record, as Tasmota does.
     * @param retained The platform's retained count for this boot.
     * @param reason Why the device started.
     * @param count_power_cycles false, as SetOption65 1, keeps power-on and brownout resets out.
     * @return @p retained, or the larger persisted count, then always available.
     */
    [[nodiscard]] platform::FastRestartInfo begin(platform::FastRestartInfo retained,
        platform::RestartReason reason, bool count_power_cycles);

    /** @brief Stores 0 unless the stored count already is 0. */
    void clear() { store(0U); }

  private:
    /** @brief Stores @p count unless it is stored already. */
    void store(std::uint8_t count);

    std::uint8_t count_{};
};

} // namespace newmota
