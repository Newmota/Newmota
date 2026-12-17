/*
  energy_commands.h - energy command names for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file energy_commands.h
 * @brief The commands energy::dispatch() serves, as one packed name table.
 */

#pragma once

#include "newmota_features.h"
#include "core/command/command.h"

#include <cstdint>

namespace newmota::energy {

// One list per feature that adds commands. Groups whose entries are counted from their first
// name (margins, MaxPower, Cal, Set) keep their order.
#if USE_ENERGY_MAX_ENERGY
#define NEWMOTA_ENERGY_MAX_ENERGY_COMMANDS(X)                                                      \
    X(MaxEnergy)                                                                                   \
    X(MaxEnergyStart)
#else
#define NEWMOTA_ENERGY_MAX_ENERGY_COMMANDS(X)
#endif
#if USE_ENERGY_MAX_POWER
#define NEWMOTA_ENERGY_MAX_POWER_COMMANDS(X)                                                       \
    X(MaxPower)                                                                                    \
    X(MaxPowerHold)                                                                                \
    X(MaxPowerWindow)
#else
#define NEWMOTA_ENERGY_MAX_POWER_COMMANDS(X)
#endif
#if USE_ENERGY_MARGINS
#define NEWMOTA_ENERGY_MARGIN_COMMANDS(X)                                                          \
    X(PowerLow)                                                                                    \
    X(PowerHigh)                                                                                   \
    X(VoltageLow)                                                                                  \
    X(VoltageHigh)                                                                                 \
    X(CurrentLow)                                                                                  \
    X(CurrentHigh)
#else
#define NEWMOTA_ENERGY_MARGIN_COMMANDS(X)
#endif
#if USE_ENERGY_POWER_DELTA
#define NEWMOTA_ENERGY_POWER_DELTA_COMMANDS(X) X(PowerDelta)
#else
#define NEWMOTA_ENERGY_POWER_DELTA_COMMANDS(X)
#endif
#if USE_ENERGY_TARIFF_COMPAT
#define NEWMOTA_ENERGY_TARIFF_COMPAT_COMMANDS(X)                                                   \
    X(EnergyUsage)                                                                                 \
    X(EnergyExport)
#else
#define NEWMOTA_ENERGY_TARIFF_COMPAT_COMMANDS(X)
#endif
#if USE_ENERGY_EXPORT_COMPAT
#define NEWMOTA_ENERGY_EXPORT_COMMANDS(X) X(EnergyExportActive)
#else
#define NEWMOTA_ENERGY_EXPORT_COMMANDS(X)
#endif
#if USE_ENERGY_TOTAL_COMPAT
#define NEWMOTA_ENERGY_TOTAL_COMMANDS(X) X(EnergyTotal)
#else
#define NEWMOTA_ENERGY_TOTAL_COMMANDS(X)
#endif
#if USE_ENERGY_DAILY_COMPAT
#define NEWMOTA_ENERGY_DAILY_COMMANDS(X)                                                           \
    X(EnergyToday)                                                                                 \
    X(EnergyYesterday)
#else
#define NEWMOTA_ENERGY_DAILY_COMMANDS(X)
#endif
#if USE_ENERGY_TARIFF
#define NEWMOTA_ENERGY_TARIFF_COMMANDS(X) X(Tariff)
#else
#define NEWMOTA_ENERGY_TARIFF_COMMANDS(X)
#endif
#define NEWMOTA_ENERGY_COMMANDS(X)                                                                 \
    NEWMOTA_ENERGY_MAX_ENERGY_COMMANDS(X)                                                          \
    NEWMOTA_ENERGY_MAX_POWER_COMMANDS(X)                                                           \
    NEWMOTA_ENERGY_MARGIN_COMMANDS(X)                                                              \
    NEWMOTA_ENERGY_POWER_DELTA_COMMANDS(X)                                                         \
    NEWMOTA_ENERGY_TARIFF_COMPAT_COMMANDS(X)                                                       \
    NEWMOTA_ENERGY_EXPORT_COMMANDS(X)                                                              \
    NEWMOTA_ENERGY_TOTAL_COMMANDS(X)                                                               \
    NEWMOTA_ENERGY_DAILY_COMMANDS(X)                                                               \
    X(PowerCal)                                                                                    \
    X(VoltageCal)                                                                                  \
    X(CurrentCal)                                                                                  \
    X(FrequencyCal)                                                                                \
    X(PowerSet)                                                                                    \
    X(VoltageSet)                                                                                  \
    X(CurrentSet)                                                                                  \
    X(FrequencySet)                                                                                \
    X(EnergyConfig)                                                                                \
    X(ModuleAddress)                                                                               \
    NEWMOTA_ENERGY_TARIFF_COMMANDS(X)

NEWMOTA_COMMAND_TABLE(EnergyCommand, kEnergyCommands, NEWMOTA_ENERGY_COMMANDS);

/** @brief The position of @p command after @p first, for groups counted from their first name. */
[[nodiscard]] constexpr unsigned command_offset(
    const EnergyCommand command, const EnergyCommand first) {
    return static_cast<unsigned>(command) - static_cast<unsigned>(first);
}

} // namespace newmota::energy
