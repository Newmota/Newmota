/*
  sockets.h - common switch for Berry UDP and TCP sockets

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file sockets.h
 * @brief Tells the script sockets that the native network stack is running.
 */
#pragma once

namespace newmota::platform {

/** @brief Enables UDP and TCP socket creation after the native network stack has initialized. */
void sockets_enable();

} // namespace newmota::platform
