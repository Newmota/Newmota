/*
  task.h - host stand-in for the ESP-IDF header of the web server test

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void* TaskHandle_t;

// web_esp_server.cpp implements these.
BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*run)(void*), const char* name, uint32_t stack,
    void* context, int priority, TaskHandle_t* task, BaseType_t core, uint32_t caps);
TickType_t xTaskGetTickCount(void);
void vTaskDelay(TickType_t ticks);

// The server task only deletes itself, as its last action.
#define xTaskGetCurrentTaskHandle() ((TaskHandle_t)0)
#define vTaskDeleteWithCaps(task) ((void)(task))

#ifdef __cplusplus
}
#endif
