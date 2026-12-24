/*
  tfl_features.cpp - Host check of the TFL features against Edge Impulse

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file tfl_features.cpp
 * @brief Compares MFE and MFCC features with values from Edge Impulse's Python code.
 *
 * A difference here makes models recognize worse on the device without any visible error.
 */
#include "services/berry/modules/tfl/feature_extractor.h"
#include "tfl_features_reference.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace newmota::platform {
void* allocate_large(std::size_t bytes) {
    // Starts from garbage, so a value that begin() leaves unset shows up.
    auto* const data = std::malloc(bytes);
    if (data)
        std::memset(data, 0x7f, bytes);
    return data;
}

void free_large(void* data) {
    std::free(data);
}
} // namespace newmota::platform

namespace {
constexpr int kSamples = 16000;
constexpr int kSamplesPerMs = 16;
/** @brief A quarter of the 8-bit step of an MFE model input. */
constexpr float kMfeTolerance = 0.001F;
/** @brief MFCC values span tens; their 8-bit step is about 0.1 to 0.5. */
constexpr float kMfccTolerance = 0.01F;

std::array<std::int16_t, kSamples> samples{};

int triangle(int i, int period, int amplitude) {
    return std::abs(i % period * 4 * amplitude / period - 2 * amplitude) - amplitude;
}

/** @brief Python's floor division for a positive divisor. */
int floor_divide(int value, int divisor) {
    return value >= 0 ? value / divisor : -((-value + divisor - 1) / divisor);
}

/** @brief The same integer signals as tools/tfl_train/make_reference.py. */
void make_signal(const char* kind) {
    std::uint32_t state = 1;
    for (int i = 0; i < kSamples; ++i) {
        state = state * 1664525U + 1013904223U;
        const auto noise = static_cast<int>(state >> 24U);
        int value = 0;
        if (!std::strcmp(kind, "speech")) {
            const auto tone =
                triangle(i, 133, 6000) + triangle(i, 41, 3000) + triangle(i, 11, 1500);
            value = floor_divide(tone * (i % 4000), 4000) + noise - 128;
        } else if (!std::strcmp(kind, "quiet"))
            value = (noise >> 5) - 4;
        else if (!std::strcmp(kind, "full"))
            value = i / 19 % 2 == 0 ? 32767 : -32768;
        samples[static_cast<std::size_t>(i)] = static_cast<std::int16_t>(value);
    }
}
} // namespace

int main() {
    int failures = 0;
    float worst_mfe{}, worst_mfcc{};
    for (const auto& c : kCases) {
        make_signal(c.signal);
        newmota::tfl::FeatureConfig config{};
        config.frame_samples = static_cast<std::uint16_t>(c.frame_ms * kSamplesPerMs);
        config.fft_size = static_cast<std::uint16_t>(c.fft_size);
        config.filters = static_cast<std::uint8_t>(c.filters);
        config.coefficients = static_cast<std::uint8_t>(c.coefficients);
        config.noise_floor_db = static_cast<std::uint8_t>(c.noise_floor_db);
        config.preemphasis = static_cast<float>(c.preemphasis) / 100.0F;
        newmota::tfl::FeatureExtractor extractor;
        if (!extractor.begin(config)) {
            std::fprintf(stderr, "begin failed: %s, %d ms\n", c.signal, c.frame_ms);
            return 1;
        }
        std::array<float, 40> features{};
        const auto start = static_cast<std::size_t>(c.frame * c.stride_ms * kSamplesPerMs);
        // Edge Impulse takes the last sample of the recording as the one before the first.
        const auto previous = samples[start ? start - 1U : samples.size() - 1U];
        // Twice, as the second result must not depend on the first.
        extractor.compute(samples.data() + start, previous, features.data());
        extractor.compute(samples.data() + start, previous, features.data());
        auto& worst = c.coefficients ? worst_mfcc : worst_mfe;
        const auto tolerance = c.coefficients ? kMfccTolerance : kMfeTolerance;
        for (std::size_t i = 0; i < extractor.feature_count(); ++i) {
            const auto difference = std::fabs(features[i] - c.features[i]);
            if (!(difference <= tolerance)) {
                std::fprintf(stderr,
                    "%s %d/%d ms, %d filters, %d coefficients, frame %d: "
                    "feature %zu is %g, expected %g\n",
                    c.signal, c.frame_ms, c.stride_ms, c.filters, c.coefficients, c.frame, i,
                    double(features[i]), double(c.features[i]));
                ++failures;
            }
            if (difference > worst)
                worst = difference;
        }
    }
    if (failures)
        return 1;
    std::printf("tfl-features: ok, largest difference MFE %g, MFCC %g\n", double(worst_mfe),
        double(worst_mfcc));
    return 0;
}
