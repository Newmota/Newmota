/*
  host.cpp - The device feature extractor as a host library

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file host.cpp
 * @brief C entry point for train.py, so training computes features with the firmware's own code.
 */
#include "services/berry/modules/tfl/feature_extractor.h"

#include <cstdlib>

namespace newmota::platform {
void* allocate_large(std::size_t bytes) {
    return std::malloc(bytes);
}

void free_large(void* data) {
    std::free(data);
}
} // namespace newmota::platform

/**
 * @brief Computes the features of @p clips recordings.
 * @param samples Per clip, the sample before the window and then the window itself.
 * @param clip_samples Samples per clip, including the first one.
 * @param features Receives clips * frames * feature_count values.
 * @return Features per frame, or 0 when the settings are not possible.
 */
extern "C" int tfl_features(int frame_samples, int stride_samples, int fft_size, int filters,
    int coefficients, int noise_floor_db, float preemphasis, const std::int16_t* samples, int clips,
    int clip_samples, int frames, float* features) {
    newmota::tfl::FeatureConfig config{};
    config.frame_samples = static_cast<std::uint16_t>(frame_samples);
    config.fft_size = static_cast<std::uint16_t>(fft_size);
    config.filters = static_cast<std::uint8_t>(filters);
    config.coefficients = static_cast<std::uint8_t>(coefficients);
    config.noise_floor_db = static_cast<std::uint8_t>(noise_floor_db);
    config.preemphasis = preemphasis;
    newmota::tfl::FeatureExtractor extractor;
    if (!extractor.begin(config))
        return 0;
    for (int clip = 0; clip < clips; ++clip, samples += clip_samples)
        for (int frame = 0; frame < frames; ++frame) {
            const auto* const start = samples + 1 + frame * stride_samples;
            extractor.compute(start, start[-1], features);
            features += extractor.feature_count();
        }
    return static_cast<int>(extractor.feature_count());
}
