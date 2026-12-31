/*
  counter.h - Tasmota's pulse counters for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file counter.h
 * @brief Up to four pulse counters on GPIO_CNTR1 and GPIO_CNTR1_NP pins.
 *
 * The sensor service polls the driver and shows its values as `COUNTER`. Debounce times and
 * types live in `/.newmota/counter`, the values in `/.newmota/counter-total`. Changed values are
 * saved at local midnight, before a restart or deep sleep and by the Counter commands; a power cut
 * or crash loses the pulses since the last save.
 */
#pragma once
#include "core/command/command.h"

#include <cstddef>
#include <cstdint>

namespace newmota {
class Settings;
class TimeService;
} // namespace newmota

namespace newmota::counter {
/** @brief Binds the owner of SetOption79 and SetOption159 and the clock for the midnight save.
 * Call before the sensors initialize.
 */
void bind(const Settings& settings, const TimeService& time);

/** @brief Reads one counter.
 * @param index Zero-based counter number.
 * @param value Receives the pulse count, or the microseconds between pulses.
 * @return false when no pin is configured for it.
 */
[[nodiscard]] bool read(std::size_t index, std::uint32_t& value);

/** @brief Sets a counter, or adds to it with 32-bit wrap.
 * @param value New value or addend; receives the resulting value.
 * @return false when no pin is configured for it.
 */
[[nodiscard]] bool write(std::size_t index, bool add, std::uint32_t& value);

/** @brief SetOption79: counters restart from zero after each TelePeriod SENSOR message. */
[[nodiscard]] bool restarts_after_telemetry();

/** @brief Applies SetOption79 once a TelePeriod message with the shown values was accepted. */
void telemetry_accepted();

/** @brief Saves the values if they changed; false when that failed, which is logged. */
bool save();

/** @brief Handles the Counter commands; unknown for others and without a counter pin. */
[[nodiscard]] CommandStatus command(const CommandRequest& request, CommandOutput& output);
} // namespace newmota::counter
