/*
  spinlock_guard.h - Exclusion between tasks and interrupts on both AP cores

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <cstdint>

extern "C" {
#include <common/bk_err.h>
// Needs bk_err.h before it.
#include <spinlock.h>
}

namespace newmota::platform::armino {

/**
 * @brief Masks interrupts on this core and holds a spinlock against the other one.
 *
 * The AP image runs one FreeRTOS on two cores, so masking interrupts alone excludes nothing on the
 * second core. Declare each lock with SPINLOCK_SECTION: it has to lie in the RAM both cores share
 * for exclusive access (SDK ap/middleware/driver/spinlock/spinlock.h).
 */
class SpinlockGuard final {
  public:
    explicit SpinlockGuard(volatile spinlock_t& lock) : lock_(lock) {
        spin_lock_irqsave(&lock_, saved_);
    }

    ~SpinlockGuard() { spin_unlock_irqrestore(&lock_, saved_); }

    SpinlockGuard(const SpinlockGuard&) = delete;
    SpinlockGuard& operator=(const SpinlockGuard&) = delete;

  private:
    volatile spinlock_t& lock_;
    std::uint32_t saved_{};
};

} // namespace newmota::platform::armino
