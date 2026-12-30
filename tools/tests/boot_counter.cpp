/*
  boot_counter.cpp - host tests for Newmota's persistent boot counter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "core/storage/record_file.h"
#include "core/system/boot_counter.h"
#include "fake_filesystem.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>

namespace {

using newmota::test_support::fake_filesystem;
using newmota::test_support::FakeSlot;

/** @brief Returns the count stored in the file, or UINT32_MAX without a record. */
[[nodiscard]] std::uint32_t count_of(const FakeSlot& file, const std::size_t bytes = 4U) {
    if (!file.present || file.size != newmota::kRecordHeaderSize + bytes)
        return UINT32_MAX;
    return newmota::get_le(file.bytes.data() + newmota::kRecordHeaderSize, bytes);
}

/** @brief Records one failed expectation. */
void expect(const bool condition, const char* const message, int& failures) {
    if (!condition) {
        std::fprintf(stderr, "boot counter: %s\n", message);
        ++failures;
    }
}

} // namespace

int main() {
    using namespace newmota;
    int failures = 0;
    auto& boot = fake_filesystem().slots[0];
    auto& quick_file = fake_filesystem().slots[1];
    fake_filesystem().reset("/.newmota/boot", "/.newmota/quick");
    BootCounter first;
    expect(first.initialize() && first.status().available && first.status().count == 1U &&
               count_of(boot) == 1U,
        "the first boot stores one", failures);
    BootCounter second;
    expect(second.initialize() && second.status().count == 2U && count_of(boot) == 2U,
        "the second boot stores two", failures);
    BootCounter peek;
    expect(peek.initialize(false) && peek.status().count == 2U && boot.writes == 2U,
        "a load without increment reads the count and writes nothing", failures);

    boot.read_failure = filesystem::ReadResult::failed;
    BootCounter unreadable;
    expect(!unreadable.initialize() && !unreadable.status().available && boot.writes == 2U,
        "a file that cannot be read keeps its count", failures);
    boot.read_failure = filesystem::ReadResult::succeeded;
    boot.write_failure = true;
    BootCounter full;
    expect(!full.initialize() && !full.status().available && count_of(boot) == 2U,
        "a failed write leaves no count", failures);
    boot.write_failure = false;

    expect(second.reset() && second.status().available && second.status().count == 0U &&
               count_of(boot) == 0U,
        "an explicit reset stores zero", failures);
    BootCounter after_reset;
    expect(after_reset.initialize() && after_reset.status().count == 1U,
        "the next boot starts at one after a reset", failures);
    boot.bytes[0] ^= 0x01U;
    BootCounter damaged_boot;
    expect(damaged_boot.initialize() && damaged_boot.status().count == 1U && count_of(boot) == 1U,
        "a damaged file starts a new count", failures);

    // The quick-restart record: one write per counted boot, one when the boot is stable.
    using platform::FastRestartInfo;
    using platform::RestartReason;
    constexpr FastRestartInfo kNone{};          // no retained count (Beken, Bouffalo, ...)
    constexpr FastRestartInfo kFresh{1U, true}; // retained count after a power-on reset
    const auto quick_count = [&quick_file] { return count_of(quick_file, 1U); };
    QuickRestartRecord quick;
    auto info = quick.begin(kFresh, RestartReason::power_on, true);
    expect(info.count == 1U && info.available && quick_count() == 1U, "first power-on stores one",
        failures);
    QuickRestartRecord power_loss;
    info = power_loss.begin(kFresh, RestartReason::brownout, true);
    expect(info.count == 2U && info.available && quick_count() == 2U,
        "a brownout before the stable window counts on over the retained one", failures);
    power_loss.clear();
    expect(quick_count() == 0U && quick_file.writes == 3U, "the stable boot stores zero", failures);
    power_loss.clear();
    expect(quick_file.writes == 3U, "a second clear writes nothing", failures);

    QuickRestartRecord unknown;
    info = unknown.begin(kNone, RestartReason::unknown, true);
    expect(info.count == 1U && info.available && quick_count() == 1U,
        "without a retained count every boot counts", failures);
    QuickRestartRecord warm;
    info = warm.begin({3U, true}, RestartReason::software, true);
    expect(info.count == 3U && quick_count() == 3U,
        "a warm restart keeps the retained count and stores it", failures);
    QuickRestartRecord after_safeboot;
    info = after_safeboot.begin(kFresh, RestartReason::software, true);
    expect(info.count == 1U && quick_count() == 1U,
        "a warm restart out of Safeboot overrides a stale record", failures);
    QuickRestartRecord same;
    auto writes = quick_file.writes;
    info = same.begin(kFresh, RestartReason::panic, true);
    expect(info.count == 1U && quick_file.writes == writes,
        "storing the stored count writes nothing", failures);

    QuickRestartRecord disabled;
    info = disabled.begin(kFresh, RestartReason::power_on, false);
    expect(info.count == 1U && quick_count() == 0U,
        "SetOption65 1: a power-on reset is not counted and clears the record", failures);
    QuickRestartRecord disabled_unretained;
    info = disabled_unretained.begin(kNone, RestartReason::power_on, false);
    expect(!info.available && info.count == 0U,
        "SetOption65 1 without a retained count leaves no count", failures);

    QuickRestartRecord counted;
    (void)counted.begin(kNone, RestartReason::unknown, true);
    QuickRestartRecord wake;
    info = wake.begin(kFresh, RestartReason::deep_sleep, true);
    expect(info.count == 1U && info.available && quick_count() == 0U,
        "a deep-sleep wake keeps the retained count and clears the record", failures);
    QuickRestartRecord wake_unretained;
    writes = quick_file.writes;
    info = wake_unretained.begin(kNone, RestartReason::deep_sleep, true);
    expect(!info.available && quick_file.writes == writes,
        "a wake without a retained count reports none and writes nothing", failures);

    quick_file.bytes[0] ^= 0x01U;
    QuickRestartRecord damaged;
    info = damaged.begin(kNone, RestartReason::unknown, true);
    expect(info.count == 1U && info.available, "a damaged record counts from zero", failures);
    fake_filesystem().available = false;
    QuickRestartRecord unmounted;
    info = unmounted.begin({2U, true}, RestartReason::power_on, true);
    expect(info.count == 2U && info.available, "without the filesystem the retained count stays",
        failures);

    if (failures == 0) {
        std::puts("Boot counter tests passed");
    }
    return failures == 0 ? 0 : 1;
}
