/*
  adc.cpp - Armino ADC adapter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file adc.cpp
 * @brief Calibrated ADC conversions, carried out by the CP image.
 *
 * The AP's client (ap/middleware/driver/saradc/saradc_client.c) sends every step to the CP, which
 * shares the converter with its temperature and supply measurements. bk_adc_acquire() locks it for
 * one conversion; each call blocks for one exchange between the images.
 */

#include "newmota/platform/adc.h"

#include <cstdint>

extern "C" {
#include <driver/adc.h>
#include <driver/gpio.h>
#include "gpio_driver.h"
}

namespace newmota::platform::adc {
namespace {

// From the SDK's saradc_example.c; the divider makes it 3.25 MHz. A result takes 32 samples of 16
// clocks each (cp/middleware/soc/bk7258/soc/adc_struct.h), about 160 us.
constexpr std::uint32_t kConversionClock = 0x30A0C5U;
constexpr std::uint32_t kSteadyControl = 7U;
constexpr std::uint32_t kReadTimeoutMs = 10U;
constexpr int kNoChannel = -1;
/** @brief The channel of the running conversion, or kNoChannel. */
int active_channel{kNoChannel};

/** @brief Maps a pad to its channel, ADC_DEV_MAP in the SDK's CP soc/adc_map.h. */
[[nodiscard]] int channel_for_pin(const PinId pin) {
    switch (pin.value()) {
    case 25:
        return 1;
    case 24:
        return 2;
    case 23:
        return 3;
    case 28:
        return 4;
    case 22:
        return 5;
    case 21:
        return 6;
    case 8:
        return 10;
    case 0:
        return 12;
    case 1:
        return 13;
    case 12:
        return 14;
    case 13:
        return 15;
    default:
        return kNoChannel;
    }
}

/** @brief Stops the converter and gives it back to the CP. */
[[nodiscard]] bool release_converter() {
    const bool stopped = bk_adc_stop() == BK_OK;
    const bool closed = bk_adc_deinit(static_cast<adc_chan_t>(active_channel)) == BK_OK;
    const bool released = bk_adc_release() == BK_OK;
    active_channel = kNoChannel;
    return stopped && closed && released;
}

} // namespace

Result open(const PinId pin) {
    const int channel = channel_for_pin(pin);
    if (!gpio_available(pin) || channel == kNoChannel) {
        return Result::unsupported;
    }
    // The CP leaves the pad to the caller. Mapping switches off its input, output and pull, and
    // needs a pad without another function.
    const auto id = static_cast<gpio_id_t>(pin.value());
    const auto function = static_cast<gpio_dev_t>(GPIO_DEV_ADC0 + channel);
    return gpio_dev_unmap(id) == BK_OK && gpio_dev_map(id, function) == BK_OK ? Result::success
                                                                              : Result::failed;
}

Result start(const PinId pin) {
    if (active_channel != kNoChannel) {
        return Result::busy;
    }
    if (bk_adc_acquire() != BK_OK) {
        return Result::failed;
    }
    active_channel = channel_for_pin(pin);
    const auto channel = static_cast<adc_chan_t>(active_channel);
    // As in the SDK's saradc_example.c. The input divider of 3 is the one the factory calibration
    // refers to and covers the supply voltage.
    adc_config_t config{};
    config.chan = channel;
    config.adc_mode = ADC_CONTINUOUS_MODE;
    config.src_clk = ADC_SCLK_XTAL_26M;
    config.clk = kConversionClock;
    config.saturate_mode = ADC_SATURATE_MODE_3;
    config.steady_ctrl = kSteadyControl;
    config.vol_div = ADC_VOL_DIV_3;
    if (bk_adc_init(channel) == BK_OK && bk_adc_set_config(&config) == BK_OK &&
        bk_adc_enable_bypass_clalibration() == BK_OK && bk_adc_start() == BK_OK) {
        return Result::success;
    }
    (void)release_converter();
    return Result::failed;
}

Result finish(Reading& reading) {
    if (active_channel == kNoChannel) {
        return Result::failed;
    }
    const auto channel = static_cast<UINT8>(active_channel);
    std::uint16_t raw = 0U;
    const bool converted = bk_adc_read(&raw, kReadTimeoutMs) == BK_OK;
    if (!release_converter() || !converted) {
        return Result::failed;
    }
    // The CP multiplies its result in volts by 1000 before it answers.
    const float millivolts = bk_adc_data_calculate(raw, channel);
    reading.raw = raw;
    reading.millivolts = millivolts > 0.0F ? static_cast<std::uint32_t>(millivolts) : 0U;
    reading.reference = Reference::sdk_calibrated;
    return Result::success;
}

Result cancel() {
    return active_channel == kNoChannel || release_converter() ? Result::success : Result::failed;
}

Result close(const PinId pin) {
    return gpio_configure_input(pin, GpioPull::none) == GpioResult::success ? Result::success
                                                                            : Result::failed;
}

} // namespace newmota::platform::adc
