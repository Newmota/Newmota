/*
  sample_window.h - Overlapping audio frames for TFL

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file sample_window.h
 * @brief Cuts a stream of samples into frames that start one stride apart.
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

namespace newmota::tfl {
/** @brief Holds one frame and the sample before it. The stride may be shorter or longer than the
 * frame. One task owns it. */
class SampleWindow {
  public:
    /** @return False when memory is short. */
    bool begin(const std::size_t frame, const std::size_t stride) {
        size_ = frame + 1U;
        stride_ = stride;
        filled_ = 1U; // Silence before the first sample.
        skip_ = 0U;
        samples_.reset(new (std::nothrow) std::int16_t[size_]{});
        return samples_ != nullptr;
    }

    /** @brief Where the next samples go; @p count receives how many fit. */
    std::int16_t* space(std::size_t& count) {
        // Samples between two frames pass through the empty window.
        count = skip_ != 0U ? std::min(skip_, size_) : size_ - filled_;
        return samples_.get() + filled_;
    }

    /** @brief Accepts @p count samples written to space(). */
    void commit(const std::size_t count) {
        if (skip_ != 0U)
            skip_ -= count;
        else
            filled_ += count;
    }

    /** @brief Reports a complete frame; space() has no room until advance(). */
    bool ready() const { return filled_ == size_; }

    const std::int16_t* frame() const { return samples_.get() + 1; }

    /** @brief The sample directly before the frame. */
    std::int16_t previous() const { return samples_[0]; }

    /** @brief Moves on by one stride and keeps the samples the next frame shares with this one. */
    void advance() {
        filled_ = stride_ < size_ ? size_ - stride_ : 0U;
        skip_ = stride_ < size_ ? 0U : stride_ - size_;
        std::memmove(
            samples_.get(), samples_.get() + (size_ - filled_), filled_ * sizeof(std::int16_t));
    }

  private:
    std::unique_ptr<std::int16_t[]> samples_{};
    std::size_t size_{}, stride_{}, filled_{}, skip_{};
};
} // namespace newmota::tfl
