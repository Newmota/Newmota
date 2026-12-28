/*
  camera_h264.cpp - Hardware H.264 capture of the BK7258 for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_h264.cpp
 * @brief Makes H.264 frames from a YUV sensor: YUV buffer, hardware encoder, DMA into PSRAM.
 *
 * camera_capture.h explains the hardware's path and its locking; camera.cpp owns pads and clock.
 * A reset of the encoder makes its next frame an IDR with SPS and PPS. That ends every group of
 * pictures, as in the SDK, and also answers a keyframe request or a lost frame.
 */
#include "newmota/platform/camera_h264.h"

#include "camera_capture.h"
#include "newmota/platform/camera_h264_queue.h"
#include "spinlock_guard.h"

#include <algorithm>
#include <array>
#include <cstring>

extern "C" {
#include <driver/aon_rtc.h>
#include <driver/h264.h>
#include <driver/h264_types.h>
#include <os/mem.h>
}

namespace newmota::platform::camera_h264 {
namespace {

using armino::SpinlockGuard;
using camera::Result;
namespace capture = camera::capture;

/** @brief The YUV buffer holds two rows of macroblocks, 2 bytes per pixel. */
constexpr std::size_t kLineBufferLines = 32;
constexpr std::uint16_t kMacroblock = 16;
constexpr std::uint32_t kMacroblockPixels = std::uint32_t{kMacroblock} * kMacroblock;
/** @brief Frames from one IDR to the next, about 1.5 s; the encoder is set up for the same. */
constexpr std::uint32_t kGroupFrames = H264_GOP_FRAME_CNT;
constexpr std::uint8_t kDefaultQuality = 12;
constexpr std::uint32_t kSecondUs = 1000000;

/** @brief The largest budget of a macroblock in bits: half of a frame buffer. */
constexpr std::uint32_t kMaximumBudget = 256;
/** @brief The share of a keyframe's macroblock against a predicted one, as in the SDK: 8 to 3. */
constexpr std::uint32_t kKeyShare = 8, kPredictedShare = 3;

SPINLOCK_SECTION volatile spinlock_t queue_lock = SPIN_LOCK_INIT;

/** @brief The queue's lock, signal and way to the encoder. */
struct QueuePort final {
    class Guard final {
        SpinlockGuard guard_{queue_lock};
    };

    static void wait(const std::uint32_t timeout_ms) { capture::wait(timeout_ms); }

    static void wake() { capture::wake(); }

    static void request_keyframe() { camera_h264::request_keyframe(); }
};

FrameQueue<QueuePort> queue{};

/** @brief SPS or PPS without start code; written once per start. */
struct ParameterSet final {
    std::array<std::uint8_t, 64> data;
    std::uint8_t size; ///< 0 until the first keyframe.
};

struct Encoder final {
    std::uint8_t* lines{}; ///< The YUV buffer's memory.
    capture::Transfer transfer{};
    std::uint16_t width{}, height{};
    std::uint32_t group{};     ///< Frames since the last reset of the encoder.
    std::uint32_t budget{};    ///< Bits of a predicted macroblock.
    std::uint32_t bitrate{};   ///< Asked for instead of a quality; 0 for none.
    std::uint64_t second_us{}; ///< Start of the current measurement.
    std::uint32_t second_frames{}, second_bytes{};
    std::uint32_t frame_us{}; ///< Measured frame interval; 0 in the first second.
    std::uint32_t fps{}, kbps{};
    ParameterSet sps{}, pps{};
    bool powered{};    ///< YUV buffer and encoder are set up.
    bool active{};     ///< Interrupts may use the members above.
    bool broken{};     ///< An error; the next VSYNC restarts the hardware.
    bool key_wanted{}; ///< A reader waits for a keyframe.
    bool new_budget{}; ///< The encoder does not have the budget yet.
};

Encoder encoder{};

std::uint32_t quality_budget(const std::uint8_t quality) {
    // The default quality, 12, gives 60 bits, the SDK's middle level.
    return std::min(720U / std::max<std::uint32_t>(quality, 1U), kMaximumBudget);
}

/** @brief The budget that keeps a whole group of pictures at the bit rate. */
std::uint32_t bitrate_budget() {
    const auto group_bits =
        std::uint64_t{encoder.bitrate} * encoder.frame_us / kSecondUs * kGroupFrames;
    const auto macroblocks = std::uint32_t{encoder.width} * encoder.height / kMacroblockPixels;
    const auto shares = (kGroupFrames - 1U) * kPredictedShare + kKeyShare;
    const auto budget = group_bits * kPredictedShare / (std::uint64_t{macroblocks} * shares);
    return static_cast<std::uint32_t>(std::clamp<std::uint64_t>(budget, 1U, kMaximumBudget));
}

/** @brief Gives the encoder its budget. Its rate control then finds the quantization itself. */
void apply_budget() {
    encoder.new_budget = false;
    (void)bk_h264_set_quality(
        std::min(encoder.budget * kKeyShare / kPredictedShare, kMaximumBudget), encoder.budget);
}

/** @brief Counts one encoded frame; each second it measures the rates and follows them. */
void measure(const std::uint32_t bytes, const std::uint64_t now_us) {
    if (encoder.second_us == 0U) { // The first frame only starts the clock.
        encoder.second_us = now_us;
        return;
    }
    ++encoder.second_frames;
    encoder.second_bytes += bytes;
    const auto elapsed = static_cast<std::uint32_t>(now_us - encoder.second_us);
    if (elapsed < kSecondUs)
        return;
    encoder.frame_us = elapsed / encoder.second_frames;
    encoder.fps = (kSecondUs + encoder.frame_us / 2U) / encoder.frame_us;
    encoder.kbps =
        static_cast<std::uint32_t>(std::uint64_t{encoder.second_bytes} * 8000U / elapsed);
    encoder.second_us = now_us;
    encoder.second_frames = encoder.second_bytes = 0U;
    if (encoder.bitrate != 0U) {
        encoder.budget = bitrate_budget();
        encoder.new_budget = true;
    }
}

void keep(ParameterSet& set, const std::uint8_t* const nal, const std::size_t size) {
    if (set.size != 0U || size > set.data.size())
        return;
    std::memcpy(set.data.data(), nal, size);
    set.size = static_cast<std::uint8_t>(size);
}

/** @brief Keeps SPS and PPS of the first keyframe; they stay the same until the next start(). */
void keep_parameter_sets(const std::uint8_t* const data, const std::size_t size) {
    if (encoder.sps.size != 0U && encoder.pps.size != 0U)
        return;
    for_each_leading_nal(data, size, [](const std::uint8_t* const nal, const std::size_t length) {
        const auto type = nal[0] & 0x1fU;
        if (type == 7U)
            keep(encoder.sps, nal, trimmed_size(nal, length));
        else if (type == 8U)
            keep(encoder.pps, nal, trimmed_size(nal, length));
    });
}

/** @brief Publishes the filled buffer. @return true when readers should wake. */
bool finish_frame(const std::uint32_t size, const std::uint64_t now_us) {
    constexpr std::uint8_t kStartCode[]{0, 0, 0, 1};
    const auto* const data = queue.filling();
    // The DMA goes round in the buffer, so a larger frame has overwritten its start.
    if (size > queue.capacity() || std::memcmp(data, kStartCode, sizeof(kStartCode)) != 0) {
        queue.lose();
        return false;
    }
    const bool key = is_keyframe(data, size);
    if (key)
        keep_parameter_sets(data, size);
    return queue.publish(size, key, now_us);
}

/** @brief The encoder has written a whole frame to its FIFO; runs on the second core. */
void on_frame_end(h264_unit_t, void*) {
    bool wake{};
    {
        const SpinlockGuard guard(capture::lock);
        if (!encoder.active)
            return;
        const auto size = bk_h264_get_encode_count() * 4U;
        if (size == 0U) // Of a frame from before a restart on the other core.
            return;
        const auto now_us = static_cast<std::uint64_t>(bk_aon_rtc_get_us());
        encoder.transfer.flush();
        if (!encoder.transfer.finish(size))
            encoder.broken = true;
        if (!encoder.broken) {
            wake = finish_frame(size, now_us);
            if (++encoder.group == kGroupFrames || encoder.key_wanted || queue.needs_key()) {
                (void)bk_h264_soft_reset();
                encoder.group = 0;
                encoder.key_wanted = false;
            }
            encoder.transfer.start(queue.filling());
        }
        measure(size, now_us);
        if (encoder.new_budget)
            apply_budget();
    }
    if (wake)
        QueuePort::wake();
}

void on_buffer_error(yuv_buf_unit_t, void*) {
    const SpinlockGuard guard(capture::lock);
    encoder.broken = true;
}

/** @brief Between two frames: restarts encoder, YUV buffer and DMA after an error. */
void on_vsync(yuv_buf_unit_t, void*) {
    const SpinlockGuard guard(capture::lock);
    if (!encoder.active || !encoder.broken)
        return;
    encoder.broken = false;
    (void)bk_yuv_buf_stop(H264_MODE);
    (void)bk_h264_encode_disable();
    (void)bk_h264_init(encoder.width, encoder.height);
    apply_budget();
    (void)bk_h264_soft_reset(); // The next frame is an IDR.
    encoder.group = 0;
    encoder.key_wanted = false;
    (void)bk_yuv_buf_soft_reset();
    encoder.transfer.stop();
    queue.lose();
    encoder.transfer.start(queue.filling());
    (void)bk_yuv_buf_start(H264_MODE);
    (void)bk_h264_encode_enable();
}

/** @brief Allocates the frame buffers and the line buffer. */
bool allocate() {
    // A quarter of a byte per pixel, twice the largest budget; see kMaximumBudget.
    const auto bytes = capture::whole_transfers(std::size_t{encoder.width} * encoder.height / 4U);
    std::uint8_t* buffers[queue.kSlots]{};
    bool complete = true;
    for (auto*& buffer : buffers) {
        buffer = static_cast<std::uint8_t*>(psram_malloc(bytes));
        complete = complete && buffer != nullptr;
    }
    queue.open(buffers, bytes);
    encoder.lines =
        static_cast<std::uint8_t*>(os_malloc(std::size_t{encoder.width} * kLineBufferLines * 2U));
    return complete && encoder.lines != nullptr;
}

/** @brief Sets up YUV buffer, encoder, DMA and interrupts in the order of the SDK. */
bool prepare(const camera::Mode& mode) {
    encoder.powered = true;
    std::uint32_t fifo{};
    return capture::open_buffer(mode, H264_MODE, encoder.lines) &&
           bk_h264_init(mode.width, mode.height) == BK_OK &&
           bk_h264_get_fifo_addr(&fifo) == BK_OK &&
           encoder.transfer.open(DMA_DEV_H264, fifo, queue.filling(), queue.capacity()) &&
           bk_h264_register_isr(H264_FINAL_OUT, on_frame_end, nullptr) == BK_OK &&
           capture::handle_buffer(on_vsync, on_buffer_error);
}

} // namespace

bool attached() {
    return queue.attached();
}

void halt() {
    const SpinlockGuard guard(capture::lock);
    if (encoder.active) {
        (void)bk_yuv_buf_stop(H264_MODE);
        (void)bk_h264_encode_disable();
    }
    encoder.active = false;
}

void release() {
    if (encoder.powered) {
        (void)bk_yuv_buf_deinit();
        (void)bk_h264_deinit();
    }
    encoder.transfer.close();
    os_free(encoder.lines);
    encoder = {};
    queue.close();
}

Result start(const camera::Mode& mode) {
    if (!camera::clock_running())
        return Result::unavailable;
    if (mode.format != camera::Format::yuyv)
        return Result::unsupported_format;
    if (attached() || camera::statistics().capturing)
        return Result::busy;
    if (mode.width == 0U || mode.width % kMacroblock != 0U || mode.width > capture::kMaximumSize ||
        mode.height == 0U || mode.height % kMacroblock != 0U || mode.height > capture::kMaximumSize)
        return Result::invalid_argument;
    encoder.width = mode.width;
    encoder.height = mode.height;
    encoder.budget = quality_budget(kDefaultQuality);
    if (!allocate()) {
        release();
        return Result::no_memory;
    }
    if (!prepare(mode)) {
        release();
        return Result::failed;
    }
    const SpinlockGuard guard(capture::lock);
    apply_budget();
    encoder.active = true;
    encoder.transfer.start(queue.filling());
    (void)bk_yuv_buf_start(H264_MODE);
    (void)bk_h264_encode_enable();
    return Result::success;
}

bool capturing() {
    return queue.info().capturing;
}

bool take(Frame& frame, const std::uint32_t after_sequence, const std::uint32_t timeout_ms) {
    if (!queue.take(frame, after_sequence, timeout_ms))
        return false;
    // The encoder counts words of 4 bytes.
    frame.unit.size = trimmed_size(frame.unit.data, frame.unit.size);
    return true;
}

void give(Frame& frame) {
    queue.give(frame);
}

bool parameter_sets(const std::uint8_t*& sps, std::size_t& sps_size, const std::uint8_t*& pps,
    std::size_t& pps_size) {
    const SpinlockGuard guard(capture::lock);
    sps = encoder.sps.data.data();
    sps_size = encoder.sps.size;
    pps = encoder.pps.data.data();
    pps_size = encoder.pps.size;
    return sps_size != 0U && pps_size != 0U;
}

void request_keyframe() {
    const SpinlockGuard guard(capture::lock);
    encoder.key_wanted = true;
}

void set_quality(const std::uint8_t quality) {
    const SpinlockGuard guard(capture::lock);
    encoder.bitrate = 0;
    encoder.budget = quality_budget(quality);
    encoder.new_budget = true;
}

void set_bitrate(const std::uint32_t bits_per_second) {
    const SpinlockGuard guard(capture::lock);
    encoder.bitrate = bits_per_second;
    if (bits_per_second == 0U || encoder.frame_us == 0U)
        return; // measure() follows.
    encoder.budget = bitrate_budget();
    encoder.new_budget = true;
}

Info info() {
    auto info = queue.info();
    const SpinlockGuard guard(capture::lock);
    info.fps = encoder.fps;
    info.kbps = encoder.kbps;
    return info;
}

} // namespace newmota::platform::camera_h264
