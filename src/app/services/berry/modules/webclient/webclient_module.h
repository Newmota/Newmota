/*
  webclient_module.h - global Berry webclient class for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file webclient_module.h
 * @brief Installs and maintains the Berry webclient class.
 */
#pragma once

struct bvm;

namespace newmota {
void install_webclient_module(bvm* vm);
void poll_webclient_module();
} // namespace newmota
