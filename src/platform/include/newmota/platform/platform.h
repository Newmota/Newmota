/*
  platform.h - portable platform interface for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <cstdint>
#include <new>
#include <string_view>

namespace newmota::platform {

enum class BootPartitionSwitchResult : std::uint8_t {
    prepared,
    unavailable,
    failed,
};

/** @brief Which recovery image an alternate-image switch may enter. */
enum class AlternateImage : std::uint8_t {
    /** Only the paired Newmota recovery image; required for automatic update handoff. */
    paired,
    /** Also a verified foreign recovery image the operator chose, such as Tasmota Safeboot. */
    any_recovery,
};

enum class RadioCalibrationResetResult : std::uint8_t {
    erased,
    unavailable,
    failed,
};

/**
 * @brief Native memory snapshot; every quantity is expressed in bytes.
 *
 * Availability flags gate fields that cannot be measured for the active image
 * or hardware. A zero measurement is still valid when its flag is true.
 */
struct MemoryInfo final {
    std::uint32_t program_size_bytes{};
    std::uint32_t program_capacity_bytes{};
    /** @brief Flash size of the build's layout, as Tasmota's ProgramFlashSize. */
    std::uint32_t declared_flash_size_bytes{};
    /** @brief Chip flash size where the platform detects it, else the declared size. */
    std::uint32_t flash_size_bytes{};
    std::uint32_t heap_free_bytes{};
    std::uint32_t stack_low_watermark_bytes{};
    std::uint32_t psram_total_bytes{};
    std::uint32_t psram_free_bytes{};
    bool program_available{};
    bool declared_flash_available{};
    bool flash_available{};
    bool heap_available{};
    bool stack_available{};
    bool psram_available{};
};

struct FastRestartInfo final {
    std::uint8_t count{};
    bool available{};
};

/** @brief Why the device last started, as far as the platform can tell. */
enum class RestartReason : std::uint8_t {
    unknown,
    power_on,
    software,
    watchdog,
    panic,
    brownout,
    deep_sleep,
    external,
};

/** @brief Returns the reported name of a reason, or nullptr when it is unknown. */
[[nodiscard]] constexpr const char* restart_reason_name(const RestartReason reason) {
    switch (reason) {
    case RestartReason::power_on:
        return "Power On";
    case RestartReason::software:
        return "Software";
    case RestartReason::watchdog:
        return "Watchdog";
    case RestartReason::panic:
        return "Panic";
    case RestartReason::brownout:
        return "Brownout";
    case RestartReason::deep_sleep:
        return "Deep Sleep";
    case RestartReason::external:
        return "External";
    case RestartReason::unknown:
        break;
    }
    return nullptr;
}

struct HardwareInfo final {
    std::uint32_t cpu_frequency_mhz{};
    std::uint32_t flash_chip_id{};
    std::uint32_t flash_frequency_mhz{};
    const char* flash_mode{};
};

class PlatformInfo final {
  public:
    /**
     * @brief Constructs immutable platform identity from static strings.
     */
    constexpr PlatformInfo(const char* target, const char* chip, const char* sdk_name,
        const char* sdk_version, const char* framework_version, const char* build_datetime)
        : target_(target), chip_(chip), sdk_name_(sdk_name), sdk_version_(sdk_version),
          framework_version_(framework_version), build_datetime_(build_datetime) {}

    /** @brief Returns the selected environment name. */
    [[nodiscard]] constexpr const char* target() const { return target_; }

    /** @brief Returns the native SDK chip target. */
    [[nodiscard]] constexpr const char* chip() const { return chip_; }

    /** @brief Returns the platform SDK name. */
    [[nodiscard]] constexpr const char* sdk_name() const { return sdk_name_; }

    /** @brief Returns the platform SDK version. */
    [[nodiscard]] constexpr const char* sdk_version() const { return sdk_version_; }

    /** @brief Returns the Newmota firmware version. */
    [[nodiscard]] constexpr const char* framework_version() const { return framework_version_; }

    /** @brief Returns the build date and time in YYYY.MM.DD HH:MM:SS form. */
    [[nodiscard]] constexpr const char* build_datetime() const { return build_datetime_; }

  private:
    const char* target_;
    const char* chip_;
    const char* sdk_name_;
    const char* sdk_version_;
    const char* framework_version_;
    const char* build_datetime_;
};

/** @brief Returns immutable identity for the running target. */
[[nodiscard]] const PlatformInfo& info();
/** @brief Collects the memory measurements supported by the platform. */
[[nodiscard]] MemoryInfo memory_info();
/** @brief Allocates a large working buffer in PSRAM when the target has it, else in internal
 * RAM, as Tasmota's special_malloc(). Not for DMA or ISR access. Release it with free_large().
 * @return Null when neither memory can hold @p bytes.
 */
[[nodiscard]] void* allocate_large(std::size_t bytes);
/** @brief Releases a buffer from allocate_large(); null is ignored. */
void free_large(void* data);

/** @brief Value-constructs a T in allocate_large() memory (PSRAM first), with the same limits.
 * @return Null when memory is short. Release it with delete_large() or DeleteLarge.
 */
template <typename T> [[nodiscard]] T* new_large() {
    auto* const memory = allocate_large(sizeof(T));
    return memory ? new (memory) T() : nullptr;
}

/** @brief Destroys and frees an object from new_large() or a buffer from allocate_large();
 * null is ignored.
 */
template <typename T> void delete_large(T* object) {
    if (!object)
        return;
    object->~T();
    free_large(object);
}

/** @brief std::unique_ptr deleter for new_large() objects and allocate_large() buffers. */
struct DeleteLarge {
    template <typename T> void operator()(T* object) const { delete_large(object); }
};

/**
 * @brief Collects clock and flash identity; zero or null marks what the platform cannot report.
 * Reads the flash chip, so it serves on-demand status rather than frequent snapshots.
 */
[[nodiscard]] HardwareInfo hardware_info();
/** @brief Whether the chip offers this CPU clock; only the ESP-IDF adapter provides it. */
[[nodiscard]] bool cpu_frequency_available(std::uint32_t mhz);
/**
 * @brief Changes the CPU clock until the next restart; only the ESP-IDF adapter provides it.
 *
 * A clock the chip does not offer changes nothing. The chip's own radio stops during a change and
 * starts again, which ends the station connection and restarts a SoftAP.
 * @return true if the radio was restarted.
 */
bool set_cpu_frequency(std::uint32_t mhz);
/** @brief Returns a wrapping monotonic millisecond counter. */
[[nodiscard]] std::uint32_t monotonic_milliseconds();
/**
 * @brief Returns a wrapping monotonic microsecond counter for short intervals.
 * AmebaD and BK7258 count at 32 kHz, so one step is about 31 us there.
 */
[[nodiscard]] std::uint32_t monotonic_microseconds();
/** @brief Reports whether startup followed a power-on-equivalent reset. */
[[nodiscard]] bool reset_was_power_on();
/** @brief Reports why the device last started, for diagnostics. */
[[nodiscard]] RestartReason restart_reason();
/**
 * @brief Increments and returns retained consecutive fast-restart state.
 * @return The counter and whether the platform provides qualified retention.
 */
[[nodiscard]] FastRestartInfo begin_fast_restart_tracking();
/** @brief Clears retained fast-restart state after a stable boot window. */
void mark_boot_stable();
/**
 * @brief Returns the word set_retained_marker() left before this start, then clears it; the caller
 * reads restart_reason() to know whether the word is worth showing.
 * @return 0 when no word was kept, and always where the platform keeps none.
 */
[[nodiscard]] std::uint32_t take_retained_marker();
/**
 * @brief Keeps @p value in RAM that a panic or watchdog reset leaves intact; never in flash.
 * One word store, cheap enough around every Berry driver call; nothing where the platform keeps no
 * such word.
 */
void set_retained_marker(std::uint32_t value);
/** @brief Suspends cooperatively for at least @p duration milliseconds. */
void sleep_for_milliseconds(std::uint32_t duration);
/** @brief Busy waits for a bounded peripheral timing interval. */
void delay_microseconds(std::uint32_t duration);
/** @brief Yields to ready equal-priority RTOS tasks, or sleeps 1 ms on Pico. */
void yield_execution();
/** @brief Selects and initializes the runtime console backend. */
void initialize_console();
/**
 * @brief Stops the console so a configuration can use its pins; it stays off until restart.
 * @return true when an active console was stopped by this call.
 */
bool release_console();
/** @brief Describes the active runtime console backend. */
[[nodiscard]] const char* console_status();
/**
 * @brief Returns the active UART console baud rate, or zero for USB/unknown.
 */
[[nodiscard]] std::uint32_t console_baudrate();
/** @brief Writes one already-formatted log message. */
void write_log(std::string_view message);
/** @brief Reads one console character without blocking. */
[[nodiscard]] bool read_console_character(char& character);
/** @brief Writes response text to the active console. */
[[nodiscard]] bool write_console(std::string_view text);
/** @brief Prepares the alternate application partition for the next boot. */
[[nodiscard]] BootPartitionSwitchResult prepare_boot_partition_toggle(AlternateImage image);
/** @brief Erases persisted radio calibration for regeneration on next boot. */
[[nodiscard]] RadioCalibrationResetResult erase_radio_calibration();
/** @brief Restarts the platform and does not return. */
[[noreturn]] void restart();

} // namespace newmota::platform
