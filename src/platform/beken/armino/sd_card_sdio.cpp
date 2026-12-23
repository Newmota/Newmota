/*
  sd_card_sdio.cpp - BK7258 SD host cards

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file sd_card_sdio.cpp
 * @brief SDIO-mode cards on the BK7258's SD host, polled, with one or four data lines.
 *
 * This uses the SDK's register layer (ap/middleware/soc/bk7258_ap/hal/sdio_ll.h) without its
 * drivers. sdio_host_driver.c only logs a block that the card rejected and reports the write as
 * done, and sd_card_driver.c fixes pads and bus width at build time, leaves transfers open between
 * calls and writes to an address outside this chip's SD host. The order of the register accesses
 * is theirs; sdcard/sdcard.c in the SDK polls the same status bits.
 *
 * The controller stops the card's clock while its FIFO is full on a read or empty on a write, so
 * a preempted transfer only pauses. The CPU moves the data, so buffers need no alignment and no
 * cache maintenance.
 */
#include "newmota/platform/sd_card.h"

#include "newmota/log.h"
#include "newmota/platform/platform.h"
#include "pads.h"

#include <array>
#include <cstring>

extern "C" {
#include <driver/gpio.h>
#include <modules/pm.h>
#include <os/os.h>
#include "sdio_ll.h"
#include "sys_hal.h"
}

namespace newmota::platform::detail {
namespace {

using armino::map_pin;
using armino::release_pin;

constexpr std::uint32_t kInitializeMs = 1000U; // ACMD41 may take up to 1 s.
constexpr std::uint32_t kReadMs = 200U;
constexpr std::uint32_t kWriteMs = 500U;
/** @brief A card that answered no status request for this long is gone. Some busy cards do not
 * answer, and the SDK's sd_card_driver.c knows cards that are busy for 30 ms or more after a stop
 * command. */
constexpr std::uint32_t kSilentMs = 100U;
constexpr std::uint32_t kSpinMs = 5U; // Longer waits for a busy card yield between requests.
constexpr std::uint32_t kRegisterMs = 100U; // For what the controller does without the card.
constexpr int kVersionAttempts = 3;
/** @brief Card clocks until a missing response counts as a timeout, the SDK's value for 100 kHz.
 * Cards answer within 64. */
constexpr std::uint32_t kResponseClocks = 2500U;

constexpr std::uint32_t kGoIdle = 0;
constexpr std::uint32_t kAllSendCid = 2;
constexpr std::uint32_t kSendRelativeAddress = 3;
constexpr std::uint32_t kAppSetBusWidth = 6;
constexpr std::uint32_t kSelectCard = 7;
constexpr std::uint32_t kSendIfCond = 8;
constexpr std::uint32_t kSendCsd = 9;
constexpr std::uint32_t kStopTransmission = 12;
constexpr std::uint32_t kSendStatus = 13;
constexpr std::uint32_t kSetBlockLength = 16;
constexpr std::uint32_t kReadBlocks = 18;
constexpr std::uint32_t kWriteBlocks = 25;
constexpr std::uint32_t kAppSendOpCond = 41;
constexpr std::uint32_t kAppCommand = 55;

// Response bits of the command register (SDK soc/sdio_struct.h).
constexpr std::uint32_t kCheckCrc = 1U << 3U;
constexpr std::uint32_t kNoResponse = 0U;
constexpr std::uint32_t kPlainResponse = 1U << 1U; // The OCR response carries no CRC.
constexpr std::uint32_t kLongResponse = 1U << 1U | 1U << 2U;
constexpr std::uint32_t kResponse = kPlainResponse | kCheckCrc;

// Flags of the interrupt status register. Writing 1 clears an end or timeout flag.
constexpr std::uint32_t kCommandFlags = SDIO_HOST_F_CMD_NO_RSP_END_INT |
                                        SDIO_HOST_F_CMD_RSP_END_INT |
                                        SDIO_HOST_F_CMD_RSP_TIMEOUT_INT;
constexpr std::uint32_t kDataFlags =
    SDIO_HOST_F_DATA_RECV_END_INT | SDIO_HOST_F_DATA_WR_END_INT | SDIO_HOST_F_DATA_TIMEOUT_INT;
constexpr std::uint32_t kCommandCrc = SDIO_HOST_F_CMD_RSP_CRC_OK | SDIO_HOST_F_CMD_RSP_CRC_FAIL;
constexpr std::uint32_t kDataCrc = SDIO_HOST_F_DATA_CRC_OK | SDIO_HOST_F_DATA_CRC_FAIL;
constexpr std::uint32_t kBlockAccepted = 2U; // The card's CRC status, SDK soc/sdio_ll_macro_def.h.

// FIFO state in the threshold register.
constexpr std::uint32_t kRxReady = 1U << 18U;
constexpr std::uint32_t kTxReady = 1U << 19U;

// Card status of the SD specification.
constexpr std::uint32_t kReadyForData = 1U << 8U;
constexpr std::uint32_t kStateMask = 0xfU << 9U;
constexpr std::uint32_t kTransferState = 4U << 9U;
constexpr std::uint32_t kReadErrors = 7U << 19U; // Card ECC, controller and general error.
/** @brief All error bits, except that a card may report an address out of range when an open
 * transfer ends with its last sector. */
constexpr std::uint32_t kWriteErrors = 0x7df98008U;
constexpr std::uint32_t kOutOfRange = 1U << 31U;

/** @brief Source and divider of the card clock. */
struct Clock final {
    std::uint32_t source, divider;
};
constexpr Clock kIdentifyClock{0U, 7U}; // 26 MHz crystal / 256.
/** @brief 320 MHz / 16, from the system PLL, which audio leaves alone. That is the divider in the
 * SDK's hal_sdio_host_types.h; its sys_hal.h says / 64. 20 MHz is the upper bound either way. */
constexpr Clock kDataClock{1U, 6U};

/** @brief CLK, CMD, D0, D1, D2 and D3. */
using Pads = std::array<int, 6>;
/** @brief The two pad groups of the SDK's soc/gpio_map.h. */
constexpr std::array<Pads, 2> kPadGroups{{{14, 15, 16, 17, 18, 19}, {2, 3, 4, 5, 10, 11}}};
constexpr std::array<gpio_dev_t, 6> kFunctions{GPIO_DEV_SDIO_HOST_CLK, GPIO_DEV_SDIO_HOST_CMD,
    GPIO_DEV_SDIO_HOST_DATA0, GPIO_DEV_SDIO_HOST_DATA1, GPIO_DEV_SDIO_HOST_DATA2,
    GPIO_DEV_SDIO_HOST_DATA3};

struct Card final {
    Pads pads{-1, -1, -1, -1, -1, -1};
    std::uint32_t address{}; // The relative card address in the upper half, as commands take it.
    bool four_lines{};
    bool block_addressing{}; // SDHC/SDXC address sectors; SDSC addresses bytes.
    bool active{};
};

Card card;

sdio_hw_t* const sdio = reinterpret_cast<sdio_hw_t*>(SOC_SDIO_REG_BASE);

[[nodiscard]] bool expired(const std::uint32_t start, const std::uint32_t limit) {
    return monotonic_milliseconds() - start >= limit;
}

/** @brief Polls a register until one of @p flags is set. Reads it once more after the limit, so
 * preemption alone never counts as a timeout.
 * @return the register's value, or 0 after @p limit. */
[[nodiscard]] std::uint32_t wait(const volatile std::uint32_t& source, const std::uint32_t flags,
    const std::uint32_t limit) {
    auto value = source;
    if ((value & flags) != 0U)
        return value;
    const auto start = monotonic_milliseconds();
    while (true) {
        const bool late = expired(start, limit);
        value = source;
        if ((value & flags) != 0U)
            return value;
        if (late)
            return 0U;
    }
}

/** @brief Clears end flags with their CRC results and confirms it: a flag that stayed set would
 * pass for the end of the next block. */
[[nodiscard]] bool clear(const std::uint32_t flags, const std::uint32_t crc) {
    const auto start = monotonic_milliseconds();
    while (true) {
        const bool late = expired(start, kRegisterMs);
        sdio->sd_cmd_rsp_int_sel.v = flags | crc;
        if ((sdio->sd_cmd_rsp_int_sel.v & flags) == 0U)
            return true;
        if (late)
            return false;
    }
}

/** @brief Sends one command and waits for its response. */
[[nodiscard]] bool command(const std::uint32_t index, const std::uint32_t argument,
    const std::uint32_t response = kResponse) {
    if (!clear(kCommandFlags, kCommandCrc))
        return false;
    sdio->cmd_argument = argument;
    sdio->sd_cmd_timer = kResponseClocks;
    sdio->sd_cmd_ctrl.v = index << 4U | response;
    sdio_host_ll_start_send_cmd(sdio);
    const std::uint32_t done =
        response == kNoResponse ? SDIO_HOST_F_CMD_NO_RSP_END_INT : SDIO_HOST_F_CMD_RSP_END_INT;
    const auto status = wait(
        sdio->sd_cmd_rsp_int_sel.v, done | SDIO_HOST_F_CMD_RSP_TIMEOUT_INT, kRegisterMs);
    return (status & done) != 0U &&
           ((response & kCheckCrc) == 0U || (status & SDIO_HOST_F_CMD_RSP_CRC_FAIL) == 0U);
}

[[nodiscard]] bool app_command(const std::uint32_t index, const std::uint32_t argument,
    const std::uint32_t response = kResponse) {
    return command(kAppCommand, card.address) && command(index, argument, response);
}

/** @brief The last short response, without its index and CRC. */
[[nodiscard]] std::uint32_t response() {
    return sdio->sd_rsp_agument_0;
}

/** @brief Waits until the card has left its busy and data states.
 * @return false on a timeout, or when the card reported one of @p errors on the way or may have,
 * in a damaged response. */
[[nodiscard]] bool settle(const std::uint32_t errors) {
    const auto start = monotonic_milliseconds();
    std::uint32_t seen = 0;
    bool answered = false;
    while (true) {
        const auto elapsed = monotonic_milliseconds() - start;
        if (command(kSendStatus, card.address)) {
            answered = true;
            const auto status = response();
            seen |= status & errors;
            if ((status & kReadyForData) != 0U && (status & kStateMask) == kTransferState)
                return seen == 0U;
        } else if ((sdio->sd_cmd_rsp_int_sel.v & SDIO_HOST_F_CMD_RSP_END_INT) != 0U) {
            // A response with a bad CRC. The card cleared its error bits when it sent them.
            answered = true;
            seen |= errors;
        }
        if (elapsed >= (answered ? kWriteMs : kSilentMs))
            return false;
        if (elapsed >= kSpinMs)
            (void)rtos_delay_milliseconds(1U);
    }
}

/** @brief Stops the data path and empties both FIFOs. The reset bits are active low. */
void reset_data() {
    sdio_host_ll_reset_sd_state(sdio);
    sdio->sd_data_ctrl.sd_data_en = 0U;
    sdio_host_ll_stop_send_data(sdio);
}

/** @brief Ends the transfer after a success as after a failure, so the next one starts afresh.
 * The FIFOs are reset first, otherwise the running clock would read one more block into them. */
[[nodiscard]] bool finish(const std::uint32_t errors) {
    reset_data();
    sdio_host_ll_set_clock_gate(sdio, 1U); // 1 keeps the clock running.
    const bool stopped = command(kStopTransmission, 0U) && (response() & errors) == 0U;
    sdio_host_ll_set_tx_fifo_clock_gate(sdio, 0U);
    sdio_host_ll_set_clock_gate(sdio, 0U);
    reset_data();
    return settle(errors) && stopped;
}

/** @brief Selects multi-block transfers; the SDK's own functions fix the bus width at build time. */
void configure_data() {
    sdio->sd_data_ctrl.sd_data_bus = card.four_lines ? 1U : 0U;
    sdio->sd_data_ctrl.sd_data_mul_blk = 1U;
    sdio->sd_data_ctrl.sd_data_blk = kSdSectorSize;
    sdio->sd_data_ctrl.sd_byte_sel = 1U; // The first byte on the wire is the lowest of a word.
}

[[nodiscard]] std::uint32_t address(const std::uint32_t sector) {
    return card.block_addressing ? sector : sector * kSdSectorSize;
}

[[nodiscard]] bool receive(
    const std::uint32_t sector, std::uint8_t* bytes, const std::size_t count) {
    reset_data();
    if (!clear(kDataFlags, kDataCrc))
        return false;
    sdio->sd_fifo_threshold.sd_state_reset = 1U;
    sdio->sd_fifo_threshold.rx_fifo_reset = 1U;
    configure_data();
    sdio_host_ll_start_receive_data(sdio);
    if (!command(kReadBlocks, address(sector)))
        return false;
    for (std::size_t block = 0; block < count; ++block) {
        const auto status =
            wait(sdio->sd_cmd_rsp_int_sel.v, SDIO_HOST_F_DATA_RECV_END_INT, kReadMs);
        // The FIFO holds little more than one block, so the next one cannot end before this one
        // is read, and clearing the flags here never loses its end.
        if ((status & kDataCrc) != SDIO_HOST_F_DATA_CRC_OK || !clear(kDataFlags, kDataCrc))
            return false;
        for (std::uint32_t done = 0; done < kSdSectorSize; done += sizeof(std::uint32_t)) {
            if (wait(sdio->sd_fifo_threshold.v, kRxReady, kRegisterMs) == 0U)
                return false;
            const std::uint32_t word = sdio->rx_fifo_dout;
            std::memcpy(bytes, &word, sizeof(word));
            bytes += sizeof(word);
        }
    }
    return true;
}

/** @brief Reads the card's verdict on the last block. The SDK repeats this read as often. */
[[nodiscard]] bool block_accepted() {
    for (int attempt = 0; attempt < 100; ++attempt)
        if (sdio_host_ll_get_wr_status(sdio) == kBlockAccepted)
            return true;
    return false;
}

[[nodiscard]] bool send(
    const std::uint32_t sector, const std::uint8_t* bytes, const std::size_t count) {
    reset_data();
    if (!clear(kDataFlags, kDataCrc) || !command(kWriteBlocks, address(sector)) ||
        (response() & (kWriteErrors | kOutOfRange)) != 0U)
        return false;
    sdio->sd_fifo_threshold.tx_fifo_reset = 1U;
    sdio->sd_fifo_threshold.sd_state_reset = 1U;
    configure_data();
    for (std::size_t block = 0; block < count; ++block) {
        for (std::uint32_t done = 0; done < kSdSectorSize; done += sizeof(std::uint32_t)) {
            if (wait(sdio->sd_fifo_threshold.v, kTxReady, kRegisterMs) == 0U)
                return false;
            std::uint32_t word = 0;
            std::memcpy(&word, bytes, sizeof(word));
            sdio_host_ll_write_fifo(sdio, word);
            bytes += sizeof(word);
        }
        if (block == 0U) {
            // Stops the clock while the FIFO is empty. Later blocks start once they are complete.
            sdio_host_ll_set_tx_fifo_clock_gate(sdio, 1U);
            sdio_host_ll_start_send_data(sdio);
        }
        if (wait(sdio->sd_cmd_rsp_int_sel.v, SDIO_HOST_F_DATA_WR_END_INT, kWriteMs) == 0U ||
            !block_accepted() || !clear(kDataFlags, kDataCrc))
            return false;
    }
    return true;
}

bool read_sectors(void*, const std::uint32_t sector, void* const buffer, const std::size_t count) {
    const bool received = receive(sector, static_cast<std::uint8_t*>(buffer), count);
    return finish(kReadErrors) && received;
}

bool write_sectors(
    void*, const std::uint32_t sector, const void* const buffer, const std::size_t count) {
    const bool sent = send(sector, static_cast<const std::uint8_t*>(buffer), count);
    return finish(kWriteErrors) && sent;
}

/** @brief Each write already waited for the end of its programming; this confirms it. */
bool sync_card(void*) {
    return settle(kWriteErrors);
}

void select_clock(const Clock& clock) {
    // The register holds other clocks too. The lock excludes the other AP core, but not the CP,
    // which writes the flash clock's fields there. The SDK's drivers have the same race.
    const auto saved = rtos_enter_critical();
    sys_hal_set_sdio_clk_sel(clock.source);
    sys_hal_set_sdio_clk_div(clock.divider);
    rtos_exit_critical(saved);
}

/** @brief Powers the controller and connects the assigned pads; D1 to D3 may be missing. */
[[nodiscard]] bool start() {
    select_clock(kIdentifyClock);
    (void)bk_pm_clock_ctrl(PM_CLK_ID_SDIO, PM_CLK_CTRL_PWR_UP);
    sdio_host_ll_reset_config_to_default(sdio);
    sdio_host_ll_write_blk_en(sdio, 1U);
    sdio_host_ll_set_fifo_send_cnt(sdio, kSdSectorSize / sizeof(std::uint32_t));
    // Polled with its interrupts enabled, as the SDK sets them. The cores never see them, because
    // the system controller's gate stays closed.
    sdio_host_ll_enable_all_mask(sdio);
    sdio_host_ll_set_tx_fifo_clock_gate(sdio, 0U);
    sdio->sd_data_timer = UINT32_MAX; // wait() limits the time.
    for (std::size_t index = 0; index < card.pads.size(); ++index) {
        const auto pad = card.pads[index];
        if (pad < 0)
            continue;
        const auto id = static_cast<gpio_id_t>(pad);
        // Pull-up and drive strength as in the SDK's driver. Mapping switches the pull off.
        if (!map_pin(pad, kFunctions[index]) || bk_gpio_pull_up(id) != BK_OK)
            return false;
        (void)bk_gpio_set_capacity(id, 3U);
    }
    sdio_host_ll_set_clock_gate(sdio, 1U);
    return true;
}

/** @brief Derives the sector count from the CSD, whose upper word comes first. */
[[nodiscard]] std::uint32_t csd_sectors() {
    const std::uint32_t top = sdio->sd_rsp_agument_0;
    const std::uint32_t high = sdio->sd_rsp_agument_1;
    const std::uint32_t low = sdio->sd_rsp_agument_2;
    if (top >> 30U == 1U) // CSD 2.0: C_SIZE in units of 512 KiB.
        return (((high & 0x3fU) << 16U | low >> 16U) + 1U) * 1024U;
    const std::uint32_t block_length = high >> 16U & 0x0fU;
    const std::uint32_t size = (high & 0x3ffU) << 2U | low >> 30U;
    const std::uint32_t multiplier = low >> 15U & 0x07U;
    const std::uint64_t bytes = static_cast<std::uint64_t>(size + 1U)
                                << (multiplier + 2U + block_length);
    return static_cast<std::uint32_t>(bytes / kSdSectorSize);
}

/** @brief Runs the SD-mode identification sequence; @p sectors receives the capacity. */
[[nodiscard]] SdCardResult identify(std::uint32_t& sectors) {
    (void)rtos_delay_milliseconds(10U); // At least 74 clocks before the first command.
    if (!command(kGoIdle, 0U, kNoResponse))
        return SdCardResult::failed;
    (void)rtos_delay_milliseconds(20U);

    // Version 1 cards do not answer. A damaged response must not make a newer card one of them.
    bool version_2 = false;
    for (int attempt = 0; attempt < kVersionAttempts && !version_2; ++attempt)
        version_2 = command(kSendIfCond, 0x1aaU);
    if (version_2 && (response() & 0xfffU) != 0x1aaU)
        return SdCardResult::no_card; // 2.7–3.6 V not accepted.

    const std::uint32_t request = 0x00ff8000U | (version_2 ? 1U << 30U : 0U);
    const auto start = monotonic_milliseconds();
    std::uint32_t ocr = 0;
    while (true) {
        const bool late = expired(start, kInitializeMs);
        if (app_command(kAppSendOpCond, request, kPlainResponse)) {
            ocr = response();
            if (ocr >> 31U != 0U)
                break;
        }
        if (late)
            return SdCardResult::no_card; // Also MMC.
        (void)rtos_delay_milliseconds(10U);
    }
    card.block_addressing = (ocr >> 30U & 1U) != 0U;

    if (!command(kAllSendCid, 0U, kLongResponse) || !command(kSendRelativeAddress, 0U))
        return SdCardResult::failed;
    card.address = response() & 0xffff0000U;
    if (!command(kSendCsd, card.address, kLongResponse))
        return SdCardResult::failed;
    // Neither the OCR nor the CSD is CRC-checked, so they must agree on the addressing.
    if (response() >> 30U != (card.block_addressing ? 1U : 0U))
        return SdCardResult::failed;
    sectors = csd_sectors();
    if (sectors == 0U || !command(kSelectCard, card.address) || !settle(0U) ||
        (card.four_lines && !app_command(kAppSetBusWidth, 2U)) ||
        (!card.block_addressing && !command(kSetBlockLength, kSdSectorSize)))
        return SdCardResult::failed;

    select_clock(kDataClock);
    sdio_host_ll_set_clock_gate(sdio, 0U); // From here on the FIFOs stop the clock.
    return settle(0U) ? SdCardResult::opened : SdCardResult::failed;
}

void release() {
    sdio_host_ll_reset_config_to_default(sdio);
    (void)bk_pm_clock_ctrl(PM_CLK_ID_SDIO, PM_CLK_CTRL_PWR_DOWN);
    for (const auto pad : card.pads)
        (void)release_pin(pad);
    card = {};
}

void close_card(void*) {
    release();
}

[[nodiscard]] bool route(const Pads& pads, const bool four_lines) {
    for (const auto& group : kPadGroups) {
        bool match = true;
        for (std::size_t index = 0; index < (four_lines ? 6U : 3U); ++index)
            match = match && pads[index] == group[index];
        if (match)
            return true;
    }
    return false;
}

} // namespace

SdCardResult open_sdio_card(const SdCardConfig& config, SectorDevice& device) {
    device = {};
    if (card.active)
        return SdCardResult::failed;
    const bool four_lines = config.d1 >= 0 && config.d2 >= 0 && config.d3 >= 0;
    const Pads pads{config.clock, config.command, config.d0, four_lines ? config.d1 : -1,
        four_lines ? config.d2 : -1, four_lines ? config.d3 : -1};
    if (!route(pads, four_lines)) {
        AddLog(LogLevel::error,
            "UFS: SDIO CLK, CMD, D0-D3 are GPIO14-19 in this order, or GPIO2, 3, 4, 5, 10, 11");
        return SdCardResult::invalid_pins;
    }
    card.active = true;
    card.pads = pads;
    card.four_lines = four_lines;
    std::uint32_t sectors = 0;
    const auto result = start() ? identify(sectors) : SdCardResult::failed;
    if (result != SdCardResult::opened) {
        release();
        return result;
    }
    device = SectorDevice{&card, sectors, read_sectors, write_sectors, sync_card, close_card};
    return SdCardResult::opened;
}

} // namespace newmota::platform::detail
