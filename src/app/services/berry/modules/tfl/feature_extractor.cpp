/*
  feature_extractor.cpp - Mel features of one audio frame for TFL

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Adapted from Tasmota mfcc.h, Copyright (C) 2022 Christian Baars, GPL version 3 or later, which
  is based on https://github.com/astorfi/speechpy and mfcc.cpp of
  https://github.com/AIWintermuteAI/Speech-to-Intent-Micro.
*/
/** @file feature_extractor.cpp
 * @brief Pre-emphasis, real FFT, mel filters and the MFE or MFCC output stage.
 *
 * Two steps keep the working memory near 4 KiB for a 512-point FFT. The real transform runs as a
 * complex one of half the size. The mel filters are not stored: neighbouring triangles share their
 * corners and add up to one between them, so the corners alone define every weight.
 */
#include "services/berry/modules/tfl/feature_extractor.h"

#include "drivers/audio/fft.h"

#include <algorithm>
#include <cmath>
#include <memory>

namespace newmota::tfl {
namespace {
namespace fft = audio::fft;

constexpr std::size_t kMinimumFftSize = 256;
constexpr std::size_t kMaximumFftSize = 4096;
constexpr std::size_t kAlignmentFloats = fft::kAlignment / sizeof(float);
constexpr double kPi = 3.141592653589793;
/** @brief MFE takes samples as -1..1, MFCC as 16-bit numbers. */
constexpr float kFullScale = 32768.0F;
/** @brief Edge Impulse's stand-in for an energy of zero, which has no logarithm. */
constexpr float kZeroEnergy = 1e-10F;
/** @brief The MFE range is the noise floor to +12 dB. */
constexpr float kHeadroomDb = 12.0F;

double mel(double hz) {
    return 1127.0 * std::log(1.0 + hz / 700.0);
}

double hertz(double mel) {
    return 700.0 * (std::exp(mel / 1127.0) - 1.0);
}

float nonzero(float energy) {
    return energy > 0.0F ? energy : kZeroEnergy;
}

/** @brief Rounds a float count up, so the next buffer keeps the FFT's alignment. */
std::size_t aligned(std::size_t floats) {
    return (floats + kAlignmentFloats - 1U) / kAlignmentFloats * kAlignmentFloats;
}
} // namespace

bool FeatureExtractor::begin(const FeatureConfig& config) {
    end();
    const std::size_t size = config.fft_size;
    if (size < kMinimumFftSize || size > kMaximumFftSize || (size & (size - 1U)) != 0U ||
        !config.frame_samples || !config.filters || config.low_hz >= config.high_hz ||
        config.high_hz * 2U > config.sample_rate)
        return false;
    const auto half = size / 2U;
    const std::size_t filters = config.filters;
    const std::size_t corners = filters + 2U;
    const auto twiddles = aligned(half * fft::kTwiddleFloatsPerPoint);
    const auto period = config.coefficients ? 4U * filters : 0U;
    const auto logarithms = config.coefficients ? filters : 0U;
    // allocate_large() guarantees only the heap's own alignment, so align by hand.
    const auto count = kAlignmentFloats + size + twiddles + half + period + logarithms +
                       (corners * sizeof(std::uint16_t) + sizeof(float) - 1U) / sizeof(float);
    auto* const floats = static_cast<float*>(platform::allocate_large(count * sizeof(float)));
    if (!floats)
        return false;
    std::uninitialized_fill_n(floats, count, 0.0F);
    memory_.reset(floats);
    config_ = config;
    const auto address = reinterpret_cast<std::uintptr_t>(floats);
    data_ =
        floats + (fft::kAlignment - address % fft::kAlignment) % fft::kAlignment / sizeof(float);
    twiddle_ = data_ + size;
    split_ = twiddle_ + twiddles;
    cosine_ = split_ + half;
    energies_ = cosine_ + period;
    corners_ = reinterpret_cast<std::uint16_t*>(energies_ + logarithms);

    fft::prepare(twiddle_, half);
    for (std::size_t k = 0; k < half / 2U; ++k) {
        const auto angle = 2.0 * kPi * static_cast<double>(k + 1U) / static_cast<double>(size);
        split_[2U * k] = static_cast<float>(std::cos(angle));
        split_[2U * k + 1U] = static_cast<float>(std::sin(angle));
    }
    for (std::size_t i = 0; i < period; ++i)
        cosine_[i] = static_cast<float>(
            std::sqrt(2.0 / static_cast<double>(filters)) *
            std::cos(2.0 * kPi * static_cast<double>(i) / static_cast<double>(period)));
    const auto low = mel(config.low_hz);
    const auto step = (mel(config.high_hz) - low) / static_cast<double>(filters + 1U);
    const auto bins_per_hz =
        static_cast<double>(size + 1U) / static_cast<double>(config.sample_rate);
    for (std::size_t i = 0; i < corners; ++i) {
        // speechpy pulls the last corner just below the upper limit.
        const auto hz = i + 1U < corners ? hertz(low + static_cast<double>(i) * step)
                                         : static_cast<double>(config.high_hz) - 0.001;
        std::uninitialized_fill_n(corners_ + i, 1U, static_cast<std::uint16_t>(hz * bins_per_hz));
    }
    scale_ = 1.0F / static_cast<float>(size);
    if (!config.coefficients)
        scale_ /= kFullScale * kFullScale;
    return true;
}

void FeatureExtractor::end() {
    memory_.reset();
}

std::size_t FeatureExtractor::feature_count() const {
    return config_.coefficients ? config_.coefficients : config_.filters;
}

/** @brief Reads transform()'s spectrum: the upper half lies between the bins of the lower one. */
float FeatureExtractor::power(const std::size_t bin) const {
    const std::size_t half = config_.fft_size / 2U;
    return bin <= half / 2U ? data_[2U * bin] : data_[2U * (half - bin) + 1U];
}

/** @brief Replaces the samples in data_ by the power of bins 0 to fft_size / 2, in place. */
void FeatureExtractor::transform() {
    const std::size_t half = config_.fft_size / 2U;
    fft::forward(data_, twiddle_, half);
    const auto sum = data_[0] + data_[1];
    const auto difference = data_[0] - data_[1];
    data_[0] = sum * sum;
    data_[1] = difference * difference;
    // Even samples are the real part and odd ones the imaginary part of the half-size input. Each
    // pair of bins k and half - k gives both parts' transforms, which form the full one.
    for (std::size_t k = 1; k <= half / 2U; ++k) {
        auto* const a = data_ + 2U * k;
        const auto* const b = data_ + 2U * (half - k);
        const auto even_re = 0.5F * (a[0] + b[0]);
        const auto even_im = 0.5F * (a[1] - b[1]);
        const auto odd_re = 0.5F * (a[1] + b[1]);
        const auto odd_im = 0.5F * (b[0] - a[0]);
        const auto c = split_[2U * (k - 1U)];
        const auto s = split_[2U * (k - 1U) + 1U];
        const auto re = c * odd_re + s * odd_im;
        const auto im = c * odd_im - s * odd_re;
        a[0] = (even_re + re) * (even_re + re) + (even_im + im) * (even_im + im);
        a[1] = (even_re - re) * (even_re - re) + (even_im - im) * (even_im - im);
    }
}

/** @brief Applies the triangles, one stretch between two corners at a time.
 *
 * A stretch rises for one filter and falls for the one before it. The weight is 1 at the middle
 * corner, also where two corners share a bin; a filter whose corners all share one bin is empty.
 */
void FeatureExtractor::filter_energies(float* const energies) const {
    const std::size_t filters = config_.filters;
    for (std::size_t i = 0; i <= filters; ++i) {
        const std::size_t first = corners_[i];
        const std::size_t width = corners_[i + 1U] - first;
        float total{}, weighted{};
        for (std::size_t j = 1; j < width; ++j) {
            const auto value = power(first + j);
            total += value;
            weighted += value * static_cast<float>(j);
        }
        const auto rising = width ? weighted / static_cast<float>(width) : 0.0F;
        if (i < filters)
            energies[i] = rising + (corners_[i + 2U] > first ? power(corners_[i + 1U]) : 0.0F);
        if (i)
            energies[i - 1U] += total - rising;
    }
    for (std::size_t i = 0; i < filters; ++i)
        energies[i] = nonzero(energies[i] * scale_);
}

void FeatureExtractor::compute(
    const std::int16_t* const frame, const std::int16_t previous_sample, float* const features) {
    const std::size_t size = config_.fft_size;
    const auto samples = std::min<std::size_t>(config_.frame_samples, size);
    auto previous = static_cast<float>(previous_sample);
    for (std::size_t i = 0; i < samples; ++i) {
        const auto sample = static_cast<float>(frame[i]);
        data_[i] = sample - config_.preemphasis * previous;
        previous = sample;
    }
    std::fill(data_ + samples, data_ + size, 0.0F);
    transform();
    const std::size_t filters = config_.filters;
    if (!config_.coefficients) {
        filter_energies(features);
        const auto floor_db = static_cast<float>(config_.noise_floor_db);
        for (std::size_t i = 0; i < filters; ++i)
            features[i] =
                std::clamp((10.0F * std::log10(features[i]) + floor_db) / (floor_db + kHeadroomDb),
                    0.0F, 1.0F);
        return;
    }
    filter_energies(energies_);
    for (std::size_t i = 0; i < filters; ++i)
        energies_[i] = std::log(energies_[i]);
    float total{};
    for (std::size_t bin = 0; bin <= size / 2U; ++bin)
        total += power(bin);
    // The first coefficient is the energy of the frame instead of the DCT's constant part.
    features[0] = std::log(nonzero(total * scale_));
    // DCT-II: cos(pi / filters * (i + 0.5) * k) is entry (2 * i + 1) * k of the cosine period.
    const auto period = 4U * filters;
    for (std::size_t k = 1; k < config_.coefficients; ++k) {
        float sum{};
        auto index = k % period;
        for (std::size_t i = 0; i < filters; ++i) {
            sum += cosine_[index] * energies_[i];
            index = (index + 2U * k) % period;
        }
        features[k] = sum;
    }
}
} // namespace newmota::tfl
