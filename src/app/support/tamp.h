/*
  tamp.h - the shared Tamp decompressor

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
#pragma once

/** @file tamp.h
 *  @brief Declares the vendored Tamp decompressor in the configuration tamp.c compiles.
 *
 *  Fonts and Berry extensions share the one copy in tamp.c. Only the decompressor is built,
 *  without Tamp's stream API.
 */

#define TAMP_STREAM 0

/** @brief Largest window of a Newmota Tamp stream, in bits (1 KiB). */
#define NEWMOTA_TAMP_WINDOW_BITS_MAX 10

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wundef"
#include "tamp/decompressor.h"
#pragma GCC diagnostic pop
