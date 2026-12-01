/*
  gas_index.h - Sensirion gas index algorithm for SGP40 and SGP41

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file gas_index.h
 * @brief Sensirion's gas index algorithm (VOC and NOx), as `sensirion_gas_index_algorithm` 3.2.0.
 *
 * Floating point as the reference, the one exception to integer-only frame drivers. The tuning
 * is Sensirion's default for each kind and the sampling interval is fixed at one second, the
 * sensor frame's poll, so both are constants and only the learned state is kept per index.
 * Derived from the reference in Tasmota's lib/lib_i2c/arduino-i2c-sgp41; upstream notice follows.
 */
/*
 * Copyright (c) 2022, Sensirion AG
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * * Redistributions of source code must retain the above copyright notice, this
 *   list of conditions and the following disclaimer.
 *
 * * Redistributions in binary form must reproduce the above copyright notice,
 *   this list of conditions and the following disclaimer in the documentation
 *   and/or other materials provided with the distribution.
 *
 * * Neither the name of Sensirion AG nor the names of its
 *   contributors may be used to endorse or promote products derived from
 *   this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */
#pragma once
#include <cstdint>

namespace newmota::gas_index {
/** @brief Which index one state computes: VOC (SGP40, SGP41) or NOx (SGP41). */
enum class Kind : std::uint8_t { voc, nox };

/** @brief Learned state of one index; zero it with reset() before the first sample. */
struct State {
    float uptime;    ///< Samples into the initial blackout (one per second).
    float sraw;      ///< Last valid raw signal above the kind's minimum.
    float gas_index; ///< Unrounded index of the last sample.
    // Mean and variance estimator.
    float mean;
    float sraw_offset;
    float deviation;
    float gamma_mean;
    float gamma_variance;
    float uptime_gamma;
    float uptime_gating;
    float gating_minutes;
    // MOX model: the estimator's deviation and mean as of the previous sample.
    float mox_deviation;
    float mox_mean;
    // Adaptive low-pass filter.
    float lowpass[3];
    bool estimator_initialized;
    bool lowpass_initialized;
};

/** @brief Starts over with the initial blackout and learning phase (GasIndexAlgorithm_reset). */
void reset(State& state);

/** @brief Feeds one raw signal, taken one second after the previous one.
 * @param sraw SRAW_VOC or SRAW_NOX ticks; values outside 1..64999 keep the last valid one.
 * @return The index, 1..500, or 0 during the first 46 samples (initial blackout).
 */
[[nodiscard]] std::int32_t process(State& state, Kind kind, std::int32_t sraw);
} // namespace newmota::gas_index
