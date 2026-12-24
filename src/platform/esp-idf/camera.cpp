/*
  camera.cpp - ESP-IDF DVP camera capture for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera.cpp
 * @brief JPEG capture through esp_cam_ctlr_dvp into a three-slot PSRAM frame ring.
 *
 * The controller ISR picks the next buffer and publishes completed frames (camera_ring.h).
 * When no slot is free the driver's backup buffer absorbs the frame and it is dropped.
 */
#include "newmota/platform/camera.h"
#include "camera_ring_port.h"
#include "newmota/platform/camera_ring.h"

#include "esp_attr.h"
#include "esp_cam_ctlr.h"
#include "esp_cam_ctlr_dvp.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_private/esp_cam_dvp.h"

#include <algorithm>

namespace newmota::platform::camera {
namespace {
constexpr int kController = 0;
constexpr std::uint32_t kDmaBurstBytes = 128;
constexpr std::size_t kMinimumBufferBytes = 32U * 1024U;
constexpr std::size_t kBufferAlignment = 4096U;

struct State final {
    esp_cam_ctlr_handle_t handle{};
    esp_cam_ctlr_dvp_pin_config_t pins{};
    std::uint32_t xclk_hz{};
    bool clock{};
};

State state{};
FrameRing<RingPort> ring{};

gpio_num_t pad(PinId pin) {
    return pin.valid() ? static_cast<gpio_num_t>(pin.value()) : GPIO_NUM_NC;
}

/** @brief Sizes a JPEG frame buffer for a sensor that compresses on the chip. */
std::size_t buffer_bytes(const Mode& mode) {
    const auto pixels = static_cast<std::size_t>(mode.width) * mode.height;
    const auto bytes = std::max(kMinimumBufferBytes, pixels / 4U);
    return (bytes + kBufferAlignment - 1U) / kBufferAlignment * kBufferAlignment;
}

/** @brief Gives the controller the next buffer; without one its backup buffer takes the frame. */
bool IRAM_ATTR on_get_new_trans(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t* trans, void*) {
    if (auto* const buffer = ring.reserve()) {
        trans->buffer = buffer;
        trans->buflen = ring.capacity();
    }
    return false;
}

/** @brief Publishes a completed JPEG frame. */
bool IRAM_ATTR on_trans_finished(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t* trans, void*) {
    return ring.publish(static_cast<const std::uint8_t*>(trans->buffer), trans->received_size) &&
           RingPort::wake_from_isr();
}

/** @brief Releases the controller handle after capture has stopped. */
void delete_controller() {
    if (!state.handle)
        return;
    (void)esp_cam_ctlr_stop(state.handle);
    (void)esp_cam_ctlr_disable(state.handle);
    (void)esp_cam_ctlr_del(state.handle);
    state.handle = nullptr;
}
} // namespace

Result start_clock(const Pins& pins, const std::uint32_t xclk_hz) {
    if (state.clock || state.handle)
        return Result::busy;
    if (!pins.xclk.valid() || !pins.pclk.valid() || !pins.vsync.valid() || !pins.href.valid() ||
        xclk_hz == 0U)
        return Result::invalid_argument;
    for (const auto pin : pins.data)
        if (!pin.valid())
            return Result::invalid_argument;
    if (!RingPort::create())
        return Result::no_memory;
    state.pins = {};
    state.pins.data_width = CAM_CTLR_DATA_WIDTH_8;
    for (auto& io : state.pins.data_io) // the signal count macro differs between IDF 5 and 6
        io = GPIO_NUM_NC;
    for (std::size_t i = 0; i < kDataPins; ++i)
        state.pins.data_io[i] = pad(pins.data[i]);
    state.pins.vsync_io = pad(pins.vsync);
    state.pins.de_io = pad(pins.href);
    state.pins.pclk_io = pad(pins.pclk);
    state.pins.xclk_io = pad(pins.xclk);
    if (esp_cam_ctlr_dvp_init(kController, CAM_CLK_SRC_DEFAULT, &state.pins) != ESP_OK)
        return Result::failed;
    if (esp_cam_ctlr_dvp_output_clock(kController, CAM_CLK_SRC_DEFAULT, xclk_hz) != ESP_OK) {
        (void)esp_cam_ctlr_dvp_deinit(kController);
        return Result::invalid_argument;
    }
    state.xclk_hz = xclk_hz;
    state.clock = true;
    return Result::success;
}

Result start(const Mode& mode) {
    if (!state.clock)
        return Result::unavailable;
    if (mode.format != Format::jpeg)
        return Result::unsupported_format;
    if (state.handle || ring.attached())
        return Result::busy;
    // JPEG mode sizes the DMA buffer as h_res * v_res and ignores line geometry.
    esp_cam_ctlr_dvp_config_t config{};
    config.ctlr_id = kController;
    config.clk_src = CAM_CLK_SRC_DEFAULT;
    config.h_res = static_cast<std::uint32_t>(buffer_bytes(mode));
    config.v_res = 1U;
    config.input_data_color_type = CAM_CTLR_COLOR_RGB565;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    // Equal formats keep IDF 6's RGB/YUV converter off; JPEG bytes are not pixels.
    config.output_data_color_type = config.input_data_color_type;
#endif
    config.cam_data_width = 8U;
    config.pic_format_jpeg = 1U;
    config.pin_dont_init = 1U;
    config.dma_burst_size = kDmaBurstBytes;
    config.xclk_freq = state.xclk_hz;
    config.pin = &state.pins;
    if (esp_cam_new_dvp_ctlr(&config, &state.handle) != ESP_OK) {
        state.handle = nullptr;
        return Result::failed;
    }
    std::size_t length{};
    if (esp_cam_ctlr_get_frame_buffer_len(state.handle, &length) != ESP_OK || length == 0U) {
        delete_controller();
        return Result::failed;
    }
    for (std::size_t i = 0; i < ring.kSlots; ++i) {
        auto* const buffer = static_cast<std::uint8_t*>(
            esp_cam_ctlr_alloc_buffer(state.handle, length, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA));
        if (!buffer) {
            delete_controller();
            ring.close();
            return Result::no_memory;
        }
        ring.add(buffer, length);
    }
    ring.open();
    esp_cam_ctlr_evt_cbs_t callbacks{}; // IDF 6 adds members after these two
    callbacks.on_get_new_trans = on_get_new_trans;
    callbacks.on_trans_finished = on_trans_finished;
    if (esp_cam_ctlr_register_event_callbacks(state.handle, &callbacks, nullptr) != ESP_OK ||
        esp_cam_ctlr_enable(state.handle) != ESP_OK || esp_cam_ctlr_start(state.handle) != ESP_OK) {
        delete_controller();
        ring.close();
        return Result::failed;
    }
    return Result::success;
}

/** @brief The sensor makes the JPEGs. */
void set_quality(std::uint8_t) {}

void stop() {
    delete_controller();
    if (state.clock) {
        (void)esp_cam_ctlr_dvp_deinit(kController);
        state.clock = false;
    }
    ring.close();
}

bool clock_running() {
    return state.clock;
}

bool take(Frame& frame, const std::uint32_t after_sequence, const std::uint32_t timeout_ms) {
    return ring.take(frame, after_sequence, timeout_ms);
}

void give(Frame& frame) {
    ring.give(frame);
}

Statistics statistics() {
    return ring.statistics();
}

} // namespace newmota::platform::camera
