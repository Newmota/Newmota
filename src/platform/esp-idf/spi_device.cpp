/*
  spi_device.cpp - shared-bus SPI devices on ESP-IDF

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file spi_device.cpp
 * @brief spi_device.h over an ESP-IDF device on the shared SPI host.
 *
 * All data passes through one small internal buffer of the device. The DMA controller writes
 * whole words, so a reply of odd length must not go straight into a caller's buffer, and the
 * driver would allocate memory for every transfer from PSRAM or an unaligned address. On the P4 it
 * still allocates 64 bytes for a reply whose length is not a multiple of the cache line.
 */
#include "newmota/platform/spi_device_frame.h"
#include "spi_host.h"

#include "esp_clk_tree.h"
#include "esp_heap_caps.h"
#include "hal/spi_ll.h"
#include "soc/soc_caps.h"
#include "soc/spi_reg.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <utility>

namespace newmota::platform::spi_device {

struct Device final {
    Config config{};
    spi_host::Lease lease{};
    spi_device_handle_t handle{};
    std::uint8_t* buffer{};
};

namespace {

constexpr std::size_t kBufferBytes = 256U;
constexpr std::size_t kBufferAlignment = 64U; // The largest internal cache line, on the P4.

/** @brief At most one lease per host that stays until restart, see @ref attach. */
std::array<spi_host::Lease, SOC_SPI_PERIPH_NUM> kept_leases{};

/** @brief Returns the clock that enters the controller, which ESP-IDF keeps at 80 MHz or below. */
[[nodiscard]] std::uint32_t input_hz() {
    constexpr std::uint32_t kLimit = 80000000U;
    std::uint32_t source{};
    (void)esp_clk_tree_src_get_freq_hz(static_cast<soc_module_clk_t>(SPI_CLK_SRC_DEFAULT),
        ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED, &source);
#if (defined(SPI_LL_SUPPORT_CLK_SRC_PRE_DIV) && SPI_LL_SUPPORT_CLK_SRC_PRE_DIV) ||                 \
    defined(SPI_LL_SRC_PRE_DIV_MAX)
    // The driver's smallest divider before the controller, always even.
    source /= std::max<std::uint32_t>((source / kLimit + 1U) & ~1U, 2U);
#endif
    return std::min(source, kLimit);
}

/**
 * @brief Returns a rate that the controller has and that does not exceed @p hz, or 0.
 *
 * The driver takes the nearest rate, which may be a faster one. It also gets rates wrong on the
 * C5 and C61 that need more than the smallest divider before the controller, so this uses only the
 * two dividers inside it: 1 to 64, and one of the width of SPI_CLKDIV_PRE.
 */
[[nodiscard]] std::uint32_t ceiling_rate(const std::uint32_t hz) {
    const auto input = input_hz();
    const auto wanted = (input - 1U) / hz + 1U;
    const auto first = (wanted - 1U) / 64U + 1U;
    const auto second = (wanted - 1U) / first + 1U;
    return first > SPI_CLKDIV_PRE + 1U ? 0U : input / (first * second);
}

/**
 * @brief Adds the device to the bus.
 *
 * When that fails for lack of memory, the driver keeps a slot of the bus occupied, and freeing the
 * bus would then abort. One lease per host stays in that case.
 */
[[nodiscard]] Result attach(Device& device, const std::uint32_t rate) {
    spi_device_interface_config_t native{};
    native.clock_speed_hz = static_cast<int>(rate);
    native.mode = device.config.mode;
    native.spics_io_num = -1;
    native.queue_size = 1;
    // Without this flag ESP-IDF refuses rates above the read limit of the classic ESP32, which
    // does not concern devices that are only written to.
    native.flags = SPI_DEVICE_NO_DUMMY | (device.config.lsb_first ? SPI_DEVICE_BIT_LSBFIRST : 0U);
    const auto host = device.lease.host();
    const auto error = spi_bus_add_device(host, &native, &device.handle);
    if (error == ESP_OK)
        return Result::success;
    auto& kept = kept_leases[static_cast<std::size_t>(host)];
    if (!kept.valid())
        kept = std::exchange(device.lease, {});
    return error == ESP_ERR_NO_MEM ? Result::no_memory : Result::failed;
}

[[nodiscard]] Result acquire_host(const Config& config, spi_host::Lease& lease) {
    spi_bus_config_t bus{};
    bus.sclk_io_num = config.clock;
    bus.mosi_io_num = config.mosi;
    bus.miso_io_num = config.miso;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = kBufferBytes;
    switch (spi_host::acquire(static_cast<spi_host_device_t>(SPI2_HOST + config.bus), bus,
        spi_host::Use::shared, lease)) {
    case spi_host::Result::success:
        return Result::success;
    case spi_host::Result::unsupported:
        return Result::unsupported;
    case spi_host::Result::busy:
    case spi_host::Result::conflict:
        return Result::busy;
    case spi_host::Result::no_memory:
        return Result::no_memory;
    case spi_host::Result::failed:
        break;
    }
    return Result::failed;
}

[[nodiscard]] Result clock_segment(Device& device, const Segment& segment) {
    for (std::size_t done = 0; done < segment.size;) {
        const auto size = std::min(segment.size - done, kBufferBytes);
        if (segment.tx != nullptr)
            std::memcpy(device.buffer, segment.tx + done, size);
        else
            std::memset(device.buffer, 0, size);
        spi_transaction_t transaction{};
        transaction.length = size * 8U;
        transaction.tx_buffer = device.buffer;
        transaction.rx_buffer = segment.rx != nullptr ? device.buffer : nullptr;
        if (spi_device_polling_transmit(device.handle, &transaction) != ESP_OK)
            return Result::failed;
        if (segment.rx != nullptr)
            std::memcpy(segment.rx + done, device.buffer, size);
        done += size;
    }
    return Result::success;
}

} // namespace

bool miso_readable() {
    return true;
}

Result open(const Config& config, Device*& device) {
    device = nullptr;
    const auto rate = ceiling_rate(config.hz);
    if (rate == 0U)
        return Result::unsupported_rate;
    auto* opened = new (std::nothrow) Device{};
    if (opened == nullptr)
        return Result::no_memory;
    opened->config = config;
    opened->buffer = static_cast<std::uint8_t*>(heap_caps_aligned_alloc(
        kBufferAlignment, kBufferBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    auto result = opened->buffer != nullptr ? acquire_host(config, opened->lease)
                                            : Result::no_memory;
    if (result == Result::success)
        result = attach(*opened, rate);
    if (result != Result::success)
        close(opened);
    device = opened;
    return result;
}

void close(Device*& device) {
    if (device == nullptr)
        return;
    if (device->handle != nullptr)
        (void)spi_bus_remove_device(device->handle);
    if (device->lease.valid())
        (void)spi_host::release(device->lease);
    heap_caps_free(device->buffer);
    delete device;
    device = nullptr;
}

Result transfer(Device& device, const Segment* const segments, const std::size_t count) {
    if (spi_host::acquire_bus(device.lease, device.handle) != ESP_OK)
        return Result::failed;
    const auto result = detail::run_frame(device.config, segments, count,
        [&](const Segment& segment) { return clock_segment(device, segment); });
    spi_device_release_bus(device.handle);
    return result;
}

} // namespace newmota::platform::spi_device
