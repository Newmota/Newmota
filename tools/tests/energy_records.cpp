/*
  energy_records.cpp - host tests for the two records of the energy service

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file energy_records.cpp
 * @brief Loads and saves the configuration and the totals of a meter.
 *
 * A field that is written and read in another order would only show as wrong totals after a
 * restart. Every field has a value of its own here; an unchanged record is not written again, so a
 * second file means that a field got lost.
 */
#include "core/storage/filesystem.h"
#include "core/command/command.h"
#include "core/hardware/runtime_pin_claims.h"
#include "core/storage/record_file.h"
#include "newmota/log.h"
#include "newmota/platform/platform.h"
#include "ram_flash.h"
#include "services/energy/energy_service.h"
#include "services/energy/energy_storage.h"
#if USE_ENERGY_LIVE_DAILY
#include "services/time/time_service.h"

#include <ctime>
#endif

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace {
namespace filesystem = newmota::filesystem;
namespace energy = newmota::energy;

int failures = 0;

void check(const bool condition, const char* const what) {
    if (!condition) {
        std::fprintf(stderr, "energy records: %s\n", what);
        ++failures;
    }
}

/** @brief Payload fields with rising values, so that each differs from its neighbours. */
class Fields final {
  public:
    explicit Fields(std::vector<std::uint8_t>& bytes) : bytes_(bytes) {}

    void put(const std::uint64_t value, const unsigned width) {
        for (unsigned i = 0U; i < width; ++i)
            bytes_.push_back(static_cast<std::uint8_t>(value >> (8U * i)));
    }

    void next(const unsigned width) { put(++value_, width); }

    void energy() {
        next(8U);
        next(4U);
    }

    void signed_energy(const bool negative) {
        energy();
        put(negative ? 1U : 0U, 1U);
    }

  private:
    std::vector<std::uint8_t>& bytes_;
    std::uint32_t value_{};
};

constexpr unsigned kChannels = 2U;

std::vector<std::uint8_t> configuration() {
    std::vector<std::uint8_t> bytes(newmota::kRecordHeaderSize);
    Fields fields{bytes};
    fields.put(42U, 2U);
    fields.put(1U, 1U);
    fields.put(8U, 1U);
    fields.put(kChannels, 1U);
    fields.put(7U, 1U);
    fields.put(129U, 2U);
    for (unsigned i = 0U; i < 4U; ++i)
        fields.next(4U);
    for (unsigned i = 0U; i < 8U; ++i) {
        fields.put(i < 2U ? i + 1U : 0U, 1U);
        fields.put(i < 2U ? i + 6U : 65535U, 2U);
    }
    fields.put(3U, 2U);
    for (const char character : {'{', '1', '}'})
        fields.put(static_cast<std::uint8_t>(character), 1U);
    for (unsigned i = 0U; i < 4U; ++i)
        fields.next(2U);
    fields.put(2U, 1U);
    fields.put(1U, 1U);
    for (unsigned channel = 0U; channel < kChannels; ++channel) {
        for (unsigned i = 0U; i < 4U; ++i)
            fields.next(4U);
        for (unsigned i = 0U; i < 11U; ++i)
            fields.next(2U);
        fields.put(3U + channel, 2U);
    }
    return bytes;
}

std::vector<std::uint8_t> totals() {
    std::vector<std::uint8_t> bytes(newmota::kRecordHeaderSize);
    Fields fields{bytes};
    energy::Configuration meter{};
    meter.identity.driver = 42U;
    meter.modbus_profile = "{1}";
    fields.put(energy::storage::reading_source(meter), 2U);
    fields.put(kChannels, 1U);
    fields.next(4U);
    fields.put(5U, 1U); // tariff usage, incomplete
    for (unsigned i = 0U; i < 4U; ++i)
        fields.signed_energy(i % 2U == 0U);
    fields.energy();
    fields.next(4U);
    fields.put(20000U, 4U);
    fields.put(1U, 1U);
    for (unsigned channel = 0U; channel < kChannels; ++channel) {
        fields.energy();
        fields.energy();
        fields.next(2U);
        fields.next(2U);
        fields.next(4U);
        fields.energy();
        fields.energy();
        fields.next(4U);
        fields.next(4U);
        fields.put(1U + channel, 1U);
        fields.next(4U);
        fields.next(4U);
        fields.next(4U);
        fields.next(4U);
        fields.put(1U, 1U); // calendar
        for (const std::uint32_t day : {20000U, 19999U}) {
            fields.put(1U, 1U);
            fields.put(day, 4U);
            fields.put(day * 86400U + 5U, 4U);
            fields.energy();
            fields.energy();
            fields.signed_energy(day == 20000U);
            fields.put(1U, 1U);
            fields.next(4U);
        }
        fields.energy();
        fields.energy();
        fields.put(1U, 1U); // tariff
        for (unsigned i = 0U; i < 6U; ++i)
            fields.energy();
        fields.signed_energy(true);
        fields.put(0U, 1U);
        fields.signed_energy(false);
        fields.signed_energy(true);
        fields.put(0U, 8U); // the carry is less than one step
        fields.next(4U);
        fields.put(1U, 1U);
        fields.signed_energy(false);
        fields.put(5U, 1U);
        fields.signed_energy(true);
        fields.put(1U, 1U);
    }
    return bytes;
}

void store(const newmota::RecordSpec& spec, std::vector<std::uint8_t> record) {
    newmota::RecordFile file{spec};
    (void)file.load();
    const auto size = record.size() - newmota::kRecordHeaderSize;
    check(spec.valid(record.data() + newmota::kRecordHeaderSize, size, nullptr), "a valid fixture");
    check(file.save(record.data(), size), "store the fixture");
}

bool exists(const char* const path) {
    filesystem::EntryType type{};
    std::uint32_t size{};
    return filesystem::stat(path, type, size) == filesystem::ReadResult::succeeded;
}

void fresh(const bool with_configuration) {
    filesystem::unmount();
    check(format_flash() && filesystem::mount() == filesystem::MountResult::mounted, "format");
    if (with_configuration)
        store(energy::storage::kConfigurationSpec, configuration());
    store(energy::storage::kTotalsSpec, totals());
}

} // namespace

namespace newmota {
void AddLog(const LogLevel, const char*, ...) {}

bool CommandOutput::write(std::string_view) {
    return false;
}

bool CommandOutput::format(const char*, ...) {
    return false;
}
} // namespace newmota

namespace newmota::platform {
std::uint32_t monotonic_milliseconds() {
    return 0U;
}
} // namespace newmota::platform

namespace newmota::runtime_pins {
EnergyClaimScope::EnergyClaimScope() = default;

EnergyClaimScope::~EnergyClaimScope() {
    (void)previous_;
}
} // namespace newmota::runtime_pins

#if USE_ENERGY_LIVE_DAILY
namespace newmota {
CivilTime TimeService::civil_time(const std::uint32_t local_seconds) {
    const std::time_t time = local_seconds;
    std::tm fields{};
    (void)gmtime_r(&time, &fields);
    CivilTime civil{};
    civil.year = static_cast<decltype(civil.year)>(fields.tm_year + 1900);
    civil.month = static_cast<decltype(civil.month)>(fields.tm_mon + 1);
    civil.day = static_cast<decltype(civil.day)>(fields.tm_mday);
    return civil;
}
} // namespace newmota
#endif

namespace newmota::energy {
bool Service::write_energy_object(CommandOutput&, bool) const {
    return false;
}

class TestMeter final : public Device {
  public:
    void poll(std::uint32_t, Sample*, std::size_t) override {}
};

std::unique_ptr<Device> create_test_meter(const Configuration&) {
    return std::make_unique<TestMeter>();
}

struct ServiceTest final {
    static void round_trip() {
        fresh(true);
        Service service;
        service.initialize(1U);
        check(!service.storage_fault_ && !service.dirty_, "both records load");
        // The fixture counts its fields up from 1: total time, 11 of the usage, and so on.
        const auto& first = service.provider_.channels[0].account;
        check(first.imported.wh < first.exported.wh &&
                  first.exported.wh < first.import_baseline.wh &&
                  first.import_baseline.wh < first.export_baseline.wh &&
                  first.import_remainder < first.export_remainder &&
                  first.import_resets < first.export_resets && first.baseline_fields == 1U,
            "the directions are not exchanged");
        service.dirty_ = true;
        check(service.save() && service.save_configuration(), "save");
        check(!exists("/.newmota/energy.b") && !exists("/.newmota/energy-total.b"),
            "every field comes back as it was");

        service.provider_.channels[1].max_power[0] = 4000U;
        check(service.save_configuration() && exists("/.newmota/energy.b") &&
                  !exists("/.newmota/energy-total.b"),
            "a setting does not write the totals");
        service.provider_.channels[1].account.imported = {77U, 5U};
        service.dirty_ = true;
        check(service.save() && exists("/.newmota/energy-total.b"), "totals");
        Service again;
        again.initialize(1U);
        check(again.provider_.channels[1].max_power[0] == 4000U &&
                  again.provider_.channels[1].account.imported == EnergyValue{77U, 5U},
            "the newer files load");
    }

    static void lost_configuration() {
        fresh(false);
        Service service;
        service.initialize(1U);
        check(!service.storage_fault_ && !service.provider_.channels, "no meter");
        Configuration meter{};
        meter.identity.driver = 42U;
        meter.channels = 3U;
        check(service.configure(meter, true), "configure");
        const auto& channels = service.provider_.channels;
        check(channels[1].account.imported.wh != 0U && channels[1].calendar && channels[1].tariff &&
                  channels[1].account.baseline_fields == 0U && !channels[2].calendar,
            "the totals survive a lost configuration, without the old baselines");

        // Without a meter nothing replaces them, and the next one goes on with them.
        const auto imported = channels[1].account.imported;
        service.dirty_ = true;
        check(service.configure(Configuration{}, true) && service.save(), "no meter");
        check(service.configure(meter, true) && channels[1].account.imported == imported,
            "the totals wait for a meter");
    }

    /** @brief A power cut while another meter is set up leaves one of the two with its totals. */
    static void another_meter() {
        fresh(true);
        filesystem::unmount();
        const auto before = std::make_unique<decltype(flash)>(flash);
        unsigned kept = 0U, replaced = 0U;
        for (int budget = 0; budget < 1000 && replaced < 3U; ++budget) {
            flash = *before;
            check(filesystem::mount() == filesystem::MountResult::mounted, "mount");
            Service service;
            service.initialize(1U);
            const auto first = service.provider_.channels[0].account.imported;
            const auto second = service.provider_.channels[1].account.imported;
            Configuration meter{};
            meter.identity.driver = 43U;
            meter.channels = 1U;
            power_budget = budget;
            const bool configured = service.configure(meter, true);
            check(service.provider_.configuration.channels == (configured ? 1U : 2U) &&
                      service.provider_.channels[0].account.imported == first,
                "the live totals stay");
            power_budget = -1;
            filesystem::unmount();
            check(filesystem::mount() == filesystem::MountResult::mounted, "mount after a cut");
            Service after;
            after.initialize(1U);
            const auto& provider = after.provider_;
            const bool done = provider.configuration.identity.driver == 43U;
            check(!after.storage_fault_ && provider.channels[0].account.imported == first &&
                      (done ? provider.channels[0].account.baseline_fields == 0U
                            : provider.channels[1].account.imported == second),
                "all totals of the meter after a cut");
            ++(done ? replaced : kept);
            filesystem::unmount();
        }
        check(kept > 5U && replaced == 3U, "cuts before and after the change");
        check(filesystem::mount() == filesystem::MountResult::mounted, "mount");
    }

    /** @brief The meter before the last change comes back, but not with the reading of the new one.
     */
    static void damaged_configuration() {
        fresh(true);
        Service service;
        service.initialize(1U);
        Configuration meter{};
        meter.identity.driver = 43U;
        meter.channels = 1U;
        check(service.configure(meter, true), "another meter");
        auto& account = service.provider_.channels[0].account;
        const auto imported = account.imported;
        (void)account.observe_absolute({5U, 0U}, false, false, nullptr);
        service.dirty_ = true;
        check(account.baseline_fields != 0U && service.save() &&
                  filesystem::write_file("/.newmota/energy.b", "damaged", 7U) ==
                      filesystem::MutationResult::succeeded,
            "a reading, then damage");
        Service older;
        older.initialize(1U);
        auto& loaded = older.provider_.channels[0].account;
        check(older.provider_.configuration.identity.driver == 42U && loaded.baseline_fields == 0U,
            "the older meter without a reading");
        (void)loaded.observe_absolute({900000U, 0U}, false, false, nullptr);
        check(loaded.imported == imported, "its counter adds nothing");

        // Two damaged files: the first save leaves none, so the next start keeps the readings.
        for (const char* const path : {"/.newmota/energy.a", "/.newmota/energy.b"})
            check(filesystem::write_file(path, "damaged", 7U) ==
                      filesystem::MutationResult::succeeded,
                path);
        Service lost;
        lost.initialize(1U);
        check(!lost.storage_fault_ && lost.configure(meter, true), "a meter after the damage");
        (void)lost.provider_.channels[0].account.observe_absolute({7U, 0U}, false, false, nullptr);
        lost.dirty_ = true;
        check(lost.save(), "save its reading");
        Service again;
        again.initialize(1U);
        check(again.provider_.channels[0].account.baseline_fields != 0U, "the reading comes back");
    }

    /** @brief A restore, then a restart: exactly the totals of the backup, also past a save. */
    static void restored_totals() {
        constexpr const char* staging = "/.newmota/web-upload.tmp";
        const auto staged = [](const char* const path) {
            std::vector<std::uint8_t> content(12000U);
            std::size_t size{};
            check(filesystem::read_file(path, content.data(), content.size(), size) ==
                          filesystem::ReadResult::succeeded &&
                      filesystem::write_file(staging, content.data(), size) ==
                          filesystem::MutationResult::succeeded,
                "the record of a backup");
        };
        fresh(true);
        staged("/.newmota/energy-total.a");
        Service service;
        service.initialize(1U);
        auto& account = service.provider_.channels[0].account;
        const auto imported = account.imported;
        check(account.baseline_fields != 0U, "a reading in the backup");
        account.imported = {900U, 0U};
        service.dirty_ = true;
        check(service.save(), "newer totals");
        account.imported = {950U, 0U};
        service.dirty_ = true;

        // Such a restore has no settings, so its end opens the lock before the last save.
        lock_records(true);
        check(OwnedRecord::restore("energy-total", staging, true) == RestoreResult::accepted,
            "restore");
        lock_records(false);
        check(!service.save(), "the live totals do not replace the restored ones");
        Service again;
        again.initialize(1U);
        auto& restored = again.provider_.channels[0].account;
        check(restored.imported == imported && restored.baseline_fields == 0U,
            "the totals of the backup");
        (void)restored.observe_absolute({900000U, 0U}, false, false, nullptr);
        check(restored.imported == imported, "the energy since the backup is not added");
        again.dirty_ = true;
        check(again.save(), "saves go on");

        // Only the configuration: another meter or another Modbus map must not go on with the
        // reading of this one.
        const auto restore_configuration = [](const std::size_t offset, const std::uint8_t value) {
            auto other = configuration();
            other[kRecordHeaderSize + offset] = value;
            const auto size = other.size() - kRecordHeaderSize;
            seal_record(storage::kConfigurationSpec, 1U, other.data(), size);
            check(filesystem::write_file(staging, other.data(), other.size()) ==
                      filesystem::MutationResult::succeeded,
                "a configuration");
            lock_records(true);
            check(OwnedRecord::restore("energy", staging, true) == RestoreResult::accepted,
                "restore");
            lock_records(false);
            Service changed;
            changed.initialize(1U);
            check(!changed.storage_fault_, "it loads");
            return changed.provider_.channels[0].account;
        };
        const auto same = restore_configuration(0U, 42U);
        check(same.imported == imported && same.baseline_fields != 0U, "the same meter goes on");
        const auto driver = restore_configuration(0U, 43U);
        const auto map = restore_configuration(51U, '2');
        check(driver.imported == imported && driver.baseline_fields == 0U &&
                  map.imported == imported && map.baseline_fields == 0U,
            "the totals without the reading of the other meter");
    }

    /** @brief A damaged file of the configuration drops the readings once, not at every start. */
    static void damaged_older_configuration() {
        fresh(true);
        Service service;
        service.initialize(1U);
        service.provider_.channels[1].max_power[0] = 4000U;
        check(service.save_configuration() &&
                  filesystem::write_file("/.newmota/energy.a", "damaged", 7U) ==
                      filesystem::MutationResult::succeeded,
            "damage beside the newest configuration");
        Service first;
        first.initialize(1U);
        auto& account = first.provider_.channels[0].account;
        check(account.baseline_fields == 0U && !exists("/.newmota/energy.a") && !first.dirty_,
            "the readings are dropped and the damaged file is gone");
        const auto imported = account.imported;
        Service cut;
        cut.initialize(1U);
        check(cut.provider_.channels[0].account.baseline_fields == 0U &&
                  cut.provider_.channels[0].account.imported == imported,
            "the old readings do not come back after a power cut");
        (void)account.observe_absolute({1000U, 0U}, false, false, nullptr);
        first.dirty_ = true;
        check(first.save(), "save a new reading");
        Service second;
        second.initialize(1U);
        auto& kept = second.provider_.channels[0].account;
        check(kept.baseline_fields != 0U && second.provider_.channels[1].max_power[0] == 4000U,
            "the next start keeps the reading and the configuration");
        const auto before = kept.imported.wh;
        (void)kept.observe_absolute({1010U, 0U}, false, false, nullptr);
        check(kept.imported.wh == before + 10U, "and counts what was used meanwhile");

        // A file of newer firmware stays, and nothing is written beside it.
        auto newer = storage::kConfigurationSpec;
        ++newer.version;
        auto record = configuration();
        seal_record(newer, 90U, record.data(), record.size() - kRecordHeaderSize);
        check(filesystem::write_file("/.newmota/energy.a", record.data(), record.size()) ==
                  filesystem::MutationResult::succeeded,
            "a newer configuration");
        filesystem::unmount();
        const auto image = std::make_unique<decltype(flash)>(flash);
        check(filesystem::mount() == filesystem::MountResult::mounted, "mount");
        Service closed;
        closed.initialize(1U);
        check(closed.storage_fault_ && *image == flash, "nothing is written");
    }

#if USE_ENERGY_LIVE_DAILY
    /** @brief A save before the clock is set, as a backup does it, does not end the day. */
    static void save_without_clock() {
        for (const bool saved : {false, true}) {
            fresh(true);
            Service service;
            service.initialize(1U);
            auto& provider = service.provider_;
            auto& channel = provider.channels[0];
            channel.live_daily.value = {{3U, 0U}, false};
            channel.live_daily.incomplete = channel.live_daily.fault = false;
            const auto yesterday = channel.yesterday;
            service.dirty_ = true;
            check(!saved || service.save(), "a save without the clock");
            service.calendar_clock_ = [](void*, std::uint32_t, std::uint32_t& local, bool&) {
                local = 20000U * 86400U + 50000U; // The day of the record.
                return true;
            };
            service.poll(12000U);
            const DirectionalEnergy none[kChannels]{};
            const std::uint8_t groups[kChannels]{0U, 1U};
            service.observe_live_daily(provider, none, groups);
            check(channel.live_daily.value.magnitude.wh == 3U &&
                      channel.yesterday.magnitude == yesterday.magnitude,
                "Today goes on");
            Service again;
            check(service.save(), "save");
            again.initialize(1U);
            check(again.provider_.live_daily_day_known && again.provider_.live_daily_day == 20000U,
                "the next save has the day again");
        }
        // As in Tasmota a restart without the clock forgets the day.
        Service service;
        service.initialize(1U);
        service.dirty_ = true;
        check(service.save(), "save");
        Service again;
        again.initialize(1U);
        check(!again.provider_.live_daily_day_known, "no day after such a restart");
    }
#endif

    static void damaged_totals() {
        fresh(true);
        Service service;
        service.initialize(1U);
        service.provider_.channels[0].account.imported = {500U, 0U};
        service.dirty_ = true;
        check(service.save() && filesystem::write_file("/.newmota/energy-total.b", "damaged", 7U) ==
                                    filesystem::MutationResult::succeeded,
            "damage");
        Service again;
        again.initialize(1U);
        const auto& account = again.provider_.channels[0].account;
        check(!again.storage_fault_ && account.imported.wh != 0U && account.imported.wh != 500U &&
                  account.baseline_fields == 0U,
            "older totals come without the readings of the counters");

        check(filesystem::remove("/.newmota/energy-total.a") ==
                      filesystem::MutationResult::succeeded &&
                  filesystem::remove("/.newmota/energy-total.b") ==
                      filesystem::MutationResult::succeeded &&
                  filesystem::ensure_directory("/.newmota/energy-total.a") ==
                      filesystem::MutationResult::succeeded,
            "totals that cannot be read");
        Service unreadable;
        unreadable.initialize(1U);
        check(unreadable.storage_fault_ && !unreadable.provider_.channels,
            "no zeros in place of unread totals");
    }
};
} // namespace newmota::energy

int main() {
#if USE_ENERGY_LIVE_DAILY
    newmota::energy::ServiceTest::save_without_clock();
#else
    newmota::energy::ServiceTest::round_trip();
    newmota::energy::ServiceTest::lost_configuration();
    newmota::energy::ServiceTest::another_meter();
    newmota::energy::ServiceTest::damaged_configuration();
    newmota::energy::ServiceTest::restored_totals();
    newmota::energy::ServiceTest::damaged_older_configuration();
    newmota::energy::ServiceTest::damaged_totals();
#endif
    if (failures != 0)
        return 1;
    std::puts("energy records: ok");
    return 0;
}
