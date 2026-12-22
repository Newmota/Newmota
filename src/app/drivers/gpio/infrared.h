/*
  infrared.h - Infrared remote commands and reporting

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file infrared.h
 * @brief Infrared remote commands and reporting.
 */

#pragma once
#include "core/command/command.h"

namespace newmota {
class Hardware;

namespace ir {
/** @brief Acquires each configured transmitter and receiver independently at boot. */
void initialize(const Hardware& hardware);
/** @brief Services repeats and returns one received event valid until the next report. */
const char* poll(std::uint32_t now, const Settings& settings);
/** @brief Handles IRSend, IrReceiveEnable and the FULL-only IRHVAC command. */
CommandStatus command(const CommandRequest& request, CommandOutput& output);
} // namespace ir
} // namespace newmota
