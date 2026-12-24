/*
  log_ring.h - Text lines from the inference task for TFL.log()

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file log_ring.h
 * @brief Passes text lines from one task to another without waiting.
 */
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace newmota::tfl {
/** @brief One producer, one consumer. A line that does not fit is dropped. */
class LogRing {
  public:
    /** @brief Longest line, with its terminator. */
    static constexpr std::size_t kLineCapacity = 128U;

    void push(const char* const text, const std::size_t size) {
        auto head = head_.load(std::memory_order_relaxed);
        if (kCapacity - (head - tail_.load(std::memory_order_acquire)) < size + 1U)
            return;
        for (std::size_t i = 0; i < size; ++i)
            text_[head++ % kCapacity] = text[i];
        text_[head++ % kCapacity] = '\0';
        head_.store(head, std::memory_order_release);
    }

    /** @brief Takes the oldest line. @return False when there is none. */
    bool pop(char* const line) {
        auto tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire))
            return false;
        std::size_t size = 0U;
        do
            line[size] = text_[tail++ % kCapacity];
        while (line[size++] != '\0');
        tail_.store(tail, std::memory_order_release);
        return true;
    }

  private:
    static constexpr std::uint32_t kCapacity = 1024U; // As Tasmota.
    std::array<char, kCapacity> text_{};
    std::atomic<std::uint32_t> head_{0}, tail_{0};
};
} // namespace newmota::tfl
