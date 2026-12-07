/*
  tamp.c - the shared Tamp decompressor

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file tamp.c
 * @brief Compiles the Tamp decompressor once for fonts and Berry extensions.
 *
 * tamp's generic file names would collide in the flat source folders of some SDKs, so the build
 * stages its sources beside the feature header and only this file compiles them.
 */
#include "support/tamp.h"

#pragma GCC diagnostic ignored "-Wundef"
#include "tamp/common.c"
#include "tamp/decompressor.c"
