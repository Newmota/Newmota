/*
  slot_table.h - Fixed-capacity slot table owned on the heap while any slot is in use

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file slot_table.h
 * @brief Fixed-capacity slot table that holds no memory while no slot is in use.
 *
 * An open/close service acquires the table before its first side effect and releases it once
 * its last slot is free. A faulted or quarantined slot counts as in use, so its state outlives
 * every uncertain native cleanup. While the table is released, size() is zero and iteration
 * visits nothing, so handle lookups fail as for a stale handle. Releasing frees the slots: a
 * caller must not keep a slot reference or iterator across a call that can release the table.
 */
#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <new>

namespace newmota::support {

template <class T, std::size_t N> class SlotTable final {
  public:
    /** @brief Slots the table holds once acquired. */
    static constexpr std::size_t kCapacity = N;

    /**
     * @brief Allocates the value-initialized slots unless they exist already.
     * @return false when no memory is free; the table stays released.
     */
    [[nodiscard]] bool acquire() {
        if (!slots_)
            slots_.reset(new (std::nothrow) std::array<T, N>{});
        return slots_ != nullptr;
    }

    /** @brief Frees the slots when @p in_use reports none of them in use. */
    template <class InUse> void release_unused(InUse in_use) {
        if (!slots_)
            return;
        for (const auto& slot : *slots_)
            if (in_use(slot))
                return;
        slots_.reset();
    }

    /** @brief Returns the slot count: kCapacity while acquired, zero otherwise. */
    [[nodiscard]] std::size_t size() const { return slots_ ? N : 0U; }

    /** @brief Returns one slot; @p index must be below size(). */
    [[nodiscard]] T& operator[](std::size_t index) { return (*slots_)[index]; }

    [[nodiscard]] const T& operator[](std::size_t index) const { return (*slots_)[index]; }

    [[nodiscard]] T* begin() { return slots_ ? slots_->data() : nullptr; }

    [[nodiscard]] T* end() { return slots_ ? slots_->data() + N : nullptr; }

    [[nodiscard]] const T* begin() const { return slots_ ? slots_->data() : nullptr; }

    [[nodiscard]] const T* end() const { return slots_ ? slots_->data() + N : nullptr; }

  private:
    std::unique_ptr<std::array<T, N>> slots_{};
};

} // namespace newmota::support
