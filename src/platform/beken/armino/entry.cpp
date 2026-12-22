/*
  entry.cpp - Native Armino AP entry point for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include <bk_private/bk_init.h>
#include <components/log.h>

/** @brief Starts the SDK services of the AP image; the SDK's main task calls this once. */
int main() {
    bk_init();
    // The raw form prints at every SDK_LOG_LEVEL.
    BK_LOG_RAW("Newmota %s\r\n", NEWMOTA_VERSION);
    return 0;
}
