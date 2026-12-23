/*
  serial.cpp - Armino native serial adapter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file serial.cpp
 * @brief UART1 and UART2 of the AP image with bounded receive storage.
 *
 * UART0 belongs to the CP image and its console. bk_uart_init() connects both pads of a UART
 * (ap/middleware/driver/uart/uart_driver.c, uart_id_init_common), so a port needs both; a request
 * for one direction would take a pad the template may use otherwise.
 */
#include "newmota/platform/gpio.h"
#include "newmota/platform/platform.h"
#include "newmota/platform/serial_ring.h"
#include "spinlock_guard.h"
#include <algorithm>
#include <initializer_list>

extern "C" {
#include <driver/uart.h>

/** @brief Takes one byte from the hardware FIFO, or returns -1; public in the SDK's source only. */
int uart_read_byte_ex(uart_id_t id, uint8_t* ch);
}

namespace newmota::platform::serial {
namespace {
// UART_HW_FIFO_SIZE of the SDK driver.
constexpr std::size_t kFifoSize = 128U;

RxRing ring;
Config config;
uart_id_t uart{UART_ID_MAX};
bool active{};
std::uint32_t idle_after{};
// The interrupt may run on the core that is not running the Newmota task.
SPINLOCK_SECTION volatile spinlock_t ring_lock = SPIN_LOCK_INIT;

/** @brief Moves received bytes to the ring. After an overflow, parity or stop bit error the SDK's
 * interrupt has already emptied the whole FIFO, good bytes included. */
void interrupt(uart_id_t id, void*) {
    armino::SpinlockGuard guard{ring_lock};
    if (id != uart)
        return;
    std::uint8_t byte{};
    for (std::size_t n = 0; n < kFifoSize && uart_read_byte_ex(id, &byte) == 0; ++n)
        ring.push(byte);
}

/** @brief Selects the UART of the given pads, or UART_ID_MAX for any other combination. */
[[nodiscard]] uart_id_t uart_of(const Config& c) {
    if (!c.rx.valid() || !c.tx.valid())
        return UART_ID_MAX;
    if (c.tx.value() == 0 && c.rx.value() == 1)
        return UART_ID_1;
    if (c.tx.value() == 31 && c.rx.value() == 30)
        return UART_ID_2;
    return UART_ID_MAX;
}

[[nodiscard]] bool start(const Config& c) {
    uart_config_t native{};
    native.baud_rate = c.baud;
    native.data_bits = static_cast<uart_data_bits_t>(UART_DATA_5_BITS + (c.data_bits - 5));
    native.parity = c.parity == Parity::none  ? UART_PARITY_NONE
                    : c.parity == Parity::odd ? UART_PARITY_ODD
                                              : UART_PARITY_EVEN;
    native.stop_bits = c.stop_bits == 1 ? UART_STOP_BITS_1 : UART_STOP_BITS_2;
    native.flow_ctrl = UART_FLOWCTRL_DISABLE;
    native.src_clk = UART_SCLK_XTAL_26M;
    // Without the SDK's own receive FIFO, its interrupt leaves the bytes to interrupt().
    return bk_uart_driver_init() == BK_OK && bk_uart_init(uart, &native) == BK_OK &&
           bk_uart_disable_sw_fifo(uart) == BK_OK &&
           bk_uart_register_rx_isr(uart, interrupt, nullptr) == BK_OK &&
           bk_uart_enable_rx_interrupt(uart) == BK_OK;
}

/** @brief Stops the interrupt and the UART, then returns both pads to inputs. */
[[nodiscard]] bool stop(const Config& c) {
    bool ok = bk_uart_disable_rx_interrupt(uart) == BK_OK;
    ok = bk_uart_deinit(uart) == BK_OK && ok;
    for (auto pin : {c.rx, c.tx})
        ok = gpio_configure_input(pin, GpioPull::none) == GpioResult::success && ok;
    return ok;
}

/** @brief Frees the ring after stop(), which does not wait for a handler on the other core: one
 * that runs has finished once the lock is taken, and a later one finds no UART. */
void release_ring() {
    {
        armino::SpinlockGuard guard{ring_lock};
        uart = UART_ID_MAX;
    }
    ring.release();
}
} // namespace

/** @brief Opens UART1 on GPIO0 Tx/GPIO1 Rx or UART2 on GPIO31 Tx/GPIO30 Rx. */
Result open(const Config& c, Port& p) {
    if ((!c.rx.valid() && !c.tx.valid()) || !c.baud || c.data_bits < 5 || c.data_bits > 8 ||
        c.stop_bits < 1 || c.stop_bits > 2 || !c.rx_capacity || c.rx_capacity > kMaximumRxCapacity)
        return Result::invalid_argument;
    const auto id = uart_of(c);
    if (c.inverted || id == UART_ID_MAX)
        return Result::unsupported;
    if (!(gpio_capabilities(c.rx) & capability_mask(PinCapability::input)) ||
        !(gpio_capabilities(c.tx) & capability_mask(PinCapability::output)))
        return Result::unavailable;
    if (active)
        return Result::busy;
    if (!ring.allocate(c.rx_capacity))
        return Result::no_memory;
    uart = id;
    if (!start(c)) {
        const bool stopped = stop(c);
        release_ring();
        return stopped ? Result::unsupported : Result::failed;
    }
    config = c;
    active = true;
    idle_after = monotonic_milliseconds();
    p = 1;
    return Result::success;
}

/** @brief Stops capture before releasing the receive ring. */
Result close(Port p) {
    if (p != 1 || !active)
        return Result::invalid_argument;
    const bool ok = stop(config);
    release_ring();
    active = false;
    return ok ? Result::success : Result::failed;
}

/** @brief Returns unread IRQ-captured bytes. */
std::size_t available(Port p) {
    return p == 1 && active ? ring.available() : 0;
}

/** @brief Consumes or peeks currently buffered bytes. */
Transfer read(Port p, std::uint8_t* data, std::size_t size, bool peek) {
    if (p != 1 || !active || (!data && size))
        return {Result::invalid_argument, 0};
    return ring.read(data, size, peek);
}

/** @brief Fills the empty FIFO once; the SDK call would wait as soon as the FIFO is full. */
Transfer write_some(Port p, const std::uint8_t* data, std::size_t size) {
    if (p != 1 || !active || (!data && size))
        return {Result::invalid_argument, 0};
    const auto n = std::min(size, kFifoSize - 1);
    if (n == 0 || !bk_uart_is_tx_over(uart))
        return {Result::success, 0};
    if (bk_uart_write_bytes(uart, data, static_cast<std::uint32_t>(n)) != BK_OK)
        return {Result::failed, 0};
    const auto now = monotonic_milliseconds();
    const auto start = now - idle_after < 0x80000000U ? now : idle_after;
    const auto bits =
        1U + config.data_bits + config.stop_bits + (config.parity != Parity::none ? 1U : 0U);
    // The SDK reports an empty FIFO only, so the last frame's end is taken from its duration.
    idle_after =
        start + static_cast<std::uint32_t>((n * bits * 1000U + config.baud - 1) / config.baud) + 1;
    return {Result::success, n};
}

/** @brief Requires an empty FIFO and the calculated end of the last stop bit. */
bool tx_idle(Port p) {
    return p == 1 && active && monotonic_milliseconds() - idle_after < 0x80000000U &&
           bk_uart_is_tx_over(uart);
}

/** @brief Discards staged RX bytes while preserving capture. */
void discard_rx(Port p) {
    if (p == 1 && active)
        ring.discard();
}

/** @brief Returns the overflow count; the SDK driver has no counter for line errors. */
Status status(Port p) {
    return p == 1 && active ? ring.status() : Status{};
}
} // namespace newmota::platform::serial
