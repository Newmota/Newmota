/*
  camera.cpp - DVP camera capture of the BK7258 for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera.cpp
 * @brief Makes JPEG frames from a YUV sensor: YUV buffer, hardware encoder, DMA into PSRAM.
 *
 * camera_capture.h explains the hardware's path and its locking. This file also owns the pads and
 * the sensor's clock, which H.264 capture (camera_h264.cpp) uses as well; only one of them runs.
 */
#include "newmota/platform/camera.h"

#include "camera_capture.h"
#include "newmota/platform/camera_h264.h"
#include "newmota/platform/camera_ring.h"
#include "pads.h"
#include "spinlock_guard.h"

#include <array>

extern "C" {
#include <driver/jpeg_enc.h>
#include <os/mem.h>
#include <os/os.h>
#include "sys_driver.h"
}

namespace newmota::platform::camera {
namespace {

using armino::map_pin;
using armino::release_pin;
using armino::SpinlockGuard;

/** @brief The only pads of the DVP port (ap/middleware/soc/bk7258_ap/soc/gpio_map.h). */
constexpr int kClockPad = 27;
constexpr int kPixelClockPad = 29;
constexpr int kHrefPad = 30;
constexpr int kVsyncPad = 31;
constexpr int kFirstDataPad = 32;

/** @brief The sensor clock divides the 480 MHz PLL, clock source 3, by up to 32. */
constexpr std::uint32_t kClockSource = 3;
constexpr std::uint32_t kClockSourceHz = 480000000U;
constexpr std::uint32_t kMaximumDivider = 32;

/** @brief The YUV buffer holds two blocks of 8 lines, 2 bytes per pixel. */
constexpr std::size_t kLineBufferLines = 16;
/** @brief The end-of-image marker lies within the last bytes the encoder counts. */
constexpr std::uint32_t kMarkerSearchBytes = 10;
/** @brief An interrupt handler that has begun on the other core ends within this time. */
constexpr std::uint32_t kHandlerMs = 5;

SPINLOCK_SECTION volatile spinlock_t ring_lock = SPIN_LOCK_INIT;

/** @brief The frame ring's lock and signal. */
struct RingPort final {
    class Guard final {
        SpinlockGuard guard_{ring_lock};
    };

    static void wait(const std::uint32_t timeout_ms) { capture::wait(timeout_ms); }

    static void wake() { capture::wake(); }
};

FrameRing<RingPort> ring{};
bool clock_on{}; // The pads are routed and XCLK runs.

struct Capture final {
    std::uint8_t* lines{}; // The YUV buffer's memory.
    std::uint8_t* slot{};  // The ring buffer the DMA fills.
    std::uint32_t pixels{};
    capture::Transfer transfer{};
    std::uint8_t quality{}; // Not yet given to the encoder; 0 for none.
    bool powered{};         // YUV buffer and encoder are set up.
    bool active{};          // Interrupts may use the members above.
    bool broken{};          // An error; the next VSYNC restarts the hardware.
};

Capture jpeg{};

/** @brief Counts the slot's frame as invalid; the slot it frees or another one is filled next. */
void discard_frame() {
    (void)ring.publish(jpeg.slot, 0U);
    jpeg.slot = ring.reserve();
}

/** @brief Returns the bytes up to the end-of-image marker, or 0 without one. */
std::uint32_t jpeg_bytes(const std::uint8_t* const data, const std::uint32_t size) {
    for (auto end = size; end >= 2U && end + kMarkerSearchBytes > size; --end)
        if (data[end - 2U] == 0xffU && data[end - 1U] == 0xd9U)
            return end;
    return 0;
}

/** @brief Publishes the slot and moves to the next one. @return true when readers should wake. */
bool finish_frame(const std::uint32_t size) {
    // The DMA goes round in the slot, so a larger frame has overwritten its start.
    const auto bytes = size + JPEG_CRC_SIZE <= ring.capacity() ? jpeg_bytes(jpeg.slot, size) : 0U;
    if (bytes == 0U) {
        discard_frame();
        return false;
    }
    auto* const next = ring.reserve();
    if (next == nullptr) // Readers hold the others: the next frame replaces this one.
        return false;
    const bool wake = ring.publish(jpeg.slot, bytes);
    jpeg.slot = next;
    return wake;
}

/**
 * @brief Gives the encoder the size range for a new quality; jpeg_isr() applies it on return.
 *
 * The encoder adjusts its quantization from frame to frame until frames lie in the range. The
 * default WcQuality, 12, gives the SDK's range at VGA, 20 to 35 KiB; size goes with the pixels and,
 * as with the OV2640's scale, against the quality number.
 */
void apply_quality() {
    if (jpeg.quality == 0U)
        return;
    const auto unit = jpeg.pixels / (5U * jpeg.quality);
    (void)bk_jpeg_enc_encode_config(1U, 7U * unit, 4U * unit);
    jpeg.quality = 0;
}

/** @brief The encoder has written a whole frame to its FIFO. */
void on_frame_end(jpeg_unit_t, void*) {
    bool wake{};
    {
        const SpinlockGuard guard(capture::lock);
        if (!jpeg.active)
            return;
        jpeg.transfer.flush();
        const auto size = bk_jpeg_enc_get_frame_size();
        // The marker shows whether a whole round is missing.
        if (!jpeg.transfer.finish(size + JPEG_CRC_SIZE))
            jpeg.broken = true;
        if (!jpeg.broken) {
            wake = finish_frame(size);
            jpeg.transfer.start(jpeg.slot);
        }
        apply_quality();
    }
    if (wake)
        RingPort::wake();
}

void on_encoder_error(jpeg_unit_t, void*) {
    const SpinlockGuard guard(capture::lock);
    jpeg.broken = true;
}

void on_buffer_error(yuv_buf_unit_t, void*) {
    const SpinlockGuard guard(capture::lock);
    jpeg.broken = true;
}

/** @brief Between two frames: restarts encoder, YUV buffer and DMA after an error. */
void on_vsync(yuv_buf_unit_t, void*) {
    const SpinlockGuard guard(capture::lock);
    if (!jpeg.active || !jpeg.broken)
        return;
    jpeg.broken = false;
    (void)bk_yuv_buf_stop(JPEG_MODE);
    (void)bk_jpeg_enc_soft_reset();
    (void)bk_yuv_buf_soft_reset();
    jpeg.transfer.stop();
    discard_frame();
    jpeg.transfer.start(jpeg.slot);
    (void)bk_yuv_buf_start(JPEG_MODE);
}

/** @brief Ends the work of the interrupt handlers; one that runs has finished on return. */
void halt_capture() {
    const SpinlockGuard guard(capture::lock);
    if (jpeg.active)
        (void)bk_yuv_buf_stop(JPEG_MODE);
    jpeg.active = false;
}

/** @brief Releases the halted hardware and its memory. Turns XCLK off as well. */
void release_capture() {
    if (jpeg.powered) {
        (void)bk_yuv_buf_deinit();
        (void)bk_jpeg_enc_deinit();
    }
    jpeg.transfer.close();
    os_free(jpeg.lines);
    jpeg = {};
    ring.close();
}

/** @brief Sets up the DMA from the encoder's FIFO into the slot. */
bool prepare_transfer() {
    std::uint32_t fifo{};
    return bk_jpeg_enc_get_fifo_addr(&fifo) == BK_OK &&
           jpeg.transfer.open(DMA_DEV_JPEG, fifo, jpeg.slot, ring.capacity());
}

/** @brief Powers and configures YUV buffer and encoder. Their order decides the CPU clock vote. */
bool prepare_encoder(const Mode& mode) {
    jpeg_config_t encoder{};
    encoder.mode = JPEG_MODE;
    encoder.vsync = SYNC_HIGH_LEVEL;
    encoder.hsync = SYNC_HIGH_LEVEL;
    encoder.sensor_fmt = YUV_FORMAT_YUYV;
    encoder.x_pixel = mode.width / capture::kSizeStep;
    encoder.y_pixel = mode.height / capture::kSizeStep;
    jpeg.powered = true;
    return capture::open_buffer(mode, JPEG_MODE, jpeg.lines) &&
           bk_jpeg_enc_init(&encoder) == BK_OK &&
           bk_jpeg_enc_register_isr(JPEG_EOF, on_frame_end, nullptr) == BK_OK &&
           bk_jpeg_enc_register_isr(JPEG_FRAME_ERR, on_encoder_error, nullptr) == BK_OK &&
           capture::handle_buffer(on_vsync, on_buffer_error);
}

/** @brief Allocates the frame slots and the line buffer. */
bool allocate(const Mode& mode) {
    // Half a byte per pixel, well above the upper size of the best quality; see apply_quality().
    const auto bytes = capture::whole_transfers(jpeg.pixels / 2U);
    for (std::size_t i = 0; i < ring.kSlots; ++i) {
        auto* const slot = static_cast<std::uint8_t*>(psram_malloc(bytes));
        if (slot == nullptr)
            return false;
        ring.add(slot, bytes);
    }
    jpeg.lines =
        static_cast<std::uint8_t*>(os_malloc(std::size_t{mode.width} * kLineBufferLines * 2U));
    return jpeg.lines != nullptr;
}

bool is_pad(const PinId pin, const int pad) {
    return pin.valid() && int(pin.value()) == pad;
}

/** @brief Returns all pads to floating inputs. */
void release_pads() {
    for (const int pad : {kClockPad, kPixelClockPad, kHrefPad, kVsyncPad})
        (void)release_pin(pad);
    for (std::size_t i = 0; i < kDataPins; ++i)
        (void)release_pin(kFirstDataPad + static_cast<int>(i));
}

} // namespace

Result start_clock(const Pins& pins, const std::uint32_t xclk_hz) {
    if (clock_on)
        return Result::busy;
    if (!is_pad(pins.xclk, kClockPad) || !is_pad(pins.pclk, kPixelClockPad) ||
        !is_pad(pins.href, kHrefPad) || !is_pad(pins.vsync, kVsyncPad))
        return Result::invalid_argument;
    for (std::size_t i = 0; i < kDataPins; ++i)
        if (!is_pad(pins.data[i], kFirstDataPad + static_cast<int>(i)))
            return Result::invalid_argument;
    if (xclk_hz == 0U || kClockSourceHz % xclk_hz != 0U ||
        kClockSourceHz / xclk_hz > kMaximumDivider)
        return Result::invalid_argument;
    if (!capture::prepare_signal())
        return Result::no_memory;
    bool mapped = map_pin(kClockPad, GPIO_DEV_CLK_AUXS_CIS) &&
                  map_pin(kPixelClockPad, GPIO_DEV_JPEG_PCLK) &&
                  map_pin(kHrefPad, GPIO_DEV_JPEG_HSYNC) && map_pin(kVsyncPad, GPIO_DEV_JPEG_VSYNC);
    for (std::size_t i = 0; i < kDataPins && mapped; ++i)
        mapped = map_pin(kFirstDataPad + static_cast<int>(i),
            static_cast<gpio_dev_t>(GPIO_DEV_JPEG_PXDATA0 + static_cast<int>(i)));
    if (!mapped) {
        release_pads();
        return Result::failed;
    }
    (void)sys_drv_set_auxs_cis(kClockSource, kClockSourceHz / xclk_hz - 1U);
    (void)sys_drv_set_cis_auxs_clk_en(1U);
    clock_on = true;
    return Result::success;
}

Result start(const Mode& mode) {
    if (!clock_on)
        return Result::unavailable;
    if (mode.format != Format::yuyv)
        return Result::unsupported_format;
    if (jpeg.active || ring.attached() || camera_h264::capturing())
        return Result::busy;
    using capture::kMaximumSize, capture::kSizeStep;
    if (mode.width == 0U || mode.width % kSizeStep != 0U || mode.width > kMaximumSize ||
        mode.height == 0U || mode.height % kSizeStep != 0U || mode.height > kMaximumSize)
        return Result::invalid_argument;
    jpeg.pixels = std::uint32_t{mode.width} * mode.height;
    if (!allocate(mode)) {
        release_capture();
        return Result::no_memory;
    }
    ring.open();
    jpeg.slot = ring.reserve();
    if (!prepare_transfer() || !prepare_encoder(mode)) {
        release_capture();
        return Result::failed;
    }
    const SpinlockGuard guard(capture::lock);
    jpeg.active = true;
    jpeg.transfer.start(jpeg.slot);
    (void)bk_yuv_buf_start(JPEG_MODE);
    return Result::success;
}

void set_quality(const std::uint8_t quality) {
    const SpinlockGuard guard(capture::lock);
    jpeg.quality = quality;
}

void stop() {
    halt_capture();
    camera_h264::halt();
    // The pads go first, so no pixel arrives while the hardware is reset.
    if (clock_on) {
        (void)sys_drv_set_cis_auxs_clk_en(0U);
        release_pads();
        clock_on = false;
        // The SDK removes the handlers below without a look at the other core.
        rtos_delay_milliseconds(kHandlerMs);
    }
    release_capture();
    camera_h264::release();
}

bool clock_running() {
    return clock_on;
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
