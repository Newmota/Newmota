/*
  fft.h - Complex FFT for the audio features

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file fft.h
 * @brief One complex FFT interface over the DSP library of the chip or the portable transform.
 *
 * esp-dsp's assembly kernels run on the S3 and P4 and, with TFL, on the ESP32 (USE_ESP_DSP),
 * CMSIS-DSP on Cortex-M33 chips (USE_CMSIS_DSP) and the portable radix-2 transform below elsewhere.
 * The choice is made at build time and all give the same bins.
 */
#pragma once

#include "newmota_features.h"
#if USE_ESP_DSP || USE_CMSIS_DSP
#include "newmota/platform/fft.h"
#endif

#include <cmath>
#include <cstddef>
#include <utility>

namespace newmota::audio::fft {
/** @brief Alignment, in bytes, of the data and twiddle buffers: the esp-dsp kernels load 64-bit
 * pairs, and 16 bytes also suits the vector unit.
 */
inline constexpr std::size_t kAlignment = 16;
/** @brief Twiddle floats per FFT point; CMSIS-DSP's tables are constants in flash. */
inline constexpr std::size_t kTwiddleFloatsPerPoint = USE_CMSIS_DSP ? 0U : 1U;

/** @brief Fills the table of n * kTwiddleFloatsPerPoint floats for transforms of @p n points. */
inline void prepare([[maybe_unused]] float* twiddle, [[maybe_unused]] std::size_t n) {
#if USE_ESP_DSP
    platform::fft::prepare(twiddle, n);
#elif !USE_CMSIS_DSP
    constexpr double kTwoPi = 6.283185307179586;
    for (std::size_t i = 0; i < n / 2U; ++i) {
        const auto angle = kTwoPi * static_cast<double>(i) / static_cast<double>(n);
        twiddle[2U * i] = static_cast<float>(std::cos(angle));
        twiddle[2U * i + 1U] = static_cast<float>(std::sin(angle));
    }
#endif
}

/** @brief Transforms @p n interleaved complex points (re, im) in place, in natural order.
 *
 * @p n is a power of two that the chosen library supports, see newmota/platform/fft.h.
 */
inline void forward(float* const d, const float* const twiddle, const std::size_t n) {
#if USE_ESP_DSP || USE_CMSIS_DSP
    platform::fft::forward(d, twiddle, n);
#else
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        auto bit = n >> 1U;
        for (; j & bit; bit >>= 1U)
            j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(d[2U * i], d[2U * j]);
            std::swap(d[2U * i + 1U], d[2U * j + 1U]);
        }
    }
    // Radix-2 decimation in time.
    for (std::size_t length = 2; length <= n; length <<= 1U) {
        const auto half = length / 2U;
        const auto step = n / length;
        for (std::size_t start = 0; start < n; start += length)
            for (std::size_t k = 0; k < half; ++k) {
                const auto wr = twiddle[2U * k * step];
                const auto ws = twiddle[2U * k * step + 1U];
                auto* const lo = d + 2U * (start + k);
                auto* const hi = lo + 2U * half;
                const auto tr = hi[0] * wr + hi[1] * ws;
                const auto ti = hi[1] * wr - hi[0] * ws;
                hi[0] = lo[0] - tr;
                hi[1] = lo[1] - ti;
                lo[0] += tr;
                lo[1] += ti;
            }
    }
#endif
}
} // namespace newmota::audio::fft
