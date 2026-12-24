/*
  camera_ring_port.h - ESP-IDF lock and wake-up of the camera frame ring

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_ring_port.h
 * @brief The FrameRing port the DVP and CSI backends share; a build has only one of them.
 */
#pragma once
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <cstdint>

namespace newmota::platform::camera {

/** @brief One lock and one signal; the guard works in tasks and in the controller's ISR. */
struct RingPort final {
    class Guard final {
      public:
        [[gnu::always_inline]] Guard() { portENTER_CRITICAL_SAFE(&lock); }

        [[gnu::always_inline]] ~Guard() { portEXIT_CRITICAL_SAFE(&lock); }

        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    };

    /** @brief Creates the signal once. */
    [[nodiscard]] static bool create() {
        if (!signal)
            signal = xSemaphoreCreateBinary();
        return signal != nullptr;
    }

    static void wait(const std::uint32_t timeout_ms) {
        const TickType_t ticks = pdMS_TO_TICKS(timeout_ms);
        (void)xSemaphoreTake(signal, ticks > 0U ? ticks : 1U);
    }

    static void wake() {
        if (signal)
            (void)xSemaphoreGive(signal);
    }

    /** @brief Wakes a reader. @return true when the ISR should yield to it. */
    [[nodiscard, gnu::always_inline]] static bool wake_from_isr() {
        BaseType_t woken = pdFALSE;
        (void)xSemaphoreGiveFromISR(signal, &woken);
        return woken == pdTRUE;
    }

    inline static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
    inline static SemaphoreHandle_t signal{};
};

} // namespace newmota::platform::camera
