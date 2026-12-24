/*
  feature_extractor.h - Mel features of one audio frame for TFL

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Adapted from Tasmota mfcc.h, Copyright (C) 2022 Christian Baars, GPL version 3 or later, which
  is based on https://github.com/astorfi/speechpy and mfcc.cpp of
  https://github.com/AIWintermuteAI/Speech-to-Intent-Micro.
*/
/** @file feature_extractor.h
 * @brief Turns 16-bit audio frames into MFE or MFCC features for a TensorFlow Lite model.
 *
 * The features are those of Edge Impulse's MFE and MFCC blocks, implementation version 4, so a
 * model trained there or with tools/tfl_train sees the same numbers on the device. After Tasmota's
 * mfcc.h, which is based on speechpy.
 */
#pragma once

#include "newmota/platform/platform.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace newmota::tfl {
/** @brief Settings that must match the ones used in training. */
struct FeatureConfig {
    std::uint32_t sample_rate{16000};
    /** @brief Samples per frame. Samples beyond fft_size are ignored, as Edge Impulse does. */
    std::uint16_t frame_samples{};
    /** @brief A power of two from 256 to 4096; a shorter frame is padded with zeros. */
    std::uint16_t fft_size{};
    std::uint8_t filters{};
    /** @brief MFCC coefficients per frame; 0 selects MFE, one value per filter. */
    std::uint8_t coefficients{};
    /** @brief MFE only, as a positive number: 52 means -52 dB. */
    std::uint8_t noise_floor_db{};
    /** @brief Pre-emphasis factor, 0 for none. Edge Impulse's MFE always uses 0.98. */
    float preemphasis{};
    std::uint16_t low_hz{300};
    std::uint16_t high_hz{8000};
};

/** @brief Computes features frame by frame; begin() makes every allocation, compute() none. */
class FeatureExtractor {
  public:
    /** @return False when the configuration is not possible or memory is short. */
    bool begin(const FeatureConfig& config);
    /** @brief Frees the working memory. */
    void end();
    /** @brief Features per frame: the coefficients, or the filters for MFE. */
    std::size_t feature_count() const;
    /**
     * @brief Computes the features of one frame.
     * @param frame frame_samples samples with the gain already applied.
     * @param previous_sample The sample directly before the frame, for pre-emphasis.
     * @param features Receives feature_count() values; MFE lies in 0..1, MFCC is unbounded.
     */
    void compute(const std::int16_t* frame, std::int16_t previous_sample, float* features);

  private:
    float power(std::size_t bin) const;
    void transform();
    void filter_energies(float* energies) const;

    FeatureConfig config_{};
    std::unique_ptr<float, platform::DeleteLarge> memory_{};
    /** @brief The frame, then its half-size complex transform, then its power spectrum. */
    float* data_{};
    float* twiddle_{};
    /** @brief cos and sin that separate the half-size transform into the real one. */
    float* split_{};
    /** @brief MFCC only: one period of the DCT's cosine, and the logarithmic filter energies. */
    float *cosine_{}, *energies_{};
    /** @brief FFT bins of the filters + 2 triangle corners. */
    std::uint16_t* corners_{};
    float scale_{};
};
} // namespace newmota::tfl
