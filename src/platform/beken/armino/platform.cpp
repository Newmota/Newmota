/*
  platform.cpp - Armino AP platform implementation for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "newmota/platform/platform.h"
#include "newmota/platform/gpio_detail.h"
#include "newmota_features.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>

extern "C" {
#include <common/bk_typedef.h>
// Needs bk_typedef.h before it.
#include <components/shell_task.h>
#include <components/system.h>
#include <driver/aon_rtc.h>
#include <driver/mailbox_channel.h>
#include <driver/pwr_clk.h>
#include <os/os.h>
#include <os/mem.h>
#include <FreeRTOS.h>
#include <task.h>

void bk_delay_us(UINT32 us);

// Start and load end of the AP image in flash, from the SDK's linker script.
extern const std::uint8_t __vector_core0_table[];
extern const std::uint8_t s_rom_end[];
}

#ifndef NEWMOTA_TARGET_NAME
#error "NEWMOTA_TARGET_NAME is required"
#endif

#ifndef NEWMOTA_CHIP_NAME
#error "NEWMOTA_CHIP_NAME is required"
#endif

#ifndef NEWMOTA_SDK_VERSION
#error "NEWMOTA_SDK_VERSION is required"
#endif

#ifndef NEWMOTA_FRAMEWORK_VERSION
#error "NEWMOTA_FRAMEWORK_VERSION is required"
#endif

#ifndef NEWMOTA_BUILD_DATE
#error "NEWMOTA_BUILD_DATE is required"
#endif

#ifndef NEWMOTA_BUILD_TIME
#error "NEWMOTA_BUILD_TIME is required"
#endif

namespace newmota::platform {
namespace {

constexpr std::uint32_t kFastRestartMagic = 0x4e4d0000U;

/**
 * @brief Candidate warm-reset record in RAM that the startup code leaves alone.
 * One aligned word contains magic, inverse count and count, avoiding a torn pair.
 * Whether the bootloader and the CP image keep this RAM still needs qualification.
 */
__attribute__((section(".uninitialized.newmota_fast_restart"),
    used)) volatile std::uint32_t retained_fast_restart;

#if USE_BERRY_EXTENSIONS
constexpr std::uint32_t kRetainedMarkerMagic = 0x4e4d4d4bU;

/** @brief The Berry extension marker, in the same RAM and as unqualified as the record above; a
 * word that was not kept shows nothing, because its magic or the extension ID does not match. */
struct RetainedMarker final {
    std::uint32_t magic;
    std::uint32_t value;
};

__attribute__((
    section(".uninitialized.newmota_marker"), aligned(4))) volatile RetainedMarker retained_marker;
#endif

/** @brief Rejects uninitialized or damaged RAM before reusing its count. */
[[nodiscard]] bool valid_fast_restart_record(const std::uint32_t record) {
    const auto count = static_cast<std::uint8_t>(record);
    const auto inverse = static_cast<std::uint8_t>(record >> 8U);
    return (record & 0xffff0000U) == kFastRestartMagic &&
           inverse == static_cast<std::uint8_t>(~count);
}

/** @brief Replaces the complete retained record in one aligned write. */
void store_fast_restart_count(const std::uint8_t count) {
    retained_fast_restart = kFastRestartMagic |
                            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(~count)) << 8U) |
                            count;
}

/** @brief The reason both images recorded for the last reset; the AP's own one wins. The
 * watchdogs run on the CP, so only its record names them. */
[[nodiscard]] std::uint32_t reset_source() {
    const std::uint32_t application = FIXED_ADDR_AP_RESET_REASON;
    return application != RESET_SOURCE_POWERON
               ? application
               : static_cast<std::uint32_t>(FIXED_ADDR_CP_RESET_REASON);
}

/** @brief Console bytes from the CP image, which cp/cp_main.c sends inside mailbox messages.
 * The mailbox interrupt fills this single-producer, single-consumer ring and drops bytes when it
 * is full. */
class ConsoleInput final {
  public:
    void open() {
        (void)mb_chnl_open(MB_CHNL_AT, this);
        (void)mb_chnl_ctrl(MB_CHNL_AT, MB_CHNL_SET_RX_ISR, reinterpret_cast<void*>(receive));
    }

    [[nodiscard]] bool pop(char& character) {
        const auto tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) {
            return false;
        }
        character = bytes_[tail % kCapacity];
        tail_.store(tail + 1U, std::memory_order_release);
        return true;
    }

  private:
    // Holds one complete console line while the main loop is busy.
    static constexpr std::uint32_t kCapacity = 1024U;
    static_assert((kCapacity & (kCapacity - 1U)) == 0U);

    static void receive(void* const context, mb_chnl_cmd_t* const message) {
        auto& input = *static_cast<ConsoleInput*>(context);
        const auto* const bytes =
            reinterpret_cast<const char*>(message) + offsetof(mb_chnl_cmd_t, param1);
        auto head = input.head_.load(std::memory_order_relaxed);
        const auto tail = input.tail_.load(std::memory_order_acquire);
        const std::uint32_t size = message->hdr.cmd;
        for (std::uint32_t index = 0U; index < size && head - tail < kCapacity; ++index) {
            input.bytes_[head++ % kCapacity] = bytes[index];
        }
        input.head_.store(head, std::memory_order_release);
    }

    std::array<char, kCapacity> bytes_{};
    std::atomic<std::uint32_t> head_{};
    std::atomic<std::uint32_t> tail_{};
};

ConsoleInput console_input;
bool console_released{};

/** @brief Sends text through the SDK's log channel to the CP image, which owns the UART. */
bool write_raw(std::string_view text) {
    if (console_released) {
        return true;
    }
    // The channel copies each piece into its own block, on the heap above 136 bytes.
    constexpr std::size_t kMaximumPiece = 512U;
    while (!text.empty()) {
        const auto piece = text.substr(0U, kMaximumPiece);
        if (shell_log_raw_data(
                reinterpret_cast<const u8*>(piece.data()), static_cast<u16>(piece.size())) == 0) {
            return false;
        }
        text.remove_prefix(piece.size());
    }
    return true;
}

constexpr PlatformInfo kInformation{
    NEWMOTA_TARGET_NAME,
    NEWMOTA_CHIP_NAME,
    "bk_avdk_smp",
    NEWMOTA_SDK_VERSION,
    NEWMOTA_FRAMEWORK_VERSION,
    NEWMOTA_BUILD_DATE " " NEWMOTA_BUILD_TIME,
};

} // namespace

/** @brief Returns immutable identity for the active Armino environment. */
const PlatformInfo& info() {
    return kInformation;
}

/** @brief Reports nothing: the AP image has no call for the flash identity. */
HardwareInfo hardware_info() {
    return {};
}

/** @brief Allocates in PSRAM only: every BK7258 has it, and entry.cpp keeps it powered. */
void* allocate_large(const std::size_t bytes) {
    return psram_malloc(bytes);
}

void free_large(void* const data) {
    os_free(data); // Finds the heap by the address.
}

/** @brief Collects the running AP image, heap and stack measurements. */
MemoryInfo memory_info() {
    MemoryInfo memory{};
    memory.heap_free_bytes = static_cast<std::uint32_t>(rtos_get_free_heap_size());
    memory.heap_available = true;

    memory.psram_total_bytes = static_cast<std::uint32_t>(xPortGetPsramTotalHeapSize());
    memory.psram_free_bytes = static_cast<std::uint32_t>(xPortGetPsramFreeHeapSize());
    memory.psram_available = true;

    memory.stack_low_watermark_bytes =
        static_cast<std::uint32_t>(uxTaskGetStackHighWaterMark(nullptr)) *
        static_cast<std::uint32_t>(sizeof(StackType_t));
    memory.stack_available = true;

    memory.program_size_bytes = static_cast<std::uint32_t>(s_rom_end - __vector_core0_table);
    memory.program_capacity_bytes = NEWMOTA_APPLICATION_IMAGE_LIMIT;
    memory.program_available = true;

    memory.declared_flash_size_bytes = NEWMOTA_FLASH_BYTES;
    memory.declared_flash_available = true;
    return memory;
}

/** @brief Returns the RTOS millisecond count; the SDK ticks once per millisecond. */
std::uint32_t monotonic_milliseconds() {
    return rtos_get_time();
}

std::uint32_t monotonic_microseconds() {
    return static_cast<std::uint32_t>(bk_aon_rtc_get_us());
}

bool reset_was_power_on() {
    return restart_reason() == RestartReason::power_on;
}

/** @brief Groups the SDK's reset sources (components/system.h) into the reported reasons. */
RestartReason restart_reason() {
    const auto source = reset_source();
    switch (source) {
    case RESET_SOURCE_POWERON:
        return RestartReason::power_on;
    case RESET_SOURCE_REBOOT:
    case RESET_SOURCE_OTA_REBOOT:
        return RestartReason::software;
    case RESET_SOURCE_WATCHDOG:
    case RESET_SOURCE_NMI_WDT:
        return RestartReason::watchdog;
    case RESET_SOURCE_DEEPPS_GPIO:
    case RESET_SOURCE_DEEPPS_RTC:
    case RESET_SOURCE_DEEPPS_USB:
    case RESET_SOURCE_DEEPPS_TOUCH:
    case RESET_SOURCE_SUPER_DEEP:
    case RESET_SOURCE_FORCE_DEEPSLEEP:
        return RestartReason::deep_sleep;
    default:
        break;
    }
    // Between the named sources lie only crashes, assertions and CPU faults.
    return source < RESET_SOURCE_FORCE_DEEPSLEEP ? RestartReason::panic : RestartReason::unknown;
}

/**
 * @brief Counts candidate warm resets without enabling unqualified boot protection.
 * Only software, watchdog and panic resets continue a valid record. The count remains diagnostic
 * until RAM retention through the bootloader has been qualified; availability stays false.
 */
FastRestartInfo begin_fast_restart_tracking() {
    const auto reason = restart_reason();
    const bool warm_reset = reason == RestartReason::software ||
                            reason == RestartReason::watchdog || reason == RestartReason::panic;
    const std::uint32_t record = retained_fast_restart;
    std::uint8_t count = 1U;
    if (warm_reset && valid_fast_restart_record(record)) {
        const auto previous = static_cast<std::uint8_t>(record);
        count = previous == UINT8_MAX ? UINT8_MAX : static_cast<std::uint8_t>(previous + 1U);
    }
    store_fast_restart_count(count);
    return {count, false};
}

/** @brief Clears the candidate count after the shared stable window. */
void mark_boot_stable() {
    store_fast_restart_count(0U);
}

#if USE_BERRY_EXTENSIONS
/** @brief Reads and clears the marker; a word without its magic is none. */
std::uint32_t take_retained_marker() {
    const std::uint32_t value =
        retained_marker.magic == kRetainedMarkerMagic ? retained_marker.value : 0U;
    retained_marker.value = 0U;
    retained_marker.magic = kRetainedMarkerMagic;
    return value;
}

void set_retained_marker(const std::uint32_t value) {
    retained_marker.value = value;
}
#else
std::uint32_t take_retained_marker() {
    return 0U;
}

void set_retained_marker(std::uint32_t) {}
#endif

/** @brief Uses the SDK's busy wait, which reads a free-running hardware timer. */
void delay_microseconds(const std::uint32_t duration) {
    bk_delay_us(duration);
}

void sleep_for_milliseconds(const std::uint32_t duration) {
    (void)rtos_delay_milliseconds(duration);
}

/** @brief Provides the platform execution-yield opportunity. */
void yield_execution() {
    taskYIELD();
}

/**
 * @brief Starts to receive console bytes; the SDK opens the log channel for the output at startup.
 *
 * The CP image owns UART0 and its interrupts, and the two images must not drive one UART
 * together. It sends what it receives unchanged; it has no command line and no echo of its own.
 */
void initialize_console() {
    console_input.open();
}

/** @brief Stops console input and output; GPIO setup then takes the UART0 pads from the CP. */
bool release_console() {
    if (console_released) {
        return false;
    }
    console_released = true;
    detail::release_console_pins();
    return true;
}

const char* console_status() {
    return console_released ? "UART0 console off, the template uses its pins"
                            : "Using UART0 console through the CP image";
}

/** @brief Returns the rate of the CP image's log UART. */
std::uint32_t console_baudrate() {
    return console_released ? 0U : 115200U; // CONFIG_UART_PRINT_BAUD_RATE of the stock CP image
}

void write_log(const std::string_view message) {
    (void)write_raw(message);
    (void)write_raw("\r\n");
}

bool read_console_character(char& character) {
    return !console_released && console_input.pop(character);
}

bool write_console(const std::string_view text) {
    return write_raw(text);
}

/** @brief Reports unavailable: the chip has one application slot and no recovery image. */
BootPartitionSwitchResult prepare_boot_partition_toggle(AlternateImage) {
    return BootPartitionSwitchResult::unavailable;
}

/** @brief Reports unavailable: the calibration regions belong to the SDK's CP image. */
RadioCalibrationResetResult erase_radio_calibration() {
    return RadioCalibrationResetResult::unavailable;
}

/** @brief Asks the CP to reset the chip and does not return. */
[[noreturn]] void restart() {
    bk_reboot();
    while (true) {}
}

} // namespace newmota::platform
