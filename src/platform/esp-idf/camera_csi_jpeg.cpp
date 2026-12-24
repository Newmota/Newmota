/*
  camera_csi_jpeg.cpp - ESP32-P4 hardware JPEG frames of the CSI camera for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_csi_jpeg.cpp
 * @brief Ported from Tasmota's xdrv_81_1_esp32_webcam_CSI_mjpeg.ino.
 *
 * The processing task encodes a frame only while a reader asked within the last two
 * seconds, into the frame ring (camera_ring.h) that serves readers of `camera.h` take/give: the
 * port-81 server and Berry `cam.get_image()`. The still session uses one slot and captures only
 * while a reader waits.
 */
#include "camera_csi_internal.h"
#include "camera_ring_port.h"

#include "newmota/log.h"
#include "newmota/platform/camera_ring.h"

#include "driver/jpeg_encode.h"
#include "esp_timer.h"

#include <algorithm>
#include <atomic>

namespace newmota::platform::camera_csi::detail {
namespace {
constexpr std::uint32_t kDemandMs = 2000;

struct Jpeg final {
    jpeg_encoder_handle_t engine{};
    jpeg_encode_cfg_t cfg{};
    std::uint32_t capture{}; ///< The still in the slot, as counted by begun
};

Jpeg jpeg{};
camera::FrameRing<camera::RingPort> ring{};
std::atomic<std::uint32_t> demand_until{};
std::atomic<std::uint32_t> waiting{};
std::atomic<std::uint32_t> begun{}; ///< Stills whose capture has begun; 0 in streams

std::uint32_t now_ms() {
    return static_cast<std::uint32_t>(esp_timer_get_time() / 1000);
}

bool new_engine() {
    jpeg_encode_engine_cfg_t engine{};
    engine.timeout_ms = 100;
    if (jpeg_new_encoder_engine(&engine, &jpeg.engine) == ESP_OK)
        return true;
    jpeg.engine = nullptr;
    return false;
}

} // namespace

bool jpeg_open(const Mode& mode, const jpeg_enc_input_format_t input,
    const jpeg_down_sampling_type_t sampling, const std::uint8_t quality, const std::size_t slots) {
    if (ring.attached() || !camera::RingPort::create() || !new_engine())
        return false;
    jpeg_encode_memory_alloc_cfg_t memory{};
    memory.buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER;
    const auto capacity = jpeg_slot_bytes(mode);
    for (std::size_t i = 0; i < std::min(slots, ring.kSlots); ++i) {
        std::size_t size{};
        auto* const buffer =
            static_cast<std::uint8_t*>(jpeg_alloc_encoder_mem(capacity, &memory, &size));
        if (!buffer) {
            jpeg_close();
            return false;
        }
        ring.add(buffer, size);
    }
    jpeg.cfg = {};
    jpeg.cfg.height = mode.height;
    jpeg.cfg.width = mode.width;
    jpeg.cfg.src_type = input;
    jpeg.cfg.sub_sample = sampling;
    jpeg.cfg.image_quality = quality;
    begun.store(0U);
    ring.open();
    return true;
}

void jpeg_close() {
    if (jpeg.engine)
        (void)jpeg_del_encoder_engine(jpeg.engine);
    jpeg.engine = nullptr;
    ring.close();
}

bool jpeg_wanted() {
    return ring.statistics().capturing &&
           static_cast<std::int32_t>(demand_until.load() - now_ms()) > 0;
}

bool jpeg_waiting() {
    return waiting.load() != 0U;
}

void jpeg_begin_still() {
    ++begun;
}

bool jpeg_encode(const std::uint8_t* frame, const std::size_t frame_size) {
    if (!jpeg.engine)
        return false;
    auto* const buffer = ring.reserve();
    if (!buffer)
        return false;
    jpeg.capture = begun.load();
    std::uint32_t size{};
    const auto started = esp_timer_get_time();
    const auto result =
        jpeg_encoder_process(jpeg.engine, &jpeg.cfg, frame, static_cast<std::uint32_t>(frame_size),
            buffer, static_cast<std::uint32_t>(ring.capacity()), &size);
    stats.encode_us = static_cast<std::uint32_t>(esp_timer_get_time() - started);
    if (result == ESP_ERR_INVALID_STATE) { // engine stuck: recreate it, as Tasmota does
        (void)jpeg_del_encoder_engine(jpeg.engine);
        jpeg.engine = nullptr;
        (void)new_engine();
        ++stats.jpeg_resets;
    }
    if (!ring.publish(buffer, result == ESP_OK ? size : 0U)) {
        ++stats.jpeg_errors;
        return false;
    }
    camera::RingPort::wake();
    stats.last_size = size;
    stats.min_size = stats.min_size == 0U ? size : std::min(stats.min_size, size);
    stats.max_size = std::max(stats.max_size, size);
    stats.bytes_sent += size;
    return true;
}

} // namespace newmota::platform::camera_csi::detail

namespace newmota::platform::camera {
namespace jpeg = camera_csi::detail;

bool take(Frame& frame, std::uint32_t after_sequence, const std::uint32_t timeout_ms) {
    const auto started = jpeg::now_ms();
    const auto begun = jpeg::begun.load();
    // Every request gets a new still; a stream encoded nothing lately, so its newest frame is old.
    if (begun != 0U || !jpeg::jpeg_wanted())
        after_sequence = jpeg::ring.statistics().frames;
    jpeg::demand_until.store(started + jpeg::kDemandMs);
    ++jpeg::waiting;
    bool taken = jpeg::ring.take(frame, after_sequence, timeout_ms);
    if (taken && begun != 0U && jpeg::jpeg.capture <= begun) { // captured before the request
        after_sequence = frame.sequence;
        jpeg::ring.give(frame);
        const auto elapsed = jpeg::now_ms() - started;
        taken = jpeg::ring.take(
            frame, after_sequence, timeout_ms > elapsed ? timeout_ms - elapsed : 0U);
    }
    --jpeg::waiting;
    return taken;
}

void give(Frame& frame) {
    jpeg::ring.give(frame);
}

Statistics statistics() {
    auto result = jpeg::ring.statistics();
    result.dropped = jpeg::stats.frames_unsent;
    if (!result.capturing)
        result.buffer_size = 0U;
    return result;
}

} // namespace newmota::platform::camera
