/*
  camera_capture.cpp - What JPEG and H.264 capture of the BK7258 share for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_capture.cpp
 * @brief YUV buffer, DMA channel and the readers' signal; see camera_capture.h.
 */
#include "camera_capture.h"

#include <algorithm>

extern "C" {
#include <os/os.h>
#include <bk_general_dma.h>
}

namespace newmota::platform::camera::capture {
namespace {

beken_semaphore_t frame_signal{};

std::uint32_t address(const std::uint8_t* const data) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(data));
}

} // namespace

SPINLOCK_SECTION volatile spinlock_t lock = SPIN_LOCK_INIT;

bool prepare_signal() {
    return frame_signal != nullptr || rtos_init_semaphore(&frame_signal, 1) == BK_OK;
}

void wait(const std::uint32_t timeout_ms) {
    (void)rtos_get_semaphore(&frame_signal, std::max(timeout_ms, bk_get_ms_per_tick()));
}

void wake() {
    if (frame_signal != nullptr)
        (void)rtos_set_semaphore(&frame_signal);
}

bool open_buffer(const Mode& mode, const yuv_mode_t encoder, std::uint8_t* const lines) {
    yuv_buf_config_t config{};
    config.work_mode = encoder;
    config.mclk_div = YUV_MCLK_DIV_3;
    config.x_pixel = mode.width / kSizeStep;
    config.y_pixel = mode.height / kSizeStep;
    config.yuv_mode_cfg = {YUV_FORMAT_YUYV, SYNC_HIGH_LEVEL, SYNC_HIGH_LEVEL};
    config.base_addr = lines;
    return bk_yuv_buf_init(&config) == BK_OK;
}

bool handle_buffer(const yuv_buf_isr_t on_vsync, const yuv_buf_isr_t on_error) {
    return bk_yuv_buf_register_isr(YUV_BUF_VSYNC_NEGEDGE, on_vsync, nullptr) == BK_OK &&
           bk_yuv_buf_register_isr(YUV_BUF_SEN_RESL, on_error, nullptr) == BK_OK &&
           bk_yuv_buf_register_isr(YUV_BUF_FULL, on_error, nullptr) == BK_OK &&
           bk_yuv_buf_register_isr(YUV_BUF_H264_ERR, on_error, nullptr) == BK_OK &&
           bk_yuv_buf_register_isr(YUV_BUF_ENC_SLOW, on_error, nullptr) == BK_OK;
}

bool Transfer::open(const dma_dev_t encoder, const std::uint32_t fifo,
    const std::uint8_t* const buffer, const std::size_t capacity) {
    // The SDK's camera channel; the other users take the lowest free one.
    encoder_ = encoder;
    channel_ = bk_fixed_dma_alloc(encoder, DMA_ID_8);
    capacity_ = static_cast<std::uint32_t>(capacity);
    if (channel_ >= DMA_ID_MAX)
        return false;
    dma_config_t config{};
    config.mode = DMA_WORK_MODE_REPEAT;
    config.src.dev = encoder;
    config.src.width = DMA_DATA_WIDTH_32BITS;
    config.src.start_addr = fifo;
    config.dst.dev = DMA_DEV_DTCM;
    config.dst.width = DMA_DATA_WIDTH_32BITS;
    config.dst.addr_inc_en = DMA_ADDR_INC_ENABLE;
    config.dst.addr_loop_en = DMA_ADDR_LOOP_ENABLE;
    config.dst.start_addr = address(buffer);
    config.dst.end_addr = config.dst.start_addr + capacity_;
    if (bk_dma_init(channel_, &config) != BK_OK ||
        bk_dma_set_transfer_len(channel_, kTransferBytes) != BK_OK)
        return false;
#if CONFIG_SPE
    (void)bk_dma_set_src_burst_len(channel_, BURST_LEN_SINGLE);
    (void)bk_dma_set_dest_burst_len(channel_, BURST_LEN_INC16);
    (void)bk_dma_set_src_sec_attr(channel_, DMA_ATTR_SEC);
    (void)bk_dma_set_dest_sec_attr(channel_, DMA_ATTR_SEC);
#endif
    return true;
}

void Transfer::start(const std::uint8_t* const buffer) {
    const auto begin = address(buffer);
    (void)bk_dma_set_dest_addr(channel_, begin, begin + capacity_);
    (void)bk_dma_start(channel_);
}

void Transfer::stop() {
    (void)bk_dma_stop(channel_);
}

void Transfer::flush() {
    (void)bk_dma_flush_src_buffer(channel_);
}

bool Transfer::finish(const std::uint32_t frame_bytes) {
    const auto received = kTransferBytes - bk_dma_get_remain_len(channel_);
    (void)bk_dma_stop(channel_);
    return (frame_bytes - received) % kTransferBytes == 0U;
}

void Transfer::close() {
    if (channel_ >= DMA_ID_MAX)
        return;
    (void)bk_dma_stop(channel_);
    (void)bk_dma_deinit(channel_);
    (void)bk_dma_free(encoder_, channel_);
    channel_ = DMA_ID_MAX;
}

} // namespace newmota::platform::camera::capture
