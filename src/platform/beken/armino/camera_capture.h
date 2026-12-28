/*
  camera_capture.h - What JPEG and H.264 capture of the BK7258 share for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_capture.h
 * @brief The YUV buffer, the DMA from an encoder into PSRAM, and the lock around both.
 *
 * The YUV buffer collects lines in internal RAM for one encoder, JPEG or H.264, whose FIFO one DMA
 * channel empties into a frame buffer. The sequence is that of the SDK's DVP driver
 * (ap/components/bk_dvp/src/bk_dvp.c), which is not used because it brings its own sensors and I2C.
 *
 * The interrupts of the YUV buffer and of JPEG arrive on the first core of the AP image, those of
 * H.264 on the second, and the application task may run on either. So the interrupt handlers and
 * stop() exclude each other with `lock`. No cache lies between the cores, the DMA and this memory:
 * the SDK maps internal RAM and PSRAM data as non-cacheable (CONFIG_CACHE_ENABLE is off).
 */
#pragma once
#include "newmota/platform/camera.h"
#include "spinlock_guard.h"

#include <cstddef>
#include <cstdint>

extern "C" {
#include <driver/dma.h>
#include <driver/yuv_buf.h>
}

namespace newmota::platform::camera::capture {

/** @brief Frame sizes are 8-bit register fields in units of 8 pixels. */
inline constexpr std::uint16_t kSizeStep = 8;
inline constexpr std::uint16_t kMaximumSize = 255U * kSizeStep;
/** @brief One DMA round; the channel repeats it until the frame ends. Buffers are whole rounds. */
inline constexpr std::uint32_t kTransferBytes = 4096;

/** @brief Guards the capture hardware and its state; a frame ring's lock may be taken inside. */
extern volatile spinlock_t lock;

/** @brief Creates the readers' signal once; wait() needs it. */
[[nodiscard]] bool prepare_signal();

/** @brief Sleeps until wake() or for @p timeout_ms, at least one tick. */
void wait(std::uint32_t timeout_ms);

/** @brief Wakes a reader; works in tasks and in interrupts. */
void wake();

/** @brief Rounds a frame buffer up to whole DMA rounds. */
constexpr std::size_t whole_transfers(const std::size_t bytes) {
    return (bytes + kTransferBytes - 1U) / kTransferBytes * kTransferBytes;
}

/**
 * @brief Powers and configures the YUV buffer for one encoder.
 * @param lines Its memory, always internal RAM as in the SDK: encoder and sensor work on it at the
 *        pixel clock.
 */
[[nodiscard]] bool open_buffer(const Mode& mode, yuv_mode_t encoder, std::uint8_t* lines);

/** @brief Installs the handlers for the start of a frame and for every error of the YUV buffer. */
[[nodiscard]] bool handle_buffer(yuv_buf_isr_t on_vsync, yuv_buf_isr_t on_error);

/** @brief The DMA channel from an encoder's FIFO into frame buffers of one size. */
class Transfer final {
  public:
    /** @brief Takes the channel. @param capacity Bytes per frame buffer, in whole rounds. */
    [[nodiscard]] bool open(
        dma_dev_t encoder, std::uint32_t fifo, const std::uint8_t* buffer, std::size_t capacity);

    /** @brief Starts at the beginning of @p buffer; a larger frame goes round in it. */
    void start(const std::uint8_t* buffer);

    /** @brief Stops the channel in the middle of a frame. */
    void stop();

    /** @brief Takes the rest of a finished frame out of the FIFO; finish() comes next. */
    void flush();

    /**
     * @brief Stops the channel after a frame of @p frame_bytes.
     * @return false when bytes are missing. Whole rounds are not counted.
     */
    [[nodiscard]] bool finish(std::uint32_t frame_bytes);

    /** @brief Stops and frees the channel, if any. */
    void close();

  private:
    dma_dev_t encoder_{};
    dma_id_t channel_{DMA_ID_MAX};
    std::uint32_t capacity_{};
};

} // namespace newmota::platform::camera::capture

namespace newmota::platform::camera_h264 {

/** @brief Reports whether capture runs or a reader still holds one of its buffers. */
[[nodiscard]] bool attached();

/** @brief Ends the work of the interrupt handlers; the first half of camera::stop(). */
void halt();

/** @brief Releases the halted hardware and its memory; the second half of camera::stop(). */
void release();

} // namespace newmota::platform::camera_h264
