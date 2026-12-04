/*
  semphr.h - host stand-in for the ESP-IDF header of the web server test

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include "freertos/FreeRTOS.h"

// The server only counts its queued control messages with it; the test never fills the queue.
typedef void* SemaphoreHandle_t;

#define xSemaphoreCreateCounting(maximum, initial) ((void*)1)
#define xSemaphoreTake(semaphore, ticks) (pdTRUE)
#define xSemaphoreGive(semaphore) ((void)0)
#define vSemaphoreDelete(semaphore) ((void)0)
