/*
  boot_counter.cpp - host tests for Newmota's persistent boot counter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "core/system/boot_counter.h"
#include "fake_filesystem.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>

namespace {

using newmota::test_support::fake_filesystem;
using newmota::test_support::FakeSlot;

/** @brief Returns the count stored in a slot, or UINT32_MAX for a missing slot. */
[[nodiscard]] std::uint32_t count_of(const FakeSlot& file) {
    if (!file.present || file.size < 12U)
        return UINT32_MAX;
    std::uint32_t value = 0U;
    for (unsigned byte = 0U; byte < 4U; ++byte)
        value |= static_cast<std::uint32_t>(file.bytes[8U + byte]) << (8U * byte);
    return value;
}

/** @brief Returns the quick-restart count stored in a slot, or 0xFF for a missing slot. */
[[nodiscard]] unsigned quick_count_of(const FakeSlot& file) {
    return file.present && file.size == 16U ? file.bytes[6] : 0xFFU;
}

/** @brief Clears the fixed filesystem fixture. */
void clear_files() {
    fake_filesystem().reset("/.newmota/boot.a", "/.newmota/boot.b");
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
    auto& files = fake_filesystem().slots;

    clear_files();
    BootCounter first;
    expect(first.initialize() && first.status().available && first.status().count == 1U &&
               count_of(files[0]) == 1U && !files[1].present,
        "first boot creates count one in slot A", failures);

    BootCounter second;
    expect(second.initialize() && second.status().count == 2U && count_of(files[0]) == 1U &&
               count_of(files[1]) == 2U,
        "second boot writes the incremented count into slot B", failures);

    BootCounter third;
    expect(third.initialize() && third.status().count == 3U && count_of(files[0]) == 3U &&
               count_of(files[1]) == 2U,
        "third boot replaces the older slot A and keeps the previous count in B", failures);

    BootCounter peek;
    expect(peek.initialize(false) && peek.status().count == 3U && count_of(files[0]) == 3U &&
               count_of(files[1]) == 2U,
        "a load without increment reads the newest count and writes nothing", failures);

    expect(third.reset() && third.status().available && third.status().count == 0U &&
               count_of(files[0]) == 0U && !files[1].present,
        "explicit reset removes both slots and persists zero in slot A", failures);
    BootCounter after_reset;
    expect(after_reset.initialize() && after_reset.status().count == 1U && count_of(files[1]) == 1U,
        "next boot starts at one after reset", failures);

    clear_files();
    BootCounter corrupted;
    expect(corrupted.initialize(), "corruption fixture has an initial record", failures);
    files[0].bytes[0] ^= 0x01U;
    BootCounter rejected;
    expect(!rejected.initialize() && !rejected.status().available,
        "corrupt sole record is rejected without inventing a count", failures);

    // The quick-restart record: one write per counted boot, one when the boot is stable.
    using platform::FastRestartInfo;
    using platform::RestartReason;
    constexpr FastRestartInfo kNone{};          // no retained count (Beken, Bouffalo, ...)
    constexpr FastRestartInfo kFresh{1U, true}; // retained count after a power-on reset
    const auto total_writes = [&files] { return files[0].writes + files[1].writes; };
    fake_filesystem().reset("/.newmota/quick.a", "/.newmota/quick.b");
    QuickRestartRecord quick;
    auto info = quick.begin(kFresh, RestartReason::power_on, true);
    expect(
        info.count == 1U && info.available && quick_count_of(files[0]) == 1U && !files[1].present,
        "first power-on stores one in slot A", failures);
    QuickRestartRecord power_loss;
    info = power_loss.begin(kFresh, RestartReason::brownout, true);
    expect(info.count == 2U && info.available && quick_count_of(files[1]) == 2U,
        "a brownout before the stable window counts on over the retained one", failures);
    power_loss.clear();
    expect(quick_count_of(files[0]) == 0U && files[0].writes == 2U,
        "the stable boot stores zero in the older slot", failures);
    power_loss.clear();
    expect(
        files[0].writes == 2U && files[1].writes == 1U, "a second clear writes nothing", failures);

    QuickRestartRecord unknown;
    info = unknown.begin(kNone, RestartReason::unknown, true);
    expect(info.count == 1U && info.available && quick_count_of(files[1]) == 1U,
        "without a retained count every boot counts", failures);
    QuickRestartRecord warm;
    info = warm.begin({3U, true}, RestartReason::software, true);
    expect(info.count == 3U && quick_count_of(files[0]) == 3U,
        "a warm restart keeps the retained count and stores it", failures);
    QuickRestartRecord after_safeboot;
    info = after_safeboot.begin(kFresh, RestartReason::software, true);
    expect(info.count == 1U && quick_count_of(files[1]) == 1U,
        "a warm restart out of Safeboot overrides a stale record", failures);
    QuickRestartRecord same;
    auto writes = total_writes();
    info = same.begin(kFresh, RestartReason::panic, true);
    expect(info.count == 1U && total_writes() == writes, "storing the stored count writes nothing",
        failures);

    QuickRestartRecord disabled;
    info = disabled.begin(kFresh, RestartReason::power_on, false);
    expect(info.count == 1U && quick_count_of(files[0]) == 0U,
        "SetOption65 1: a power-on reset is not counted and clears the record", failures);
    QuickRestartRecord disabled_unretained;
    info = disabled_unretained.begin(kNone, RestartReason::power_on, false);
    expect(!info.available && info.count == 0U,
        "SetOption65 1 without a retained count leaves no count", failures);

    QuickRestartRecord counted;
    (void)counted.begin(kNone, RestartReason::unknown, true);
    QuickRestartRecord wake;
    info = wake.begin(kFresh, RestartReason::deep_sleep, true);
    expect(info.count == 1U && info.available && quick_count_of(files[0]) == 0U,
        "a deep-sleep wake keeps the retained count and clears the record", failures);
    QuickRestartRecord wake_unretained;
    writes = total_writes();
    info = wake_unretained.begin(kNone, RestartReason::deep_sleep, true);
    expect(!info.available && total_writes() == writes,
        "a wake without a retained count reports none and writes nothing", failures);

    files[0].bytes[0] ^= 0x01U;
    files[1].bytes[0] ^= 0x01U;
    QuickRestartRecord damaged;
    info = damaged.begin(kNone, RestartReason::unknown, true);
    expect(info.count == 1U && info.available, "damaged records count from zero", failures);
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
