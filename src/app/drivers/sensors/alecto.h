/*
  alecto.h - Alecto V2 weather receiver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file alecto.h
 * @brief Alecto V2 weather receiver.
 */

#pragma once
#include <cstdint>

namespace newmota {
class TimeService;

namespace alecto {
/** @brief Drains raw captures on each application pass while the sensor is enabled. */
void receive(std::uint32_t now, const TimeService& clock);
} // namespace alecto
} // namespace newmota
