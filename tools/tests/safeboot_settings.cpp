/*
  safeboot_settings.cpp - host test for the settings decoder of Safeboot

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file safeboot_settings.cpp
 * @brief Safeboot reads the settings of an application that stores more than it knows.
 *
 * An update leaves the installed Safeboot in place. Without Wi-Fi and OtaUrl it cannot recover the
 * device.
 */
#include "core/storage/record_file.h"
#include "fake_filesystem.h"
#include "newmota/log.h"
#include "services/settings/settings.h"

#include <cstdio>

namespace newmota {
void AddLog(LogLevel, const char*, ...) {}
} // namespace newmota

namespace {

int failures = 0;

void expect(const bool condition, const char* const message) {
    if (!condition) {
        std::fprintf(stderr, "safeboot-settings: %s\n", message);
        ++failures;
    }
}

/** @brief Fills the file up to the size limit with an unknown tag of @p length bytes. */
void append_unknown(newmota::test_support::FakeSlot& file, const std::size_t length) {
    newmota::put_le(file.bytes.data() + file.size, 0x7FFFU, 2U);
    newmota::put_le(file.bytes.data() + file.size + 2U, static_cast<std::uint32_t>(length), 2U);
    file.size = file.bytes.size();
    constexpr newmota::RecordSpec spec{"", {'N', 'M', 'S', 'T'}, 1, newmota::RecordClass::config};
    newmota::seal_record(
        spec, 9U, file.bytes.data(), file.size - newmota::kRecordHeaderSize);
}

} // namespace

int main() {
    using namespace newmota;
    auto& files = test_support::fake_filesystem();
    files.reset("/.newmota/settings.a", "/.newmota/settings.b");
    Settings application;
    (void)application.load();
    expect(application.set_ssid(0U, "home") == SettingsUpdateResult::saved &&
               application.set_password(0U, "secret") == SettingsUpdateResult::saved &&
               application.set_ota_url("http://host/newmota.bin") == SettingsUpdateResult::saved,
        "fixture is written");
    files.slots[1] = {};
    const auto stored = files.slots[0];
    const auto rest = stored.bytes.size() - stored.size - 4U;

    append_unknown(files.slots[0], rest);
    Settings safeboot;
    expect(safeboot.load() == SettingsLoadResult::loaded && safeboot.ssid(0U) == "home" &&
               safeboot.password(0U) == "secret" &&
               safeboot.ota_url() == "http://host/newmota.bin",
        "the known settings of a larger record with an unknown tag are read");
    expect(safeboot.set_ssid(0U, "other") == SettingsUpdateResult::saved &&
               safeboot.load() == SettingsLoadResult::loaded && safeboot.ssid(0U) == "other",
        "its setup page can store Wi-Fi");

    files.slots[1] = {};
    files.slots[0] = stored;
    append_unknown(files.slots[0], rest + 1U);
    expect(safeboot.load() == SettingsLoadResult::corrupt && safeboot.ssid(0U).empty(),
        "an unknown tag beyond the end of the record is refused");

    if (failures == 0)
        std::puts("Safeboot settings tests passed");
    return failures == 0 ? 0 : 1;
}
