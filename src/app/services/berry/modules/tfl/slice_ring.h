/*
  slice_ring.h - Latest slices of a stream, passed between two tasks for TFL

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file slice_ring.h
 * @brief Lets one task read the newest slices while another writes the next one.
 *
 * Uses plain atomic loads and stores only, because PSRAM has no exclusive access on some chips.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

namespace newmota::tfl {
/** @brief One producer, one consumer. The producer never waits. */
class SliceRing {
  public:
    /** @param slices Slices per copy(). @return False when memory is short. */
    bool begin(const std::size_t slice_bytes, const std::size_t slices) {
        slice_bytes_ = slice_bytes;
        slices_ = slices;
        written_.store(0U, std::memory_order_relaxed);
        data_.reset(new (std::nothrow) std::uint8_t[slice_bytes * (slices + 1U)]{});
        return data_ != nullptr;
    }

    std::size_t slice_bytes() const { return slice_bytes_; }

    /** @brief Slices published so far. */
    std::uint32_t written() const { return written_.load(std::memory_order_acquire); }

    /** @brief Producer: the slice to fill next; copy() does not read it before publish(). */
    std::uint8_t* next() { return slot(written_.load(std::memory_order_relaxed)); }

    void publish() {
        written_.store(written_.load(std::memory_order_relaxed) + 1U, std::memory_order_release);
        // The producer's next writes must not become visible before the new count.
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    /** @brief Consumer: copies the newest slices, oldest first.
     * @param size Bytes to copy at most, counted from the oldest slice.
     * @param copied Receives written() as of the copied slices, which may be newer than the
     * caller's last look; unchanged on failure.
     * @return False when the producer overtook every attempt; the copy is then unusable.
     */
    bool copy(std::uint8_t* const out, const std::size_t size, std::uint32_t& copied) const {
        for (int attempt = 0; attempt < 4; ++attempt) {
            const auto written = this->written();
            std::size_t done = 0U;
            for (std::size_t i = 0; i < slices_ && done < size; ++i) {
                const auto bytes = size - done < slice_bytes_ ? size - done : slice_bytes_;
                // The slot after the newest slice is being written; the oldest one follows it.
                std::memcpy(out + done, slot(written + 1U + static_cast<std::uint32_t>(i)), bytes);
                done += bytes;
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            // One more published slice means that the oldest one here is being overwritten.
            if (this->written() == written) {
                copied = written;
                return true;
            }
        }
        return false;
    }

  private:
    std::uint8_t* slot(const std::uint32_t index) const {
        return data_.get() + index % (slices_ + 1U) * slice_bytes_;
    }

    std::unique_ptr<std::uint8_t[]> data_{};
    std::size_t slice_bytes_{}, slices_{};
    std::atomic<std::uint32_t> written_{0};
};
} // namespace newmota::tfl
