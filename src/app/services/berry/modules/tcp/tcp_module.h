/*
  tcp_module.h - global Berry TCP classes for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file tcp_module.h
 * @brief Declares the global Berry TCP class registration.
 */
#pragma once

struct bvm;

namespace newmota {

/** @brief Registers the global Berry `tcpclientasync` and `tcpserver` classes. */
void install_tcp_module(bvm* vm);

} // namespace newmota
