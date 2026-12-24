/*
  audio_worker.cpp - Native audio worker hosting

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file audio_worker.cpp
 * @brief Runs capture on core 0 without an RTOS or interrupt-context codec calls.
 *
 * Builds with USE_BERRY_TF_LITE, which is RP2350 only, run one inference worker on core 1. Core 1
 * takes part in the SDK's flash lockout while it runs, so core 0 can still write flash. It must
 * not allocate memory: the C library's heap has no lock in this firmware.
 */
#include "newmota/platform/audio_worker.h"
#include "newmota/platform/platform.h"
#include "newmota_features.h"
#include "memory_info.h"
#include <new>
#if USE_BERRY_TF_LITE
#include "pico/flash.h"
#include "pico/multicore.h"
#include "pico/time.h"
#include <algorithm>
#include <atomic>
#include <memory>
#endif

namespace newmota::platform::audio_worker {
namespace {
#if USE_BERRY_TF_LITE
constexpr std::uint32_t kStackPattern = 0xa5a5a5a5U;

/** @brief What core 1 needs; the exception frames want 8-byte alignment, which new[] gives. */
struct Core1 {
    std::unique_ptr<std::uint32_t[]> stack{};
    std::size_t stack_words{};
    std::atomic<bool> started{false}, stopping{false}, exited{false};
};
#endif

struct Native {
    Step step{};
    void* context{};
    std::uint32_t period{}, due{};
#if USE_BERRY_TF_LITE
    std::unique_ptr<Core1> core1{};
#endif
};

#if USE_BERRY_TF_LITE
/** @brief The one worker of core 1; its entry function takes no argument. */
Native* core1_worker{};

void run_core1() {
    auto& worker = *core1_worker;
    auto& core1 = *worker.core1;
    (void)flash_safe_execute_core_init();
    core1.started.store(true, std::memory_order_release);
    while (!core1.stopping.load(std::memory_order_acquire)) {
        worker.step(worker.context);
        sleep_ms(worker.period);
    }
    core1.exited.store(true, std::memory_order_release);
    while (true) // stop() resets the core.
        tight_loop_contents();
}

bool start_core1(Native& worker, const std::size_t stack_bytes) {
    if (core1_worker != nullptr)
        return false;
    worker.core1.reset(new (std::nothrow) Core1());
    if (!worker.core1)
        return false;
    auto& core1 = *worker.core1;
    core1.stack_words = stack_bytes / sizeof(std::uint32_t);
    core1.stack.reset(new (std::nothrow) std::uint32_t[core1.stack_words]);
    if (!core1.stack)
        return false;
    std::fill_n(core1.stack.get(), core1.stack_words, kStackPattern);
    core1_worker = &worker;
    multicore_launch_core1_with_stack(run_core1, core1.stack.get(), stack_bytes);
    // Until core 1 has joined the flash lockout, a flash write on this core would fail.
    while (!core1.started.load(std::memory_order_acquire))
        tight_loop_contents();
    return true;
}
#endif
} // namespace

bool start(Worker& worker, Step step, void* context, [[maybe_unused]] std::size_t stack_bytes,
    std::uint32_t period_ms, [[maybe_unused]] const Role role) {
    if (worker.native || !step || !period_ms)
        return false;
    auto* const native = new (std::nothrow) Native{};
    if (!native)
        return false;
    native->step = step;
    native->context = context;
    native->period = period_ms;
    native->due = monotonic_milliseconds();
#if USE_BERRY_TF_LITE
    if (role == Role::inference && !start_core1(*native, stack_bytes)) {
        delete native;
        return false;
    }
#endif
    worker.native = native;
    return true;
}

void stop(Worker& worker) {
    auto* const native = static_cast<Native*>(worker.native);
#if USE_BERRY_TF_LITE
    if (native && native->core1) {
        native->core1->stopping.store(true, std::memory_order_release);
        while (!native->core1->exited.load(std::memory_order_acquire))
            sleep_ms(1U);
        multicore_reset_core1();
        core1_worker = nullptr;
    }
#endif
    // Core-0 workers: all calls run on core 0; a callback has returned before stop can be entered.
    delete native;
    worker = {};
}

void poll(Worker& worker) {
    auto* native = static_cast<Native*>(worker.native);
    if (!native)
        return;
#if USE_BERRY_TF_LITE
    if (native->core1)
        return;
#endif
    const auto now = monotonic_milliseconds();
    if (static_cast<std::int32_t>(now - native->due) < 0)
        return;
    native->due = now + native->period;
    native->step(native->context);
}

std::uint32_t stack_free_bytes([[maybe_unused]] const Worker& worker) {
#if USE_BERRY_TF_LITE
    const auto* const native = static_cast<const Native*>(worker.native);
    if (native && native->core1) {
        const auto* const stack = native->core1->stack.get();
        const auto* const used = std::find_if(stack, stack + native->core1->stack_words,
            [](const std::uint32_t word) { return word != kStackPattern; });
        return static_cast<std::uint32_t>((used - stack) * sizeof(std::uint32_t));
    }
#endif
    return pico_detail::stack_watermark_bytes();
}
} // namespace newmota::platform::audio_worker
