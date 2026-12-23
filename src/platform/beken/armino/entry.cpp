/*
  entry.cpp - Native Armino AP entry point for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "newmota/app.h"
#include "newmota_features.h"

#include <cstdint>

extern "C" {
#include <bk_private/bk_init.h>
#include <components/log.h>
#include <driver/flash.h>
#include <os/os.h>
#include <os/mem.h>

// Bounds of the C++ constructor list, from init_array_sections.ld.
extern void (*__init_array_start[])();
extern void (*__init_array_end[])();
}

namespace {

// rtos_create_thread() takes bytes. The same size as on the other Beken SDK, and as on ESP with
// BLE, whose callbacks run Berry inside native code.
constexpr std::uint32_t kNewmotaStackSize = USE_BLE ? 16384U : 12288U;

/** @brief Runs Newmota in its own AP task, on whichever of the two cores is free. */
void newmota_task(void*) {
    // The SDK startup runs no C++ constructors.
    for (auto constructor = __init_array_start; constructor != __init_array_end; ++constructor) {
        (*constructor)();
    }
    newmota::run();
}

} // namespace

/** @brief Starts the SDK services of the AP image; the SDK's main task calls this once. */
int main() {
    // The CP may power PSRAM down in low-voltage sleep while no block is allocated, so this block
    // stays. It comes before bk_init(), which reads PSRAM.
    (void)psram_malloc(1U);
    bk_init();
    // The flash client creates its lock on first use without protection against a second caller,
    // so it is opened here, before any task can use flash.
    (void)bk_flash_driver_init();
    const auto status = rtos_create_thread(
        nullptr, BEKEN_APPLICATION_PRIORITY, "newmota", newmota_task, kNewmotaStackSize, nullptr);
    if (status != kNoErr) {
        // The raw form prints at every SDK_LOG_LEVEL.
        BK_LOG_RAW("RTM: Newmota task creation failed (%d)\r\n", static_cast<int>(status));
    }
    return 0;
}
