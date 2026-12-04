/*
  FreeRTOS.h - host stand-in for the ESP-IDF header of the web server test

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef uint32_t TickType_t;
typedef int BaseType_t;

#define pdTRUE 1
#define pdPASS 1
#define pdMS_TO_TICKS(milliseconds) ((TickType_t)(milliseconds))
#define portMAX_DELAY UINT32_MAX
#define portTICK_PERIOD_MS 1
#define tskIDLE_PRIORITY 0
#define tskNO_AFFINITY 0
#define MALLOC_CAP_INTERNAL 0
#define MALLOC_CAP_8BIT 0
