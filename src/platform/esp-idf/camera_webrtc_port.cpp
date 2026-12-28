/*
  camera_webrtc_port.cpp - ESP-IDF memory and task of the WebRTC session for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_webrtc_port.cpp
 * @brief The session in PSRAM and its receiving task; the camera task sends the video.
 */
#include "newmota/platform/camera_webrtc.h"

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <atomic>

namespace newmota::platform::camera_webrtc::port {
namespace {

constexpr std::uint32_t kStackBytes = 12288; // The handshake's P-256 operations.
constexpr UBaseType_t kPriority = 5;

std::atomic<bool> busy{};

void task(void* receive) {
    reinterpret_cast<void (*)()>(receive)();
    busy.store(false);
    vTaskDelete(nullptr);
}

} // namespace

void* allocate(const std::size_t size) {
    return heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM);
}

void release(void* const memory) {
    heap_caps_free(memory);
}

bool start_tasks(void (*const receive)()) {
    busy.store(true);
    if (xTaskCreatePinnedToCore(task, "camera-dtls", kStackBytes, reinterpret_cast<void*>(receive),
            kPriority, nullptr, 0) == pdPASS)
        return true;
    busy.store(false);
    return false;
}

void join_tasks() {
    while (busy.load())
        vTaskDelay(pdMS_TO_TICKS(25));
}

} // namespace newmota::platform::camera_webrtc::port
