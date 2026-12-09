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

    if (failures == 0) {
        std::puts("Boot counter tests passed");
    }
    return failures == 0 ? 0 : 1;
}
