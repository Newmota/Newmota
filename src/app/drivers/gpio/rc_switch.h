/*
  rc_switch.h - Fixed-code RF remote commands and reporting

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file rc_switch.h
 * @brief Fixed-code RF remote commands and reporting.
 */

#pragma once
#include "core/command/command.h"

namespace newmota {
class Hardware;

namespace rc_switch {
/** @brief Acquires configured RFSend and RFrecv pins independently at boot. */
void initialize(const Hardware& hardware);
/** @brief Services transmission and returns one received event as JSON, or nullptr. */
const char* poll(std::uint32_t now, const Settings& settings);
/** @brief Handles RfSend, RfProtocol and RfTimeOut for the configured roles. */
CommandStatus command(const CommandRequest& request, CommandOutput& output);
} // namespace rc_switch
} // namespace newmota
