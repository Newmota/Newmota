/*
  newmota_features.h - feature fixture for the energy record host test

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
#pragma once

#define USE_ENERGY 1
#define USE_ENERGY_CALENDAR 0
#ifndef USE_ENERGY_LIVE_DAILY
#define USE_ENERGY_LIVE_DAILY 0
#endif
#define USE_MODBUS_ENERGY 0
#define USE_WEB_BACKUP 1

#define NEWMOTA_ENERGY_DRIVER_COUNT 2
#define NEWMOTA_ENERGY_DRIVERS(X)                                                                  \
    X(create_test_meter, 42, "Test", 3, 0, 128)                                                    \
    X(create_test_meter, 43, "Other", 3, 0, 128)
