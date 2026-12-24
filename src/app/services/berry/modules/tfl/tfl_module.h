/*
  tfl_module.h - Berry TFL module

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file tfl_module.h
 * @brief The native module that `import TFL` resolves.
 */
#pragma once

struct bvm;

namespace newmota {
/** @brief Reads the microphone where that needs the main loop. */
void poll_tfl_module();
/** @brief Ends the session before the scripts' data goes away. */
void remove_tfl_module(bvm* vm);
} // namespace newmota
