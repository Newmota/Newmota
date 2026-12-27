/*
  audio_worker.cpp - Audio worker task on the BK7258

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file audio_worker.cpp
 * @brief Paces an audio step in its own task and joins it before the owner frees its buffers.
 *
 * The task has no core of its own: rtos_create_thread() pins nothing (SDK
 * ap/components/bk_rtos/freertos/v10/rtos_pub_smp.c), so the scheduler runs it on the AP core that
 * is free; its context switch keeps the FPU registers of each task. Capture ranks one above
 * Newmota's task (entry.cpp), so it also gets a core when both are busy.
 *
 * The numbered roles are not pinned here either. They must keep up with playback, so the first one
 * to start requests 480 MHz for both cores and the last one to stop withdraws the request, as the
 * SDK's AAC decoder does it.
 */
#include "newmota/platform/audio_worker.h"

#include <atomic>
#include <new>

extern "C" {
#include <FreeRTOS.h>
#include <modules/pm.h>
#include <os/os.h>
#include <task.h>
}

namespace newmota::platform::audio_worker {
namespace {

// Workers with a numbered role; start() and stop() run in Newmota's task.
unsigned fast_workers{};

struct Native {
    Step step{};
    void* context{};
    TickType_t period{};
    bool fast{};
    std::atomic<bool> stopping{false}, exited{false};
    std::atomic<std::uint32_t> stack_free{0};
};

void run(void* context) {
    auto& worker = *static_cast<Native*>(context);
    auto wake = xTaskGetTickCount();
    while (!worker.stopping.load(std::memory_order_acquire)) {
        worker.step(worker.context);
        worker.stack_free.store(
            uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t), std::memory_order_relaxed);
        // A late codec pass starts a fresh period instead of spinning to catch up.
        const auto now = xTaskGetTickCount();
        if (now - wake >= worker.period)
            wake = now;
        vTaskDelayUntil(&wake, worker.period);
    }
    worker.exited.store(true, std::memory_order_release);
    rtos_delete_thread(nullptr);
}

} // namespace

bool start(Worker& worker, Step step, void* context, std::size_t stack_bytes,
    std::uint32_t period_ms, const Role role) {
    if (worker.native || !step || !period_ms)
        return false;
    auto* native = new (std::nothrow) Native();
    if (!native)
        return false;
    native->step = step;
    native->context = context;
    native->period = BK_MS_TO_TICKS(period_ms); // The tick is 1 ms, so this is never 0.
    // An inference shares the priority of Newmota's task. rtos_create_thread() takes bytes.
    const bool capture = role == Role::capture;
    if (rtos_create_thread(nullptr,
            capture ? BEKEN_DEFAULT_WORKER_PRIORITY : BEKEN_APPLICATION_PRIORITY,
            capture ? "audio" : "inference", run, static_cast<std::uint32_t>(stack_bytes),
            native) != kNoErr) {
        delete native;
        return false;
    }
    native->fast = role == Role::inference_core0 || role == Role::inference_core1;
    if (native->fast && fast_workers++ == 0)
        (void)bk_pm_module_vote_cpu_freq(PM_DEV_ID_AUDIO, PM_CPU_FRQ_480M);
    worker.native = native;
    return true;
}

void stop(Worker& worker) {
    auto* native = static_cast<Native*>(worker.native);
    if (!native)
        return;
    native->stopping.store(true, std::memory_order_release);
    while (!native->exited.load(std::memory_order_acquire))
        vTaskDelay(1);
    if (native->fast && --fast_workers == 0)
        (void)bk_pm_module_vote_cpu_freq(PM_DEV_ID_AUDIO, PM_CPU_FRQ_DEFAULT);
    delete native;
    worker = {};
}

void poll(Worker&) {}

std::uint32_t stack_free_bytes(const Worker& worker) {
    auto* native = static_cast<const Native*>(worker.native);
    return native ? native->stack_free.load(std::memory_order_relaxed) : 0;
}

} // namespace newmota::platform::audio_worker
