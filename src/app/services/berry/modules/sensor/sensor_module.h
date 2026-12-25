/*
  sensor_module.h - Berry sensor module for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file sensor_module.h
 * @brief Declares the lifecycle of the Berry `sensor` module.
 */
#pragma once

namespace newmota {

/** @brief Drops every sensor the scripts added, before their VM is destroyed. */
void remove_sensor_module();

} // namespace newmota
