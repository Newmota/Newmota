/*
  udp_module.h - global Berry udp class for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file udp_module.h
 * @brief Declares the global Berry UDP class registration.
 */
#pragma once

struct bvm;

namespace newmota {

/** @brief Registers the global Berry `udp` class. */
void install_udp_module(bvm* vm);

} // namespace newmota
