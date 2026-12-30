/*
  critical_settings.cpp - host tests for the common critical-settings route

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "core/storage/record_file.h"
#include "core/storage/record_slots.h"
#include "fake_filesystem.h"
#include "newmota/log.h"
#include "newmota/platform/critical_settings.h"
#include "services/settings/settings.h"
#include "support/crc32.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <string_view>

namespace {

/** @brief Makes the next nothrow allocations fail, as a full heap would. */
bool fail_allocation = false;

} // namespace

// The settings workspace comes from nothrow new; these replacements let a test refuse it.
void* operator new(const std::size_t size) {
    void* const memory = std::malloc(size == 0U ? 1U : size);
    if (memory == nullptr)
        std::abort();
    return memory;
}

void* operator new(const std::size_t size, const std::nothrow_t&) noexcept {
    return fail_allocation ? nullptr : std::malloc(size == 0U ? 1U : size);
}

void operator delete(void* const memory) noexcept {
    std::free(memory);
}

void operator delete(void* const memory, std::size_t) noexcept {
    std::free(memory);
}

namespace {

constexpr std::size_t kHeaderSize = 20U;
constexpr std::uint16_t kWifiTag = 2U;

using newmota::test_support::fake_filesystem;
using newmota::test_support::FakeSlot;

std::array<std::uint8_t, newmota::platform::kCriticalSettingsCapacity> critical_record{};
std::size_t critical_size = 0U;
bool critical_present = false;
bool critical_replace_failure = false;
bool critical_read_mismatch = false;

void clear_state() {
    fake_filesystem().reset("/.newmota/settings.a", "/.newmota/settings.b");
    critical_record = {};
    critical_size = 0U;
    critical_present = false;
    critical_replace_failure = false;
    critical_read_mismatch = false;
}

[[nodiscard]] std::uint16_t read_u16(const std::uint8_t* const source) {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(source[0]) | static_cast<std::uint16_t>(source[1]) << 8U);
}

[[nodiscard]] bool has_tag(const FakeSlot& file, const std::uint16_t wanted) {
    std::size_t position = kHeaderSize;
    while (position + 4U <= file.size) {
        const auto tag = read_u16(file.bytes.data() + position);
        const auto size = read_u16(file.bytes.data() + position + 2U);
        position += 4U;
        if (size > file.size - position)
            return false;
        if (tag == wanted)
            return true;
        position += size;
    }
    return false;
}

void write_u16(std::uint8_t* const target, const std::uint16_t value) {
    target[0] = static_cast<std::uint8_t>(value);
    target[1] = static_cast<std::uint8_t>(value >> 8U);
}

/** @brief Returns the generation stored in a slot's header, or 0 for an empty slot. */
[[nodiscard]] std::uint32_t generation_of(const FakeSlot& file) {
    if (!file.present || file.size < kHeaderSize)
        return 0U;
    std::uint32_t value = 0U;
    for (unsigned byte = 0U; byte < 4U; ++byte)
        value |= static_cast<std::uint32_t>(file.bytes[8U + byte]) << (8U * byte);
    return value;
}

/** @brief Returns the slot holding the newest saved record and empties the other one. */
FakeSlot& only_newest() {
    auto& files = fake_filesystem().slots;
    const std::size_t newest =
        !files[0].present || (files[1].present && newmota::newer_generation(generation_of(files[1]),
                                                      generation_of(files[0])))
            ? 1U
            : 0U;
    files[1U - newest] = {};
    return files[newest];
}

/** @brief Seals a deliberately edited settings fixture as a structurally intact record. */
void seal_file(FakeSlot& file) {
    write_u16(file.bytes.data() + 12U, static_cast<std::uint16_t>(file.size - kHeaderSize));
    auto crc = newmota::support::crc32_update(
        newmota::support::kCrc32InitialState, file.bytes.data(), 16U);
    crc = newmota::support::crc32_update(
        crc, file.bytes.data() + kHeaderSize, file.size - kHeaderSize);
    crc = newmota::support::crc32_finalize(crc);
    for (unsigned byte = 0U; byte < 4U; ++byte)
        file.bytes[16U + byte] = static_cast<std::uint8_t>(crc >> (8U * byte));
}

/** @brief Reports whether both settings slots and the critical record still hold @p slots and
 * @p critical. */
[[nodiscard]] bool stores_unchanged(const std::array<FakeSlot, 2>& slots,
    const std::array<std::uint8_t, newmota::platform::kCriticalSettingsCapacity>& critical,
    const std::size_t critical_bytes) {
    const auto& files = fake_filesystem().slots;
    for (std::size_t index = 0U; index < slots.size(); ++index) {
        if (files[index].present != slots[index].present ||
            files[index].size != slots[index].size ||
            std::memcmp(files[index].bytes.data(), slots[index].bytes.data(), slots[index].size) !=
                0)
            return false;
    }
    return critical_size == critical_bytes &&
           std::memcmp(critical_record.data(), critical.data(), critical_bytes) == 0;
}

/** @brief Appends a record with a tag no image writes and seals the file again. */
void append_unknown_record(FakeSlot& file) {
    write_u16(file.bytes.data() + file.size, 0x7FFFU);
    write_u16(file.bytes.data() + file.size + 2U, 1U);
    file.bytes[file.size + 4U] = 0U;
    file.size += 5U;
    seal_file(file);
}

void expect(const bool condition, const char* const message, int& failures) {
    if (!condition) {
        std::fprintf(stderr, "critical-settings: %s\n", message);
        ++failures;
    }
}

} // namespace

namespace newmota {
/** @brief Discards application diagnostics in the persistence safety harness. */
void AddLog(LogLevel, const char*, ...) {}
} // namespace newmota

namespace newmota::platform {

CriticalSettingsResult read_critical_settings(
    void* const data, const std::size_t capacity, std::size_t& size) {
    size = 0U;
    if (!critical_present)
        return CriticalSettingsResult::not_found;
    if (data == nullptr || critical_size > capacity) {
        return CriticalSettingsResult::failed;
    }
    std::memcpy(data, critical_record.data(), critical_size);
    if (critical_read_mismatch && critical_size != 0U) {
        static_cast<std::uint8_t*>(data)[critical_size - 1U] ^= 0x01U;
    }
    size = critical_size;
    return CriticalSettingsResult::succeeded;
}

CriticalSettingsResult replace_critical_settings(const void* const data, const std::size_t size) {
    if (critical_replace_failure || data == nullptr || size == 0U ||
        size > critical_record.size()) {
        return CriticalSettingsResult::failed;
    }
    std::memcpy(critical_record.data(), data, size);
    critical_size = size;
    critical_present = true;
    return CriticalSettingsResult::succeeded;
}

CriticalSettingsResult remove_critical_settings() {
    if (!critical_present)
        return CriticalSettingsResult::not_found;
    critical_record = {};
    critical_size = 0U;
    critical_present = false;
    return CriticalSettingsResult::succeeded;
}

} // namespace newmota::platform

int main() {
    using namespace newmota;
    int failures = 0;

    clear_state();
    Settings settings;
    expect(settings.load() == SettingsLoadResult::defaults, "empty stores use defaults", failures);
    expect(settings.set_ssid(0U, "primary") == SettingsUpdateResult::saved &&
               settings.set_password(0U, "primary-secret") == SettingsUpdateResult::saved &&
               settings.set_ssid(1U, "fallback") == SettingsUpdateResult::saved &&
               settings.set_password(1U, "fallback-secret") == SettingsUpdateResult::saved,
        "both Wi-Fi slots commit through the critical store", failures);
    expect(settings.set_preferred_wifi_slot(1U) == SettingsUpdateResult::saved &&
               settings.preferred_wifi_slot() == 1U,
        "preferred Wi-Fi slot commits through the critical store", failures);
    expect(critical_present && critical_size != 0U, "critical record exists", failures);
    expect(settings.set_option(1U, 1U) == SettingsUpdateResult::saved &&
               !has_tag(only_newest(), kWifiTag),
        "ordinary file excludes critical Wi-Fi fields", failures);

    fake_filesystem().available = false;
    Settings after_update;
    expect(
        after_update.load() == SettingsLoadResult::unavailable &&
            after_update.ssid(0U) == "primary" && after_update.password(0U) == "primary-secret" &&
            after_update.ssid(1U) == "fallback" && after_update.password(1U) == "fallback-secret" &&
            after_update.preferred_wifi_slot() == 1U,
        "critical credentials load while LittleFS is unavailable", failures);

    critical_replace_failure = true;
    expect(after_update.set_ssid(0U, "rejected") == SettingsUpdateResult::failed &&
               after_update.ssid(0U) == "primary",
        "failed replacement leaves live credentials unchanged", failures);
    critical_replace_failure = false;
    critical_read_mismatch = true;
    expect(after_update.set_ssid(0U, "unverified") == SettingsUpdateResult::failed &&
               after_update.ssid(0U) == "primary",
        "failed readback leaves live credentials unchanged", failures);

    clear_state();
    Settings corrupt_source;
    (void)corrupt_source.load();
    expect(corrupt_source.set_ssid(0U, "known") == SettingsUpdateResult::saved,
        "corruption fixture is written", failures);
    critical_record[critical_size - 1U] ^= 0x80U;
    Settings corrupt;
    expect(corrupt.load() == SettingsLoadResult::corrupt && corrupt.ssid(0U).empty() &&
               corrupt.read_only(),
        "corrupt critical record fails closed", failures);

    clear_state();
    Settings reset;
    (void)reset.load();
    (void)reset.set_ssid(0U, "keep-me");
    (void)reset.set_password(0U, "keep-secret");
    (void)reset.set_preferred_wifi_slot(1U);
    (void)reset.set_option(1U, 1U);
    expect(reset.reset_to_defaults(true, false) == SettingsUpdateResult::saved &&
               reset.ssid(0U) == "keep-me" && reset.preferred_wifi_slot() == 1U && critical_present,
        "preserving reset rewrites critical Wi-Fi settings", failures);
    expect(reset.reset_to_defaults(false, false) == SettingsUpdateResult::saved &&
               reset.ssid(0U).empty() && reset.preferred_wifi_slot() == 0U && !critical_present,
        "discarding reset removes only the owned critical record", failures);
    const std::string default_state_text{reset.state_text(0U)};
    (void)reset.set_state_text(0U, "AUS");
    (void)reset.set_global_temperature_source(3U);
    expect(reset.reset_to_defaults(true, false) == SettingsUpdateResult::saved &&
               reset.state_text(0U) == default_state_text &&
               reset.global_temperature_source() == 0U,
        "a reset restores the state texts and GlobalTemp2 like Tasmota", failures);

    expect(reset.wifi_config() == WifiConfigMode::retry &&
               reset.set_wifi_config(WifiConfigMode::manager_reset) == SettingsUpdateResult::saved,
        "WifiConfig defaults to retry and commits", failures);
    Settings wifi_config;
    expect(wifi_config.load() == SettingsLoadResult::loaded &&
               wifi_config.wifi_config() == WifiConfigMode::manager_reset &&
               wifi_config.reset_to_defaults(true, false) == SettingsUpdateResult::saved &&
               wifi_config.wifi_config() == WifiConfigMode::retry,
        "WifiConfig survives a reload and a reset restores its default", failures);

    clear_state();
    Settings unknown_source;
    (void)unknown_source.load();
    expect(unknown_source.set_ssid(0U, "known") == SettingsUpdateResult::saved &&
               unknown_source.set_time_format(2U) == SettingsUpdateResult::saved,
        "unknown-tag fixtures are written", failures);
    append_unknown_record(only_newest());
    const auto unknown_slots = fake_filesystem().slots;
    Settings unknown_tag;
    expect(unknown_tag.load() == SettingsLoadResult::corrupt && unknown_tag.read_only() &&
               unknown_tag.time_format() == 0U &&
               unknown_tag.set_time_format(3U) == SettingsUpdateResult::failed &&
               stores_unchanged(unknown_slots, critical_record, critical_size),
        "a settings record with an unknown tag is invalid and locks writes", failures);
    expect(unknown_tag.reset_to_defaults(true, false) == SettingsUpdateResult::saved &&
               !unknown_tag.read_only() && unknown_tag.ssid(0U) == "known",
        "an explicit reset still replaces a record with an unknown tag", failures);
    write_u16(critical_record.data() + critical_size, 0x7FFFU);
    write_u16(critical_record.data() + critical_size + 2U, 1U);
    critical_record[critical_size + 4U] = 0U;
    critical_size += 5U;
    write_u16(
        critical_record.data() + 12U, static_cast<std::uint16_t>(critical_size - kHeaderSize));
    {
        auto crc = support::crc32_update(support::kCrc32InitialState, critical_record.data(), 16U);
        crc = support::crc32_update(
            crc, critical_record.data() + kHeaderSize, critical_size - kHeaderSize);
        crc = support::crc32_finalize(crc);
        for (unsigned byte = 0U; byte < 4U; ++byte)
            critical_record[16U + byte] = static_cast<std::uint8_t>(crc >> (8U * byte));
    }
    Settings unknown_critical;
    expect(unknown_critical.load() == SettingsLoadResult::corrupt &&
               unknown_critical.ssid(0U).empty() && unknown_critical.read_only() &&
               unknown_critical.set_ssid(0U, "other") == SettingsUpdateResult::failed,
        "a critical record with an unknown tag is invalid and locks credential writes", failures);

    clear_state();
    Settings no_memory_command;
    (void)no_memory_command.load();
    expect(no_memory_command.set_ssid(0U, "kept") == SettingsUpdateResult::saved &&
               no_memory_command.set_time_format(2U) == SettingsUpdateResult::saved,
        "allocation-failure fixture is written", failures);
    const auto command_slots = fake_filesystem().slots;
    const auto command_critical = critical_record;
    const auto command_critical_size = critical_size;
    const auto command_generation = no_memory_command.generation();
    fail_allocation = true;
    Settings::Transaction refused;
    expect(no_memory_command.set_time_format(3U) == SettingsUpdateResult::failed &&
               no_memory_command.set_ssid(0U, "refused") == SettingsUpdateResult::failed &&
               no_memory_command.begin_hardware_configuration(refused) == nullptr &&
               no_memory_command.commit_hardware_configuration(refused) ==
                   SettingsUpdateResult::failed &&
               no_memory_command.reset_to_defaults(false, true) == SettingsUpdateResult::failed,
        "updates fail plainly without memory for their workspace", failures);
    fail_allocation = false;
    expect(no_memory_command.time_format() == 2U && no_memory_command.ssid(0U) == "kept" &&
               no_memory_command.generation() == command_generation &&
               !no_memory_command.read_only() &&
               stores_unchanged(command_slots, command_critical, command_critical_size),
        "a refused update leaves live settings and both stores untouched", failures);
    expect(no_memory_command.set_time_format(3U) == SettingsUpdateResult::saved,
        "the next update with memory saves", failures);

    const auto boot_slots = fake_filesystem().slots;
    const auto boot_critical = critical_record;
    const auto boot_critical_size = critical_size;
    fail_allocation = true;
    Settings no_memory_boot;
    const auto boot_result = no_memory_boot.load();
    fail_allocation = false;
    expect(boot_result == SettingsLoadResult::no_memory && no_memory_boot.read_only() &&
               no_memory_boot.time_format() == 0U && no_memory_boot.generation() == 0U &&
               no_memory_boot.ssid(0U) == "kept",
        "a boot without workspace memory runs defaults with the critical credentials", failures);
    expect(no_memory_boot.set_time_format(1U) == SettingsUpdateResult::failed &&
               no_memory_boot.set_ssid(0U, "other") == SettingsUpdateResult::failed &&
               no_memory_boot.flush_power_state(1U) == SettingsUpdateResult::failed &&
               stores_unchanged(boot_slots, boot_critical, boot_critical_size),
        "writes stay closed after a boot without workspace memory, even with memory back",
        failures);
    Settings after_no_memory;
    expect(after_no_memory.load() == SettingsLoadResult::loaded && !after_no_memory.read_only() &&
               after_no_memory.time_format() == 3U && after_no_memory.ssid(0U) == "kept",
        "the next load with memory reads the preserved settings", failures);

    clear_state();
    Settings restoring;
    (void)restoring.load();
    std::array<std::uint8_t, Settings::kMaximumExportSize> backup{};
    expect(restoring.set_ssid(0U, "of-backup") == SettingsUpdateResult::saved &&
               restoring.set_time_format(2U) == SettingsUpdateResult::saved,
        "settings of a backup", failures);
    const auto backup_size = restoring.export_record(backup.data());
    expect(restoring.set_ssid(0U, "newer") == SettingsUpdateResult::saved &&
               restoring.set_web_password("live-password") == SettingsUpdateResult::saved &&
               restoring.set_time_format(1U) == SettingsUpdateResult::saved,
        "newer settings", failures);
    // The fake file system has only the two slots, so the backup lies in the older one.
    auto& staged = &only_newest() == &fake_filesystem().slots[0] ? fake_filesystem().slots[1]
                                                                 : fake_filesystem().slots[0];
    std::memcpy(staged.bytes.data(), backup.data(), backup_size);
    staged.size = backup_size;
    staged.present = true;
    std::uint64_t missing = 0U;
    expect(restoring.restore_record(&staged == &fake_filesystem().slots[0] ? "/.newmota/settings.a"
                                                                           : "/.newmota/settings.b",
               true, missing) == SettingsRestoreResult::accepted,
        "a restore with the critical store", failures);
    lock_records(false);
    Settings restored;
    expect(restored.load() == SettingsLoadResult::loaded && restored.ssid(0U) == "of-backup" &&
               restored.time_format() == 2U && restored.web_password() == "live-password" &&
               !has_tag(only_newest(), kWifiTag),
        "a restore replaces the critical record and keeps the password", failures);

    if (failures == 0) {
        std::puts("Critical settings tests passed");
    }
    return failures == 0 ? 0 : 1;
}
