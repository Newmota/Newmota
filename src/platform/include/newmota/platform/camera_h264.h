/*
  camera_h264.h - H.264 frames of a hardware encoder and the DVP camera that makes them for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_h264.h
 * @brief What senders need from an H.264 camera, whichever chip encodes.
 *
 * Every backend provides the first part: encoded frames, SPS and PPS, and a keyframe on request.
 * The CSI camera pushes its frames to its senders. A DVP camera with an H.264 encoder
 * (USE_WEBCAM_H264) provides the second part, where sender tasks take the frames themselves.
 */
#pragma once
#include "newmota/platform/camera.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace newmota::platform::camera_h264 {

/** @brief One encoded H.264 access unit in the encoder's output buffer. */
struct Encoded final {
    const std::uint8_t* data;
    std::size_t size;
    bool key;
};

/** @brief The SPS and PPS NAL units without start codes, if captured. */
bool parameter_sets(const std::uint8_t*& sps, std::size_t& sps_size, const std::uint8_t*& pps,
    std::size_t& pps_size);

/** @brief Makes the next encoded frame an IDR, for a viewer that lost the picture; any task. */
void request_keyframe();

/**
 * @brief Finds the next 00 00 01 at or after @p from. @return Its position, or @p size.
 *
 * It looks at every third byte while no start code can be near, since the frames can lie in PSRAM
 * without a cache.
 */
inline std::size_t find_start_code(
    const std::uint8_t* const data, const std::size_t from, const std::size_t size) {
    for (std::size_t i = from + 2; i < size;) {
        if (data[i] > 1)
            i += 3;
        else if (data[i] == 0)
            ++i;
        else if (data[i - 1] == 0 && data[i - 2] == 0)
            return i - 2;
        else
            i += 3;
    }
    return size;
}

/** @brief Splits an Annex B stream into NAL units without start codes. */
template <typename Sink> void for_each_nal(const std::uint8_t* data, std::size_t size, Sink sink) {
    for (auto code = find_start_code(data, 0, size); code < size;) {
        const auto start = code + 3;
        code = find_start_code(data, start, size);
        // The zero before a start code of four bytes belongs to it.
        const auto end = code < size && code > start && data[code - 1] == 0 ? code - 1 : code;
        if (end > start)
            sink(data + start, end - start);
    }
}

/**
 * @brief Returns @p size without the zero bytes at the end of a NAL unit.
 *
 * Annex B allows them between two units, a NAL unit never ends in one, and RTP must not carry them.
 */
constexpr std::size_t trimmed_size(const std::uint8_t* const data, std::size_t size) {
    while (size > 0U && data[size - 1U] == 0U)
        --size;
    return size;
}

/** @brief The NAL units whose start codes lie in the first bytes of an access unit. */
template <typename Sink>
void for_each_leading_nal(const std::uint8_t* data, const std::size_t size, Sink sink) {
    constexpr std::size_t kLeadingBytes = 128; // SPS, PPS and the start of the picture.
    for_each_nal(data, std::min(size, kLeadingBytes), sink);
}

/** @brief Reports whether decoding can start at this access unit; it reads only the first bytes. */
inline bool is_keyframe(const std::uint8_t* const data, const std::size_t size) {
    bool key{};
    for_each_leading_nal(data, size, [&](const std::uint8_t* const nal, std::size_t) {
        const auto type = nal[0] & 0x1fU;
        key = key || type == 5U || type == 7U; // An IDR picture or its SPS.
    });
    return key;
}

// DVP camera with an encoder (USE_WEBCAM_H264) --------------------------------

/** @brief One frame a reader holds, valid until give(). */
struct Frame final {
    Encoded unit{};          ///< Annex B; a keyframe starts with its SPS and PPS.
    std::uint64_t time_us{}; ///< End of encoding, on monotonic_microseconds() without its wrap.
    std::uint32_t sequence{};
    std::uint8_t slot{0xffU};
};

/** @brief Counters since start(). */
struct Info final {
    std::uint32_t frames{}, keyframes{};
    std::uint32_t lost{};        ///< Damaged, too large, or without a free buffer; an IDR follows.
    std::uint32_t skipped{};     ///< Frames that readers went without, by a loss or being slow.
    std::uint32_t fps{}, kbps{}; ///< Of the last full second.
    std::uint32_t last_size{}, max_size{};
    std::size_t buffers{}, buffer_size{};
    bool capturing{};
};

/**
 * @brief Allocates the buffers for @p mode and starts capture in H.264 instead of JPEG.
 *
 * camera::start_clock() comes before it and camera::stop() ends it, as with camera::start(). Both
 * sides of the picture must be multiples of 16. Belongs to the application task. While it runs,
 * camera::take() finds no frame.
 */
[[nodiscard]] camera::Result start(const camera::Mode& mode);

/** @brief Reports whether frames are H.264 now; any task. */
[[nodiscard]] bool capturing();

/**
 * @brief Waits for the frame after @p after_sequence and holds it for the caller; any task.
 *
 * Each reader keeps the sequence of its last frame and gets every frame in order. When the next one
 * is lost, it gets the next keyframe instead, so a predicted frame always follows its predecessor.
 * With 0 it starts at a new keyframe, which this call requests. Sequences go on over a restart.
 * @return false on timeout or when capture stops.
 */
[[nodiscard]] bool take(Frame& frame, std::uint32_t after_sequence, std::uint32_t timeout_ms);

/** @brief Releases a frame returned by take(), also after stop(). */
void give(Frame& frame);

/**
 * @brief Sets how many bits the encoder may spend, from the next frame on; any task.
 *
 * start() begins with WcQuality's default, 12.
 * @param quality 4 to 63 as in camera::set_quality(); lower is better.
 */
void set_quality(std::uint8_t quality);

/**
 * @brief Sets the bit rate that the encoder aims at instead of a quality; any task.
 *
 * It follows the measured frame rate, so it applies after the first second. The next set_quality()
 * or start() ends it.
 */
void set_bitrate(std::uint32_t bits_per_second);

/** @brief Copies the counters; any task. */
[[nodiscard]] Info info();

} // namespace newmota::platform::camera_h264
