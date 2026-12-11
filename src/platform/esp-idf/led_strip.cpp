/*
  led_strip.cpp - ESP-IDF native LED strip adapter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file led_strip.cpp
 * @brief ESP-IDF native LED strip adapter.
 */

#include "newmota/platform/led_strip.h"
#include "newmota/platform/gpio.h"
#include "soc/soc_caps.h"
#include "driver/spi_master.h"
#if SOC_RMT_SUPPORTED
#include "driver/rmt_tx.h"
#include "esp_attr.h"
#include "esp_private/rmt.h" // Pinned IDF 5.5/6.1 actual resolution query.
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#else
#include "spi_host.h"
#endif
#include <cstdlib>

namespace newmota::platform::led_strip {
namespace {
PinId pin{};
bool active{}, sending{};
std::size_t capacity{};
#if SOC_RMT_SUPPORTED
rmt_channel_handle_t channel{};
rmt_encoder_handle_t encoder{};
portMUX_TYPE completion_lock = portMUX_INITIALIZER_UNLOCKED;
bool transmission_done{}; ///< Access only while completion_lock is held.

/** @brief Publishes completion after the final symbol and reset have drained. */
bool IRAM_ATTR on_transmission_done(rmt_channel_handle_t, const rmt_tx_done_event_data_t*, void*) {
    portENTER_CRITICAL_ISR(&completion_lock);
    transmission_done = true;
    portEXIT_CRITICAL_ISR(&completion_lock);
    return false;
}

/** @brief Encodes a frame from the wire bytes, as Tasmota's TasmotaLED RMT pusher does.
 *
 * The same waveform the 1000/1100 symbols gave, in 3.2 MHz ticks: bit 0 is 1 HIGH and 3 LOW,
 * bit 1 is 2 HIGH and 2 LOW, MSB first. One LOW reset symbol before and after the data lasts as
 * long as kResetBytes zero bytes did. The RMT ISR reads the wire bytes during the transfer, so
 * they stay immutable until readiness() reports the frame done. One port, so one static encoder.
 */
struct FrameEncoder {
    rmt_encoder_t base{};
    rmt_encoder_handle_t bits{};
    rmt_encoder_handle_t copy{};
    rmt_symbol_word_t reset{};
    unsigned stage{}; ///< 0 leading reset, 1 data, 2 trailing reset.
} frame;

constexpr unsigned kResetTicks = kResetBytes * 8U; // Two 4-tick symbols per zero byte.

rmt_symbol_word_t symbol(const unsigned level0, const unsigned ticks0, const unsigned ticks1) {
    rmt_symbol_word_t s{};
    s.level0 = level0 & 1U;
    s.duration0 = ticks0 & 0x7fffU;
    s.level1 = 0;
    s.duration1 = ticks1 & 0x7fffU;
    return s;
}

RMT_ENCODER_FUNC_ATTR
std::size_t encode_frame(rmt_encoder_t*, rmt_channel_handle_t channel, const void* data,
    std::size_t size, rmt_encode_state_t* result) {
    std::size_t encoded{};
    unsigned state = RMT_ENCODING_RESET;
    for (;;) {
        rmt_encode_state_t step = RMT_ENCODING_RESET;
        encoded += frame.stage == 1U ? frame.bits->encode(frame.bits, channel, data, size, &step)
                                     : frame.copy->encode(frame.copy, channel, &frame.reset,
                                           sizeof(frame.reset), &step);
        const bool complete = step & RMT_ENCODING_COMPLETE;
        if (complete && ++frame.stage == 3U) {
            frame.stage = 0;
            state |= RMT_ENCODING_COMPLETE;
        }
        if (step & RMT_ENCODING_MEM_FULL)
            state |= RMT_ENCODING_MEM_FULL;
        // Yield when the RMT memory is full; carry on with the next stage otherwise.
        if (!complete || state != RMT_ENCODING_RESET)
            break;
    }
    *result = static_cast<rmt_encode_state_t>(state);
    return encoded;
}

RMT_ENCODER_FUNC_ATTR
esp_err_t reset_frame(rmt_encoder_t*) {
    rmt_encoder_reset(frame.bits);
    rmt_encoder_reset(frame.copy);
    frame.stage = 0;
    return ESP_OK;
}

esp_err_t delete_frame(rmt_encoder_t*) {
    auto error = rmt_del_encoder(frame.bits);
    if (const auto copy = rmt_del_encoder(frame.copy); error == ESP_OK)
        error = copy;
    frame.bits = frame.copy = nullptr;
    return error;
}

/** @brief Creates the frame encoder; on failure no sub-encoder remains. */
esp_err_t new_frame_encoder() {
    rmt_bytes_encoder_config_t bits{};
    bits.bit0 = symbol(1, 1, 3);
    bits.bit1 = symbol(1, 2, 2);
    bits.flags.msb_first = 1;
    auto error = rmt_new_bytes_encoder(&bits, &frame.bits);
    if (error != ESP_OK)
        return error;
    rmt_copy_encoder_config_t copy{};
    error = rmt_new_copy_encoder(&copy, &frame.copy);
    if (error != ESP_OK) {
        rmt_del_encoder(frame.bits);
        frame.bits = nullptr;
        return error;
    }
    frame.base.encode = encode_frame;
    frame.base.reset = reset_frame;
    frame.base.del = delete_frame;
    frame.reset = symbol(0, kResetTicks / 2U, kResetTicks / 2U);
    frame.stage = 0;
    encoder = &frame.base;
    return ESP_OK;
}
#else
spi_host::Lease lease{};
spi_device_handle_t device{};
spi_transaction_t transaction{};
constexpr auto host = SPI2_HOST;
#endif
} // namespace

Wire wire() {
#if SOC_RMT_SUPPORTED
    return Wire::bytes;
#else
    return Wire::symbols;
#endif
}

Result open(PinId pad, std::size_t bytes, Port& port) {
    if (!bytes || bytes > wire_size(kMaximumPixels, true, wire()))
        return Result::invalid_argument;
    if (!pad.valid() || !gpio_available(pad))
        return Result::unsupported;
    if (active)
        return Result::busy;
#if SOC_RMT_SUPPORTED
    rmt_tx_channel_config_t config{};
    config.gpio_num = static_cast<gpio_num_t>(pad.value());
    config.clk_src = RMT_CLK_SRC_DEFAULT;
    config.resolution_hz = 3200000;
    config.trans_queue_depth = 1;
    // 192 symbols as Tasmota's TasmotaLED: one 64-word block gives the refill ISR only about
    // 40 us, and Wi-Fi interrupts beyond that corrupt bits. Chips with less RMT memory use one
    // block.
    config.mem_block_symbols = 192;
    auto error = rmt_new_tx_channel(&config, &channel);
    if (error != ESP_OK) {
        config.mem_block_symbols = SOC_RMT_MEM_WORDS_PER_CHANNEL;
        error = rmt_new_tx_channel(&config, &channel);
    }
    if (error != ESP_OK)
        return Result::busy;
    std::uint32_t rate{};
    error = rmt_get_channel_resolution(channel, &rate);
    if (error == ESP_OK && rate >= 3000000 && rate <= 3250000)
        error = new_frame_encoder();
    else
        error = ESP_ERR_NOT_SUPPORTED;
    if (error == ESP_OK) {
        rmt_tx_event_callbacks_t callbacks{};
        callbacks.on_trans_done = on_transmission_done;
        error = rmt_tx_register_event_callbacks(channel, &callbacks, nullptr);
    }
    if (error == ESP_OK)
        error = rmt_enable(channel);
    if (error != ESP_OK) {
        bool cleaned = true;
        if (encoder && rmt_del_encoder(encoder) != ESP_OK)
            cleaned = false;
        if (rmt_del_channel(channel) != ESP_OK)
            cleaned = false;
        encoder = nullptr;
        channel = nullptr;
        return cleaned ? Result::unsupported : Result::failed;
    }
#else
    spi_bus_config_t bus{};
    bus.mosi_io_num = pad.value();
    bus.miso_io_num = bus.sclk_io_num = bus.quadwp_io_num = bus.quadhd_io_num = -1;
    bus.max_transfer_sz = static_cast<int>(bytes);
    // The strip owns the host: its fixed 3.2 MHz frames leave no gaps for other devices.
    const auto leased = spi_host::acquire(host, bus, spi_host::Use::exclusive, lease);
    if (leased != spi_host::Result::success)
        return leased == spi_host::Result::no_memory ? Result::no_memory : Result::busy;
    esp_err_t error = ESP_OK;
    spi_device_interface_config_t config{};
    config.clock_speed_hz = 3200000;
    config.spics_io_num = -1;
    config.queue_size = 1;
    config.flags = SPI_DEVICE_HALFDUPLEX;
    error = spi_bus_add_device(host, &config, &device);
    int rate{};
    if (error == ESP_OK)
        error = spi_device_get_actual_freq(device, &rate);
    if (error != ESP_OK || rate < 3000 || rate > 3250) {
        bool cleaned = true;
        if (device && spi_bus_remove_device(device) != ESP_OK)
            cleaned = false;
        if (spi_host::release(lease) != spi_host::Result::success)
            cleaned = false;
        device = nullptr;
        return cleaned ? Result::unsupported : Result::failed;
    }
#endif
    capacity = bytes;
    pin = pad;
    active = true;
    sending = false;
    port = 0;
    return Result::success;
}

Result readiness(Port port) {
    if (port != 0 || !active)
        return Result::busy;
    if (!sending)
        return Result::success;
#if SOC_RMT_SUPPORTED
    // IDF logs a timeout for an ordinary busy poll. The callback runs after
    // the completed descriptor is queued, so only reap once it is available.
    portENTER_CRITICAL(&completion_lock);
    const bool done = transmission_done;
    portEXIT_CRITICAL(&completion_lock);
    if (!done)
        return Result::busy;
    if (rmt_tx_wait_all_done(channel, 0) != ESP_OK)
        return Result::failed;
#else
    spi_transaction_t* completed{};
    if (spi_device_get_trans_result(device, &completed, 0) != ESP_OK)
        return Result::busy;
#endif
    sending = false;
    return Result::success;
}

Result transmit(Port port, const std::uint8_t* data, std::size_t size) {
    if (port != 0 || !active || !data || !size || size > capacity)
        return Result::invalid_argument;
    if (const auto result = readiness(port); result != Result::success)
        return result;
#if SOC_RMT_SUPPORTED
    rmt_transmit_config_t config{};
    config.flags.eot_level = 0;
    portENTER_CRITICAL(&completion_lock);
    transmission_done = false;
    portEXIT_CRITICAL(&completion_lock);
    const auto error = rmt_transmit(channel, encoder, data, size, &config);
#else
    transaction = {};
    transaction.length = size * 8;
    transaction.tx_buffer = data;
    const auto error = spi_device_queue_trans(device, &transaction, 0);
#endif
    if (error != ESP_OK)
        return Result::failed;
    sending = true;
    return Result::success;
}

Result close(Port port) {
    if (port != 0 || !active)
        return Result::invalid_argument;
    if (const auto result = readiness(port); result != Result::success)
        return result;
#if SOC_RMT_SUPPORTED
    if (rmt_disable(channel) != ESP_OK || rmt_del_channel(channel) != ESP_OK)
        return Result::failed;
    channel = nullptr;
    if (rmt_del_encoder(encoder) != ESP_OK)
        return Result::failed;
    encoder = nullptr;
#else
    if (spi_bus_remove_device(device) != ESP_OK)
        return Result::failed;
    device = nullptr;
    if (spi_host::release(lease) != spi_host::Result::success)
        return Result::failed;
#endif
    if (gpio_configure_input(pin, GpioPull::none) != GpioResult::success)
        return Result::failed;
    active = false;
    capacity = 0;
    pin = {};
    return Result::success;
}
} // namespace newmota::platform::led_strip
