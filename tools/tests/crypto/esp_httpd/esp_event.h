/*
  esp_event.h - host stand-in for the ESP-IDF header of the web server test

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include "esp_err.h"
#include "esp_event_base.h"

#define esp_event_post(...) ESP_OK
