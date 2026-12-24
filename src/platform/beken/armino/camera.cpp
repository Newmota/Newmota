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
 * The YUV buffer collects lines in internal RAM for the encoder, whose FIFO one DMA channel empties
 * into a slot of the frame ring. The sequence is that of the SDK's DVP driver
 * (ap/components/bk_dvp/src/bk_dvp.c), which is not used because it brings its own sensors and I2C.
 *
 * All interrupts of the AP image arrive on its first core, but the application task may run on
 * either, so interrupt handlers and stop() exclude each other with capture_lock.
 */
#include "newmota/platform/camera.h"

#include "newmota/log.h"
#include "newmota/platform/camera_ring.h"
#include "pads.h"
#include "spinlock_guard.h"

#include <algorithm>
#include <array>

extern "C" {
#include <components/system.h>
#include <driver/dma.h>
#include <driver/jpeg_enc.h>
#include <driver/yuv_buf.h>
#include <os/mem.h>
#include <os/os.h>
#include <bk_general_dma.h>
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

/** @brief Frame sizes are 8-bit register fields in units of 8 pixels. */
constexpr std::uint16_t kSizeStep = 8;
constexpr std::uint16_t kMaximumSize = 255U * kSizeStep;
/** @brief The YUV buffer holds two blocks of 8 lines, 2 bytes per pixel. */
constexpr std::size_t kLineBufferLines = 16;
/** @brief One DMA round; the channel repeats it until the frame ends. Slots are whole rounds. */
constexpr std::uint32_t kTransferBytes = 4096;
/** @brief The end-of-image marker lies within the last bytes the encoder counts. */
constexpr std::uint32_t kMarkerSearchBytes = 10;

SPINLOCK_SECTION volatile spinlock_t ring_lock = SPIN_LOCK_INIT;
SPINLOCK_SECTION volatile spinlock_t capture_lock = SPIN_LOCK_INIT;
beken_semaphore_t frame_signal{};

/** @brief The frame ring's lock and signal. */
struct RingPort final {
    class Guard final {
        SpinlockGuard guard_{ring_lock};
    };

    static void wait(const std::uint32_t timeout_ms) {
        (void)rtos_get_semaphore(&frame_signal, std::max(timeout_ms, bk_get_ms_per_tick()));
    }

    /** @brief Works in tasks and in interrupts. */
    static void wake() {
        if (frame_signal != nullptr)
            (void)rtos_set_semaphore(&frame_signal);
    }
};

FrameRing<RingPort> ring{};
bool clock_on{}; // The pads are routed and XCLK runs.

struct Capture final {
    std::uint8_t* lines{}; // The YUV buffer's memory.
    std::uint8_t* slot{};  // The ring buffer the DMA fills.
    std::uint32_t pixels{};
    dma_id_t channel{DMA_ID_MAX};
    std::uint8_t quality{}; // Not yet given to the encoder; 0 for none.
    bool powered{};         // YUV buffer and encoder are set up.
    bool active{};          // Interrupts may use the members above.
    bool broken{};          // An error; the next VSYNC restarts the hardware.
};

Capture capture{};

std::uint32_t address(const std::uint8_t* const data) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(data));
}

/** @brief Points the DMA at the start of the slot and starts it. */
void start_transfer() {
    const auto start = address(capture.slot);
    (void)bk_dma_set_dest_addr(
        capture.channel, start, start + static_cast<std::uint32_t>(ring.capacity()));
    (void)bk_dma_start(capture.channel);
}

/** @brief Counts the slot's frame as invalid; the slot it frees or another one is filled next. */
void discard_frame() {
    (void)ring.publish(capture.slot, 0U);
    capture.slot = ring.reserve();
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
    const auto bytes =
        size + JPEG_CRC_SIZE <= ring.capacity() ? jpeg_bytes(capture.slot, size) : 0U;
    if (bytes == 0U) {
        discard_frame();
        return false;
    }
    auto* const next = ring.reserve();
    if (next == nullptr) // Readers hold the others: the next frame replaces this one.
        return false;
    const bool wake = ring.publish(capture.slot, bytes);
    capture.slot = next;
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
    if (capture.quality == 0U)
        return;
    const auto unit = capture.pixels / (5U * capture.quality);
    (void)bk_jpeg_enc_encode_config(1U, 7U * unit, 4U * unit);
    capture.quality = 0;
}

/** @brief The encoder has written a whole frame to its FIFO. */
void on_frame_end(jpeg_unit_t, void*) {
    bool wake{};
    {
        const SpinlockGuard guard(capture_lock);
        if (!capture.active)
            return;
        (void)bk_dma_flush_src_buffer(capture.channel);
        const auto size = bk_jpeg_enc_get_frame_size();
        const auto received = kTransferBytes - bk_dma_get_remain_len(capture.channel);
        (void)bk_dma_stop(capture.channel);
        // Whole rounds are not counted; the marker shows whether one is missing.
        if ((size + JPEG_CRC_SIZE - received) % kTransferBytes != 0U)
            capture.broken = true;
        if (!capture.broken) {
            wake = finish_frame(size);
            start_transfer();
        }
        apply_quality();
    }
    if (wake)
        RingPort::wake();
}

void on_encoder_error(jpeg_unit_t, void*) {
    const SpinlockGuard guard(capture_lock);
    capture.broken = true;
}

void on_buffer_error(yuv_buf_unit_t, void*) {
    const SpinlockGuard guard(capture_lock);
    capture.broken = true;
}

/** @brief Between two frames: restarts encoder, YUV buffer and DMA after an error. */
void on_vsync(yuv_buf_unit_t, void*) {
    const SpinlockGuard guard(capture_lock);
    if (!capture.active || !capture.broken)
        return;
    capture.broken = false;
    (void)bk_yuv_buf_stop(JPEG_MODE);
    (void)bk_jpeg_enc_soft_reset();
    (void)bk_yuv_buf_soft_reset();
    (void)bk_dma_stop(capture.channel);
    discard_frame();
    start_transfer();
    (void)bk_yuv_buf_start(JPEG_MODE);
}

/** @brief Ends the work of the interrupt handlers; one that runs has finished on return. */
void halt_capture() {
    const SpinlockGuard guard(capture_lock);
    if (capture.active)
        (void)bk_yuv_buf_stop(JPEG_MODE);
    capture.active = false;
}

/** @brief Releases the halted hardware and its memory. Turns XCLK off as well. */
void release_capture() {
    if (capture.powered) {
        (void)bk_yuv_buf_deinit();
        (void)bk_jpeg_enc_deinit();
    }
    if (capture.channel < DMA_ID_MAX) {
        (void)bk_dma_stop(capture.channel);
        (void)bk_dma_deinit(capture.channel);
        (void)bk_dma_free(DMA_DEV_JPEG, capture.channel);
    }
    os_free(capture.lines);
    capture = {};
    ring.close();
}

/** @brief Sets up the DMA from the encoder's FIFO into the slot, as the SDK's DVP driver does. */
bool prepare_transfer() {
    // The SDK's camera channel; the other users take the lowest free one.
    capture.channel = bk_fixed_dma_alloc(DMA_DEV_JPEG, DMA_ID_8);
    std::uint32_t fifo{};
    if (capture.channel >= DMA_ID_MAX || bk_jpeg_enc_get_fifo_addr(&fifo) != BK_OK)
        return false;
    dma_config_t config{};
    config.mode = DMA_WORK_MODE_REPEAT;
    config.src.dev = DMA_DEV_JPEG;
    config.src.width = DMA_DATA_WIDTH_32BITS;
    config.src.start_addr = fifo;
    config.dst.dev = DMA_DEV_DTCM;
    config.dst.width = DMA_DATA_WIDTH_32BITS;
    config.dst.addr_inc_en = DMA_ADDR_INC_ENABLE;
    config.dst.addr_loop_en = DMA_ADDR_LOOP_ENABLE;
    config.dst.start_addr = address(capture.slot);
    config.dst.end_addr = config.dst.start_addr + static_cast<std::uint32_t>(ring.capacity());
    if (bk_dma_init(capture.channel, &config) != BK_OK ||
        bk_dma_set_transfer_len(capture.channel, kTransferBytes) != BK_OK)
        return false;
#if CONFIG_SPE
    (void)bk_dma_set_src_burst_len(capture.channel, BURST_LEN_SINGLE);
    (void)bk_dma_set_dest_burst_len(capture.channel, BURST_LEN_INC16);
    (void)bk_dma_set_src_sec_attr(capture.channel, DMA_ATTR_SEC);
    (void)bk_dma_set_dest_sec_attr(capture.channel, DMA_ATTR_SEC);
#endif
    return true;
}

/** @brief Powers and configures YUV buffer and encoder. Their order decides the CPU clock vote. */
bool prepare_encoder(const Mode& mode) {
    yuv_buf_config_t buffer{};
    buffer.work_mode = JPEG_MODE;
    buffer.mclk_div = YUV_MCLK_DIV_3;
    buffer.x_pixel = mode.width / kSizeStep;
    buffer.y_pixel = mode.height / kSizeStep;
    buffer.yuv_mode_cfg = {YUV_FORMAT_YUYV, SYNC_HIGH_LEVEL, SYNC_HIGH_LEVEL};
    buffer.base_addr = capture.lines;
    jpeg_config_t encoder{};
    encoder.mode = JPEG_MODE;
    encoder.vsync = SYNC_HIGH_LEVEL;
    encoder.hsync = SYNC_HIGH_LEVEL;
    encoder.sensor_fmt = YUV_FORMAT_YUYV;
    encoder.x_pixel = buffer.x_pixel;
    encoder.y_pixel = buffer.y_pixel;
    capture.powered = true;
    return bk_yuv_buf_init(&buffer) == BK_OK && bk_jpeg_enc_init(&encoder) == BK_OK &&
           bk_jpeg_enc_register_isr(JPEG_EOF, on_frame_end, nullptr) == BK_OK &&
           bk_jpeg_enc_register_isr(JPEG_FRAME_ERR, on_encoder_error, nullptr) == BK_OK &&
           bk_yuv_buf_register_isr(YUV_BUF_VSYNC_NEGEDGE, on_vsync, nullptr) == BK_OK &&
           bk_yuv_buf_register_isr(YUV_BUF_SEN_RESL, on_buffer_error, nullptr) == BK_OK &&
           bk_yuv_buf_register_isr(YUV_BUF_FULL, on_buffer_error, nullptr) == BK_OK &&
           bk_yuv_buf_register_isr(YUV_BUF_ENC_SLOW, on_buffer_error, nullptr) == BK_OK;
}

/** @brief Allocates the frame slots and the line buffer. */
bool allocate(const Mode& mode) {
    // Half a byte per pixel, well above the upper size of the best quality; see apply_quality().
    const auto bytes = (std::size_t{capture.pixels} / 2U + kTransferBytes - 1U) / kTransferBytes *
                       kTransferBytes;
    for (std::size_t i = 0; i < ring.kSlots; ++i) {
        auto* const slot = static_cast<std::uint8_t*>(psram_malloc(bytes));
        if (slot == nullptr)
            return false;
        ring.add(slot, bytes);
    }
    // Always internal RAM, as in the SDK: encoder and sensor work on it at the pixel clock.
    capture.lines =
        static_cast<std::uint8_t*>(os_malloc(std::size_t{mode.width} * kLineBufferLines * 2U));
    return capture.lines != nullptr;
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
    if (frame_signal == nullptr && rtos_init_semaphore(&frame_signal, 1) != BK_OK)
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
    if (capture.active || ring.attached())
        return Result::busy;
    if (mode.width == 0U || mode.width % kSizeStep != 0U || mode.width > kMaximumSize ||
        mode.height == 0U || mode.height % kSizeStep != 0U || mode.height > kMaximumSize)
        return Result::invalid_argument;
    capture.pixels = std::uint32_t{mode.width} * mode.height;
    if (!allocate(mode)) {
        release_capture();
        return Result::no_memory;
    }
    ring.open();
    capture.slot = ring.reserve();
    if (!prepare_transfer() || !prepare_encoder(mode)) {
        release_capture();
        return Result::failed;
    }
    const SpinlockGuard guard(capture_lock);
    capture.active = true;
    start_transfer();
    (void)bk_yuv_buf_start(JPEG_MODE);
    return Result::success;
}

void set_quality(const std::uint8_t quality) {
    const SpinlockGuard guard(capture_lock);
    capture.quality = quality;
}

void stop() {
    halt_capture();
    // The pads go first, so no pixel arrives while the hardware is reset.
    if (clock_on) {
        (void)sys_drv_set_cis_auxs_clk_en(0U);
        release_pads();
        clock_on = false;
    }
    release_capture();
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

bool serve(const bool enable, const std::uint16_t) {
    if (enable)
        AddLog(LogLevel::error, "CAM: the stream server is not available on BK7258");
    return !enable;
}

bool serving() {
    return false;
}

std::uint32_t serves() {
    return 0;
}

} // namespace newmota::platform::camera
