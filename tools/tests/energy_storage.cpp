/*
  energy_storage.cpp - Energy record integrity and exact accounting tests

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file energy_storage.cpp
 * @brief Exercises persistent record validation and exact arithmetic without SDK or device mocks.
 */
#include "services/energy/energy_storage.h"
#include <cassert>
#include <cstring>
#include <vector>

using namespace newmota::energy;

namespace {
/** @brief Independent fixture writer deliberately uses the frozen on-disk field widths. */
void field(std::vector<std::uint8_t>& bytes, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
        bytes.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
}

void energy(std::vector<std::uint8_t>& bytes, std::uint64_t wh, std::uint32_t fraction) {
    field(bytes, wh, 8);
    field(bytes, fraction, 4);
}

void signed_energy(
    std::vector<std::uint8_t>& bytes, std::uint64_t wh, std::uint32_t fraction, bool negative) {
    energy(bytes, wh, fraction);
    field(bytes, negative, 1);
}

/** @brief The configuration of a BL0942 with one channel. */
std::vector<std::uint8_t> configuration() {
    std::vector<std::uint8_t> bytes;
    field(bytes, 42, 2); // Stable BL0942 ID, even when the driver is excluded.
    field(bytes, 0, 1);
    field(bytes, 8, 1);
    field(bytes, 1, 1);
    field(bytes, 7, 1);
    field(bytes, 128, 2);
    for (const auto coefficient : {123456U, 234567U, 345678U, 456789U})
        field(bytes, coefficient, 4);
    for (unsigned i = 0; i < 8; ++i) {
        field(bytes, i < 2 ? i + 1 : 0, 1);
        field(bytes, i < 2 ? i + 6 : 65535, 2);
    }
    field(bytes, 0, 2); // no Modbus map
    for (unsigned i = 0; i < 10; ++i)
        field(bytes, 0, 1); // tariff schedule
    for (const auto coefficient : {456789U, 567890U, 678901U, 789012U})
        field(bytes, coefficient, 4);
    field(bytes, 100, 2); // power delta
    for (unsigned i = 0; i < 6; ++i)
        field(bytes, i + 1, 2);
    for (const auto value : {100U, 10U, 30U})
        field(bytes, value, 2);
    field(bytes, 600, 2);
    field(bytes, 3, 2);
    return bytes;
}

/** @brief The totals of one channel. */
std::vector<std::uint8_t> totals() {
    std::vector<std::uint8_t> bytes;
    field(bytes, 42, 2); // The driver whose counter was read.
    field(bytes, 1, 1);
    field(bytes, 1700000000U, 4);
    field(bytes, 0, 1); // absent signed tariffs
    field(bytes, 20000, 4);
    field(bytes, 3, 1);
    energy(bytes, 123456789012ULL, 123456);
    energy(bytes, 9876543210ULL, 654321);
    field(bytes, 3599, 2);
    field(bytes, 3499, 2);
    field(bytes, 35999, 4);
    energy(bytes, 100, 777777);
    energy(bytes, 10, 888888);
    field(bytes, 2, 4);
    field(bytes, 3, 4);
    field(bytes, 3, 1);
    field(bytes, 2, 4);
    field(bytes, 3, 4);
    field(bytes, 4, 4);
    field(bytes, 5, 4);
    field(bytes, 0, 1);
    field(bytes, 0, 1); // calendar and tariff absent
    signed_energy(bytes, 20, 1234, true);
    field(bytes, 0, 1);
    signed_energy(bytes, 9, 8765, false);
    signed_energy(bytes, 17, 111111, true); // live daily value
    signed_energy(bytes, 0, 10009, true);   // exact negative sub-quantum carry
    signed_energy(bytes, 16, 222222, true); // independent restored offset
    field(bytes, 5, 1);                     // present and incomplete
    signed_energy(bytes, 25, 333333, false);
    field(bytes, 1, 1);
    return bytes;
}

bool valid(const newmota::RecordSpec& spec, const std::vector<std::uint8_t>& bytes) {
    return spec.valid(bytes.data(), bytes.size(), nullptr);
}

/** @brief The record with the field at @p offset set to @p value. */
std::vector<std::uint8_t> with(std::vector<std::uint8_t> bytes, const std::size_t offset,
    const std::uint64_t value, const std::size_t width) {
    auto* cursor = bytes.data() + offset;
    storage::put(cursor, value, width);
    return bytes;
}
} // namespace

int main() {
    using storage::kConfigurationSpec, storage::kTotalsSpec;
    const auto stored = configuration();
    assert(valid(kConfigurationSpec, stored));
    assert(stored.size() == 50 + 10 + storage::kChannelConfigurationSize);
    const auto* cursor = stored.data();
    Configuration config{};
    assert(storage::read_configuration(cursor, stored.data() + stored.size(), config));
    assert(config.identity.driver == 42 && config.identity.address == 8 && config.channels == 1);
    assert(config.options.flags == 7 && config.options.invalid_power_frames == 128);
    assert(config.calibration.power == 123456 && config.calibration.frequency == 456789);
    assert(config.identity.pin(PinFunction::uart_rx).value() == 6);
    assert(config.identity.pin(PinFunction::uart_tx).value() == 7);
    assert(!valid(kConfigurationSpec, with(stored, 4, 2, 1)));                  // channels
    assert(!valid(kConfigurationSpec, with(stored, 4, 0, 1)));                  // meter without one
    assert(!valid(kConfigurationSpec, with(stored, 50, 1440, 2)));              // tariff minute
    assert(!valid(kConfigurationSpec, with(stored, 60 + 16, 32001, 2)));        // power delta
    assert(!valid(kConfigurationSpec, with(stored, stored.size() - 2, 24, 2))); // start hour

    const auto counted = totals();
    assert(valid(kTotalsSpec, counted));
    const auto* account = counted.data() + 2 + 1 + 4 + 1 + 5;
    assert(storage::get(account, 8) == 123456789012ULL);
    assert(storage::get(account, 4) == 123456);
    assert(!valid(kTotalsSpec, with(counted, 2, 2, 1)));            // channels
    assert(!valid(kTotalsSpec, with(counted, 13 + 8, 1000000, 4))); // micro-Wh
    assert(!valid(kTotalsSpec, with(counted, counted.size() - 1, 0, 1)));

    for (const auto* const spec : {&kConfigurationSpec, &kTotalsSpec}) {
        auto record = spec == &kConfigurationSpec ? stored : counted;
        for (std::size_t size = 0; size < record.size(); ++size)
            assert(!spec->valid(record.data(), size, nullptr));
        record.push_back(0);
        assert(!valid(*spec, record));
    }
    // Exercise the real fractional arithmetic used after restore, including overflow rollback.
    Account exact{};
    assert(exact.add_pulses(1, 1));
    assert(exact.imported.wh == 0 && exact.imported.micro_wh == 0 && exact.pulse_remainder == 1);
    assert(exact.add_pulses(35999, 1));
    assert(exact.imported.micro_wh == 1 && exact.pulse_remainder == 0);
    exact.imported = {UINT64_MAX, 999999};
    const auto before = exact.imported;
    assert(!exact.imported.add({0, 1}) && exact.imported == before);
    SignedEnergy signed_total{{2, 1}, true};
    assert(signed_total.add({1, 2}) && signed_total.negative && signed_total.magnitude.wh == 0 &&
           signed_total.magnitude.micro_wh == 999999);
}
