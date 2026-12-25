/*
  spi_controller.cpp - Armino SPI controller owner

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file spi_controller.cpp
 * @brief SPI0/SPI1 of the BK7258 as polled masters, shared by devices with identical pins.
 *
 * This uses the SDK's register layer (ap/middleware/soc/bk7258_ap/hal/spi_ll.h) without its
 * driver: bk_spi_init() always takes four fixed pads, chip select and MISO among them, and its
 * transfers wait for their interrupt without a time limit. The clock comes from the 26 MHz crystal
 * only. Faster rates need the audio PLL, which the SDK's audio drivers retune and switch off.
 */
#include "newmota/platform/spi_controller.h"

#include "newmota/platform/platform.h"
#include "pads.h"

#include <algorithm>
#include <array>

extern "C" {
#include <driver/gpio.h>
#include <modules/pm.h>
#include <os/os.h>
#include "spi_ll.h"
#include "sys_hal.h"
}

namespace newmota::platform::spi_controller {
namespace {

using armino::map_pin;
using armino::release_pin;

constexpr std::uint32_t kCrystalHz = 26000000U;
constexpr std::uint32_t kTimeoutMs = 100U;
constexpr std::size_t kInFlight = 32U; // The RX FIFO holds more: its interrupt level goes to 48.
constexpr std::size_t kMaximumRun = 4095U; // 12-bit length; 0 would mean no limit.

// Bits of the interrupt status register (SDK soc/spi_struct.h). Writing 1 clears a flag.
constexpr std::uint32_t kTxFinished = 1U << 13U;
constexpr std::uint32_t kFlags = 0x7f00U;
constexpr std::uint32_t kClearFifos = 3U << 16U;

/** @brief State before the first transfer. The clock idles high for a panel without CS, which
 * would take a later change to mode 3 for a clock edge. */
constexpr Format kIdleFormat{400000U, 3U, 8U};

struct Bus final {
    Wiring wiring{};
    Format format{};
    std::uint8_t users{};
};

std::array<Bus, 2> buses{};

[[nodiscard]] spi_hw_t* device(const std::uint8_t bus) {
    return reinterpret_cast<spi_hw_t*>(bus != 0U ? SOC_SPI1_REG_BASE : SOC_SPI_REG_BASE);
}

/** @brief SPI0 on P14/16/17, P33/35/36 or P44/46/47, SPI1 on P2/4/5 (SCLK/MOSI/MISO), as the
 * SDK's soc/gpio_map.h lists them. */
[[nodiscard]] bool route(const Wiring& wiring) {
    const auto pins = [&](const int clock) {
        return wiring.clock == clock && wiring.mosi == clock + 2 &&
               (wiring.miso < 0 || wiring.miso == clock + 3);
    };
    return wiring.bus == 0U ? pins(14) || pins(33) || pins(44) : wiring.bus == 1U && pins(2);
}

[[nodiscard]] bool same(const Wiring& left, const Wiring& right) {
    return left.clock == right.clock && left.mosi == right.mosi && left.miso == right.miso;
}

/** @brief The clock is 26 MHz / (2 * divider), or 26 MHz with divider 0 (SDK spi_hal.c). Rounds
 * the divider up, so @p hz stays an upper bound; the SDK rounds it down. */
[[nodiscard]] std::uint32_t divider(const std::uint32_t hz) {
    return hz >= kCrystalHz ? 0U : (kCrystalHz + 2U * hz - 1U) / (2U * hz);
}

[[nodiscard]] bool supported(const Format& format) {
    return format.hz != 0U && divider(format.hz) <= SPI_F_CLK_DIV_M && format.mode <= 3U &&
           format.bits == 8U;
}

void program(spi_hw_t* const spi, const Format& format) {
    spi_ll_disable(spi);
    spi_ll_set_cpol(spi, (format.mode & 2U) != 0U ? SPI_POLARITY_HIGH : SPI_POLARITY_LOW);
    spi_ll_set_cpha(spi, (format.mode & 1U) != 0U ? SPI_PHASE_2ND_EDGE : SPI_PHASE_1ST_EDGE);
    spi_ll_set_clk_div(spi, divider(format.hz));
    spi_ll_enable(spi);
}

/**
 * @brief Clocks up to @ref kMaximumRun bytes and returns when the last bit left the wire.
 *
 * The SDK's bk_spi_write_bytes() also fills the FIFO from a task that others can preempt: the
 * length is set beforehand, and an empty FIFO only pauses the clock. The data register is written
 * whole: a write to its bit field would read it first and take a received byte out of the FIFO.
 */
[[nodiscard]] Result clock_bytes(spi_hw_t* const spi, const std::uint8_t* const tx,
    std::uint8_t* const rx, const std::size_t size) {
    auto last_progress = monotonic_milliseconds();
    spi->int_status.v = kClearFifos | kFlags;
    spi_ll_set_tx_trans_len(spi, size);
    spi_ll_set_rx_trans_len(spi, rx != nullptr ? size : 0U);
    // Polled with its interrupt enabled, as the SDK's flash_bypass.c does. The core never sees that
    // interrupt, because the system controller's gate for it stays closed.
    spi_ll_enable_tx_finish_int(spi);
    if (rx != nullptr)
        spi_ll_enable_tx_rx(spi);
    else
        spi_ll_enable_tx(spi);
    auto result = Result::success;
    std::size_t sent = 0;
    std::size_t received = 0;
    while (true) {
        const auto before = sent + received;
        while (sent < size && (rx == nullptr || sent - received < kInFlight) &&
               spi_ll_is_tx_fifo_wr_ready(spi)) {
            spi->data.v = tx != nullptr ? tx[sent] : 0xffU;
            ++sent;
        }
        while (rx != nullptr && received < sent && spi_ll_is_rx_fifo_rd_ready(spi))
            rx[received++] = static_cast<std::uint8_t>(spi_ll_read_byte(spi));
        if (sent == size && (rx == nullptr || received == size) &&
            (spi_ll_get_interrupt_status(spi) & kTxFinished) != 0U)
            break;
        const auto now = monotonic_milliseconds();
        if (sent + received != before) {
            last_progress = now;
        } else if (now - last_progress >= kTimeoutMs) {
            result = Result::timeout;
            break;
        }
    }
    spi->cfg.v = 0U;
    spi->int_status.v = kFlags;
    return result;
}

void power(const std::uint8_t bus, const pm_dev_clk_pwr_e state) {
    (void)bk_pm_clock_ctrl(bus != 0U ? PM_CLK_ID_SPI_2 : PM_CLK_ID_SPI_1, state);
}

/** @brief Stops the controller and returns its pads to inputs. */
void stop(const Wiring& wiring) {
    spi_ll_disable(device(wiring.bus));
    release_pin(wiring.clock);
    release_pin(wiring.mosi);
    release_pin(wiring.miso);
    power(wiring.bus, PM_CLK_CTRL_PWR_DOWN);
}

} // namespace

Result preflight(const Wiring& wiring, const Format& format) {
    return route(wiring) && supported(format) ? Result::success : Result::unsupported;
}

std::uint32_t maximum_hz(const std::uint8_t bus) {
    return bus > 1U ? 0U : kCrystalHz;
}

bool miso_readable() {
    return false; // The SDK switches the GPIO input of a pad off when it maps a signal to it.
}

Result acquire(const Wiring& wiring, Lease& lease) {
    if (lease.valid())
        return Result::failed;
    if (!route(wiring))
        return Result::unsupported;
    auto& bus = buses[wiring.bus];
    if (bus.users != 0U) {
        if (!same(bus.wiring, wiring))
            return Result::conflict;
        if (bus.users == UINT8_MAX)
            return Result::busy;
    } else {
        const auto second = wiring.bus != 0U;
        power(wiring.bus, PM_CLK_CTRL_PWR_UP);
        // The selector shares its register with other clocks, which the other core may change.
        const auto saved = rtos_enter_critical();
        sys_hal_spi_select_clock(second ? SPI_ID_1 : SPI_ID_0, SPI_CLK_XTAL);
        rtos_exit_critical(saved);
        auto* const spi = device(wiring.bus);
        spi->ctrl.v = 0U;
        spi->cfg.v = 0U;
        spi_ll_init(spi);
        spi_ll_set_role_master(spi);
        // As the SDK's masters. The chip select signal gets no pad; each device drives a GPIO.
        spi_ll_set_wire_mode(spi, SPI_4WIRE_MODE);
        program(spi, kIdleFormat);
        if (!map_pin(wiring.clock, second ? GPIO_DEV_SPI1_SCK : GPIO_DEV_SPI0_SCK) ||
            !map_pin(wiring.mosi, second ? GPIO_DEV_SPI1_MOSI : GPIO_DEV_SPI0_MOSI) ||
            !map_pin(wiring.miso, second ? GPIO_DEV_SPI1_MISO : GPIO_DEV_SPI0_MISO)) {
            stop(wiring);
            return Result::failed;
        }
        if (wiring.miso >= 0) // An SD card releases MISO between responses.
            (void)bk_gpio_pull_up(static_cast<gpio_id_t>(wiring.miso));
        // The SDK's driver raises the clock pad's drive strength the same way.
        (void)bk_gpio_set_capacity(static_cast<gpio_id_t>(wiring.clock), 1U);
        bus.wiring = wiring;
        bus.format = kIdleFormat;
    }
    ++bus.users;
    lease.bus_ = wiring.bus;
    return Result::success;
}

Result release(Lease& lease) {
    if (!lease.valid() || buses[lease.bus()].users == 0U)
        return Result::failed;
    auto& bus = buses[lease.bus()];
    if (--bus.users == 0U) {
        stop(bus.wiring);
        bus = {};
    }
    lease = {};
    return Result::success;
}

Result prepare(const Lease& lease, const Format& format) {
    if (!lease.valid())
        return Result::failed;
    if (!supported(format))
        return Result::unsupported;
    auto& active = buses[lease.bus()].format;
    if (active.hz != format.hz || active.mode != format.mode) {
        program(device(lease.bus()), format);
        active = format;
    }
    return Result::success;
}

Result exchange(const Lease& lease, const Format& format, const std::uint8_t* const tx,
    std::uint8_t* const rx, const std::size_t size) {
    const auto prepared = prepare(lease, format);
    if (prepared != Result::success)
        return prepared;
    auto* const spi = device(lease.bus());
    for (std::size_t done = 0; done < size;) {
        const auto run = std::min(size - done, kMaximumRun);
        const auto result = clock_bytes(
            spi, tx != nullptr ? tx + done : nullptr, rx != nullptr ? rx + done : nullptr, run);
        if (result != Result::success) {
            buses[lease.bus()].format = {}; // The next user programs the controller again.
            return result;
        }
        done += run;
    }
    return Result::success;
}

Result write_9bit(
    const Lease&, const Format&, const bool, const std::uint8_t* const, const std::size_t) {
    return Result::unsupported; // The controller has 8-bit and 16-bit frames only.
}

} // namespace newmota::platform::spi_controller
