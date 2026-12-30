/*
  boot_counter.cpp - persistent application boot counter for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "core/system/boot_counter.h"

#include "core/storage/record_file.h"
#include "newmota/log.h"

#include <cstdint>

namespace newmota {
namespace {
/** @brief The number of application starts, four bytes. */
constexpr RecordSpec kBootSpec{
    "/.newmota/boot", {'N', 'M', 'B', 'C'}, 1, RecordClass::local, sizeof(std::uint32_t)};
RecordFile boot_file{kBootSpec};

/** @brief The number of quick restarts, one byte. */
constexpr RecordSpec kQuickSpec{
    "/.newmota/quick", {'N', 'M', 'Q', 'R'}, 1, RecordClass::local, sizeof(std::uint8_t)};
RecordFile quick_file{kQuickSpec};
} // namespace

platform::FastRestartInfo QuickRestartRecord::begin(const platform::FastRestartInfo retained,
    const platform::RestartReason reason, const bool count_power_cycles) {
    // A damaged record reads as 0: a lost count only delays the fallback.
    RecordBuffer<kQuickSpec.payload_size> buffer;
    count_ = quick_file.load(buffer) ? *buffer.payload() : 0U;
    if (!quick_file.writable()) {
        return retained;
    }
    const bool power_cycle =
        reason == platform::RestartReason::power_on || reason == platform::RestartReason::brownout;
    if (reason == platform::RestartReason::deep_sleep || (power_cycle && !count_power_cycles)) {
        clear();
        return retained;
    }
    if (retained.available && !power_cycle) {
        store(retained.count);
        return retained;
    }
    const auto count = count_ == UINT8_MAX ? count_ : static_cast<std::uint8_t>(count_ + 1U);
    store(count);
    // Counted even when the write failed: the next boot then only sees the older count.
    return {retained.count > count ? retained.count : count, true};
}

void QuickRestartRecord::store(const std::uint8_t count) {
    if (count == count_) {
        return;
    }
    RecordBuffer<kQuickSpec.payload_size> buffer;
    *buffer.payload() = count;
    if (quick_file.save(buffer)) {
        count_ = count;
    }
}

bool BootCounter::initialize(const bool increment) {
    count_ = 0U;
    available_ = false;
    RecordBuffer<kBootSpec.payload_size> buffer;
    const bool loaded = boot_file.load(buffer);
    // Never count on from a guess: a file that cannot be read may hold the count. A damaged one
    // has lost it, so the count starts again.
    if (!boot_file.writable()) {
        return false;
    }
    const auto stored = loaded ? get_le(buffer.payload(), kBootSpec.payload_size) : 0U;
    if (stored == UINT32_MAX || (loaded && !increment)) {
        count_ = stored;
        available_ = true;
        return true;
    }
    return store(stored + 1U);
}

bool BootCounter::reset() {
    return store(0U);
}

bool BootCounter::store(const std::uint32_t count) {
    RecordBuffer<kBootSpec.payload_size> buffer;
    put_le(buffer.payload(), count, kBootSpec.payload_size);
    if (!boot_file.replace(buffer.record.data(), kBootSpec.payload_size)) {
        return false;
    }
    count_ = count;
    available_ = true;
    return true;
}

} // namespace newmota
