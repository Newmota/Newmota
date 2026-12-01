/*
  gas_index.cpp - Sensirion gas index algorithm for SGP40 and SGP41

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file gas_index.cpp
 * @brief Port of `sensirion_gas_index_algorithm.c` 3.2.0 with its float operations kept in the
 * same order, so it computes the reference's values (checked on the host against the reference
 * for VOC and NOx). The tuning is the default (no set_tuning_parameters) and the sampling
 * interval one second, so their derived terms are compile-time constants; the reference's
 * per-call sigmoid parameters are function arguments. `newmota_expf` replaces `expf`, which
 * would link newlib's float set (newmota/float_math.h). Derived from the reference in Tasmota's
 * lib/lib_i2c/arduino-i2c-sgp41; upstream notice follows.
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

#include "drivers/sensors/gas_index.h"
#include "newmota/float_math.h"
#include <cmath>

namespace newmota::gas_index {
namespace {
// Sensirion's algorithm constants (GasIndexAlgorithm_* in the reference header).
constexpr float kSamplingInterval = 1.f; // The frame polls once per second.
constexpr float kInitialBlackout = 45.f;
constexpr float kIndexGain = 230.f;
constexpr float kSrawStdInitial = 50.f;
constexpr float kSrawStdBonusVoc = 220.f;
constexpr float kSrawStdNox = 2000.f;
constexpr float kTauMeanHours = 12.f;
constexpr float kTauVarianceHours = 12.f;
constexpr float kTauInitialVariance = 2500.f;
constexpr float kInitTransitionMean = 0.01f;
constexpr float kInitTransitionVariance = 0.01f;
constexpr float kGatingThresholdInitial = 510.f;
constexpr float kGatingThresholdTransition = 0.09f;
constexpr float kGatingMaxRatio = 0.3f;
constexpr float kSigmoidL = 500.f;
constexpr float kLowpassTauFast = 20.0f;
constexpr float kLowpassTauSlow = 500.0f;
constexpr float kLowpassAlpha = -0.2f;
constexpr float kGammaScaling = 64.f;
constexpr float kAdditionalGammaMeanScaling = 8.f;
constexpr float kFix16Max = 32767.f;

// Terms the reference derives from the sampling interval and default tuning at init.
constexpr float kGammaMean =
    ((kAdditionalGammaMeanScaling * kGammaScaling) * (kSamplingInterval / 3600.f)) /
    (kTauMeanHours + (kSamplingInterval / 3600.f));
constexpr float kGammaVariance = (kGammaScaling * (kSamplingInterval / 3600.f)) /
                                 (kTauVarianceHours + (kSamplingInterval / 3600.f));
constexpr float kGammaInitialVariance =
    (kGammaScaling * kSamplingInterval) / (kTauInitialVariance + kSamplingInterval);
constexpr float kLowpassA1 = kSamplingInterval / (kLowpassTauFast + kSamplingInterval);
constexpr float kLowpassA2 = kSamplingInterval / (kLowpassTauSlow + kSamplingInterval);

/** @brief Default tuning of one kind, as GasIndexAlgorithm_init_with_sampling_interval. */
struct Tuning {
    float index_offset;
    std::int32_t sraw_minimum;
    float gating_max_minutes;
    float init_duration_mean;
    float init_duration_variance;
    float gating_threshold;
    float gamma_initial_mean;
    float sigmoid_x0;
    float sigmoid_k;
};

constexpr float initial_mean_gamma(const float tau) {
    return ((kAdditionalGammaMeanScaling * kGammaScaling) * kSamplingInterval) /
           (tau + kSamplingInterval);
}

constexpr Tuning kTuning[]{
    {100.f, 20000, (60.f * 3.f), (3600.f * 0.75f), (3600.f * 1.45f), 340.f,
        initial_mean_gamma(20.f), 213.f, -0.0065f},
    {1.f, 10000, (60.f * 12.f), (3600.f * 4.75f), (3600.f * 5.70f), 30.f,
        initial_mean_gamma(1200.f), 614.f, -0.0101f},
};

/** @brief The estimator's sigmoid with its parameters passed in. */
float sigmoid(const float x0, const float k, const float sample) {
    const float x = k * (sample - x0);
    if (x < -50.f)
        return 1.f;
    if (x > 50.f)
        return 0.f;
    return 1.f / (1.f + newmota_expf(x));
}

void calculate_gamma(State& s, const Tuning& t) {
    constexpr float uptime_limit = kFix16Max - kSamplingInterval;
    if (s.uptime_gamma < uptime_limit)
        s.uptime_gamma = s.uptime_gamma + kSamplingInterval;
    if (s.uptime_gating < uptime_limit)
        s.uptime_gating = s.uptime_gating + kSamplingInterval;
    const float sigmoid_gamma_mean =
        sigmoid(t.init_duration_mean, kInitTransitionMean, s.uptime_gamma);
    const float gamma_mean =
        kGammaMean + ((t.gamma_initial_mean - kGammaMean) * sigmoid_gamma_mean);
    const float gating_threshold_mean =
        t.gating_threshold + ((kGatingThresholdInitial - t.gating_threshold) *
                                 sigmoid(t.init_duration_mean, kInitTransitionMean,
                                     s.uptime_gating));
    const float sigmoid_gating_mean =
        sigmoid(gating_threshold_mean, kGatingThresholdTransition, s.gas_index);
    s.gamma_mean = sigmoid_gating_mean * gamma_mean;
    const float sigmoid_gamma_variance =
        sigmoid(t.init_duration_variance, kInitTransitionVariance, s.uptime_gamma);
    const float gamma_variance =
        kGammaVariance + ((kGammaInitialVariance - kGammaVariance) *
                             (sigmoid_gamma_variance - sigmoid_gamma_mean));
    const float gating_threshold_variance =
        t.gating_threshold + ((kGatingThresholdInitial - t.gating_threshold) *
                                 sigmoid(t.init_duration_variance, kInitTransitionVariance,
                                     s.uptime_gating));
    const float sigmoid_gating_variance =
        sigmoid(gating_threshold_variance, kGatingThresholdTransition, s.gas_index);
    s.gamma_variance = sigmoid_gating_variance * gamma_variance;
    s.gating_minutes =
        s.gating_minutes + ((kSamplingInterval / 60.f) *
                               (((1.f - sigmoid_gating_mean) * (1.f + kGatingMaxRatio)) -
                                   kGatingMaxRatio));
    if (s.gating_minutes < 0.f)
        s.gating_minutes = 0.f;
    if (s.gating_minutes > t.gating_max_minutes)
        s.uptime_gating = 0.f;
}

void estimate(State& s, const Tuning& t, float sraw) {
    if (!s.estimator_initialized) {
        s.estimator_initialized = true;
        s.sraw_offset = sraw;
        s.mean = 0.f;
        return;
    }
    if (s.mean >= 100.f || s.mean <= -100.f) {
        s.sraw_offset = s.sraw_offset + s.mean;
        s.mean = 0.f;
    }
    sraw = sraw - s.sraw_offset;
    calculate_gamma(s, t);
    const float delta = (sraw - s.mean) / kGammaScaling;
    const float c = delta < 0.f ? s.deviation - delta : s.deviation + delta;
    float scaling = 1.f;
    if (c > 1440.f)
        scaling = (c / 1440.f) * (c / 1440.f);
    s.deviation = std::sqrt(scaling * (kGammaScaling - s.gamma_variance)) *
                  std::sqrt((s.deviation * (s.deviation / (kGammaScaling * scaling))) +
                            (((s.gamma_variance * delta) / scaling) * delta));
    s.mean = s.mean + ((s.gamma_mean * delta) / kAdditionalGammaMeanScaling);
}

float mox_model(const State& s, const Kind kind, const float sraw) {
    if (kind == Kind::nox)
        return ((sraw - s.mox_mean) / kSrawStdNox) * kIndexGain;
    return ((sraw - s.mox_mean) / (-1.f * (s.mox_deviation + kSrawStdBonusVoc))) * kIndexGain;
}

/** @brief The scaled sigmoid. Without tuning the index offset equals its default, so the
 * reference's offset ratio for negative samples is 1 and its NOx test (default 1) is the kind.
 */
float sigmoid_scaled(const Tuning& t, const Kind kind, const float sample) {
    const float x = t.sigmoid_k * (sample - t.sigmoid_x0);
    if (x < -50.f)
        return kSigmoidL;
    if (x > 50.f)
        return 0.f;
    if (sample >= 0.f) {
        const float shift = kind == Kind::nox ? ((500.f / 499.f) * (1.f - t.index_offset))
                                              : ((kSigmoidL - (5.f * t.index_offset)) / 4.f);
        return ((kSigmoidL + shift) / (1.f + newmota_expf(x))) - shift;
    }
    return kSigmoidL / (1.f + newmota_expf(x));
}

float lowpass(State& s, const float sample) {
    auto& x = s.lowpass;
    if (!s.lowpass_initialized) {
        x[0] = x[1] = x[2] = sample;
        s.lowpass_initialized = true;
    }
    x[0] = ((1.f - kLowpassA1) * x[0]) + (kLowpassA1 * sample);
    x[1] = ((1.f - kLowpassA2) * x[1]) + (kLowpassA2 * sample);
    float abs_delta = x[0] - x[1];
    if (abs_delta < 0.f)
        abs_delta = -1.f * abs_delta;
    const float f1 = newmota_expf(kLowpassAlpha * abs_delta);
    const float tau_a = ((kLowpassTauSlow - kLowpassTauFast) * f1) + kLowpassTauFast;
    const float a3 = kSamplingInterval / (kSamplingInterval + tau_a);
    x[2] = ((1.f - a3) * x[2]) + (a3 * sample);
    return x[2];
}
} // namespace

void reset(State& state) {
    state = {};
    state.deviation = kSrawStdInitial;
    state.mox_deviation = kSrawStdInitial;
}

std::int32_t process(State& s, const Kind kind, std::int32_t sraw) {
    const auto& t = kTuning[static_cast<unsigned>(kind)];
    if (s.uptime <= kInitialBlackout) {
        s.uptime = s.uptime + kSamplingInterval;
    } else {
        if (sraw > 0 && sraw < 65000) {
            if (sraw < t.sraw_minimum + 1)
                sraw = t.sraw_minimum + 1;
            else if (sraw > t.sraw_minimum + 32767)
                sraw = t.sraw_minimum + 32767;
            s.sraw = static_cast<float>(sraw - t.sraw_minimum);
        }
        if (kind == Kind::voc || s.estimator_initialized) {
            s.gas_index = mox_model(s, kind, s.sraw);
            s.gas_index = sigmoid_scaled(t, kind, s.gas_index);
        } else {
            s.gas_index = t.index_offset;
        }
        s.gas_index = lowpass(s, s.gas_index);
        if (s.gas_index < 0.5f)
            s.gas_index = 0.5f;
        if (s.sraw > 0.f) {
            estimate(s, t, s.sraw);
            s.mox_deviation = s.deviation;
            s.mox_mean = s.mean + s.sraw_offset;
        }
    }
    return static_cast<std::int32_t>(s.gas_index + 0.5f);
}
} // namespace newmota::gas_index
