/*
  counter.cpp - Tasmota's pulse counters for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Adapted from Tasmota xsns_01_counter.ino,
  Copyright (C) 2021 Maarten Damen and Theo Arends, GPL version 3 or later.
*/
/** @file counter.cpp
 * @brief Accumulates edge captures of the configured counter pins.
 */

#include "drivers/sensors/counter.h"

#include "core/hardware/hardware.h"
#include "core/storage/record_file.h"
#include "drivers/gpio/edge_capture_service.h"
#include "drivers/sensors/sensor_service.h"
#include "newmota/log.h"
#include "services/settings/settings.h"
#include "services/time/time_service.h"
#include "support/number.h"
#include "support/text.h"

#include <array>
#include <memory>
#include <new>
#include <string_view>

namespace newmota::counter {
namespace {
constexpr std::size_t kCounters = 4;
constexpr std::uint32_t kMaximumDebounceMs = 32000;
constexpr std::uint32_t kStalledPeriodUs = 4200000000U; // 70 minutes
constexpr std::array<const char*, kCounters> kFields{"C1", "C2", "C3", "C4"};

struct Channel {
    PinId pin{};
    platform::GpioPull pull{};
    edges::Handle capture{};
    std::uint64_t opened_us{};
    std::uint32_t count{}, periods{}; // Capture totals already applied to value.
    std::uint32_t value{};            // Pulses, or microseconds between pulses.
    std::uint32_t shown{};            // Value of the last poll, which telemetry reports.
    bool used{}, open{};
};

struct Policy {
    std::uint16_t debounce_ms{}, low_ms{}, high_ms{};
    std::uint8_t period_mask{}; // CounterType 1

    /** @brief Low and high times need the pin level, so both edges. */
    [[nodiscard]] bool levels() const { return low_ms != 0 || high_ms != 0; }
};

/** Taken by the first initialize() that finds a counter pin and kept until restart, with the
 * counts between rescans; null without counter pins. */
std::unique_ptr<std::array<Channel, kCounters>> counters;
Policy policy{};
const Settings* options{};
const TimeService* time_source{};
std::uint32_t day{}; // Local day of the last poll with a valid clock; 0 before the first.
bool loaded{}, dirty{}, rising{};

[[nodiscard]] bool option(const std::uint16_t index) {
    std::uint8_t value{};
    return options != nullptr && options->option(index, value) && value != 0;
}

/** @brief Returns the counters; only after a check that they exist. */
[[nodiscard]] std::array<Channel, kCounters>& channels() {
    return *counters;
}

[[nodiscard]] bool any_used() {
    if (!counters)
        return false;
    for (const auto& channel : *counters)
        if (channel.used)
            return true;
    return false;
}

[[nodiscard]] bool measures_period(const std::size_t index) {
    return ((policy.period_mask >> index) & 1U) != 0;
}

/** @brief Types (1), then debounce, low and high milliseconds (2 each). */
constexpr RecordSpec kPolicySpec{"/.newmota/counter", {'N', 'M', 'C', 'T'}, 1, RecordClass::config,
    7, [](const std::uint8_t* const payload, std::size_t, void*) {
        return payload[0] < (1U << kCounters) && get_le(payload + 1, 2) <= kMaximumDebounceMs &&
               get_le(payload + 3, 2) <= kMaximumDebounceMs &&
               get_le(payload + 5, 2) <= kMaximumDebounceMs;
    }};
/** @brief The types of the values (1), then one value of 4 bytes for each counter. */
constexpr RecordSpec kTotalSpec{
    "/.newmota/counter-total", {'N', 'M', 'C', 'V'}, 1, RecordClass::values, 1 + 4 * kCounters};
OwnedRecord policy_file{kPolicySpec};
OwnedRecord total_file{kTotalSpec};

void load() {
    RecordBuffer<kPolicySpec.payload_size> settings;
    if (policy_file.load(settings)) {
        const auto* const payload = settings.payload();
        policy.period_mask = payload[0];
        policy.debounce_ms = static_cast<std::uint16_t>(get_le(payload + 1, 2));
        policy.low_ms = static_cast<std::uint16_t>(get_le(payload + 3, 2));
        policy.high_ms = static_cast<std::uint16_t>(get_le(payload + 5, 2));
    }
    RecordBuffer<kTotalSpec.payload_size> totals;
    if (total_file.load(totals)) {
        // Pulses are no microseconds: a value counts only for the type it was saved with.
        const auto changed = totals.payload()[0] ^ policy.period_mask;
        for (std::size_t i = 0; i < kCounters; ++i)
            if (((changed >> i) & 1U) == 0)
                channels()[i].value = get_le(totals.payload() + 1 + 4 * i, 4);
    }
    loaded = true;
}

void store_policy() {
    RecordBuffer<kPolicySpec.payload_size> buffer;
    auto* const payload = buffer.payload();
    payload[0] = policy.period_mask;
    put_le(payload + 1, policy.debounce_ms, 2);
    put_le(payload + 3, policy.low_ms, 2);
    put_le(payload + 5, policy.high_ms, 2);
    if (!policy_file.save(buffer))
        AddLog(LogLevel::error, "CNT: save failed");
}

void store_values() {
    store_policy(); // A backup of the values needs their types, also those never changed.
    RecordBuffer<kTotalSpec.payload_size> buffer;
    buffer.payload()[0] = policy.period_mask;
    for (std::size_t i = 0; i < kCounters; ++i)
        put_le(buffer.payload() + 1 + 4 * i, channels()[i].value, 4);
    if (total_file.save(buffer))
        dirty = false;
    else
        AddLog(LogLevel::error, "CNT: save failed");
}

/** @brief Moves what the capture recorded since the last call into the value. */
void sync(const std::size_t index) {
    auto& channel = channels()[index];
    edges::Snapshot snapshot{};
    if (!channel.open || edges::snapshot(channel.capture, snapshot) != edges::Result::success)
        return;
    const auto pulses = snapshot.count - channel.count;
    const bool period = snapshot.period_count != channel.periods;
    channel.count = snapshot.count;
    channel.periods = snapshot.period_count;
    if (!measures_period(index)) {
        channel.value += pulses;
        dirty |= pulses != 0;
        return;
    }
    const auto previous = channel.value;
    if (period && snapshot.last_period_us != 0)
        channel.value = snapshot.last_period_us;
    const auto since = snapshot.seen ? snapshot.last_edge_us : channel.opened_us;
    const auto now = platform::edge_capture::monotonic_microseconds();
    if (now > since && now - since > kStalledPeriodUs)
        channel.value = kStalledPeriodUs;
    dirty |= channel.value != previous;
}

void close(const std::size_t index) {
    auto& channel = channels()[index];
    if (!channel.open)
        return;
    sync(index);
    if (edges::close(channel.capture) != edges::Result::success)
        AddLog(LogLevel::error, "CNT: counter %u close failed", unsigned(index + 1));
    channel.open = false;
}

[[nodiscard]] edges::Result open(const std::size_t index) {
    auto& channel = channels()[index];
    edges::Configuration config{};
    config.pin = channel.pin;
    config.pull = channel.pull;
    config.minimum_interval_us = policy.debounce_ms * 1000U;
    if (policy.levels()) {
        config.edge = platform::edge_capture::Edge::both;
        config.level_filter = true;
        config.count_rising = rising;
        config.minimum_low_us = policy.low_ms * 1000U;
        config.minimum_high_us = policy.high_ms * 1000U;
    }
    const auto result = edges::open(config, channel.capture);
    channel.open = result == edges::Result::success;
    channel.count = channel.periods = 0;
    channel.opened_us = platform::edge_capture::monotonic_microseconds();
    return result;
}

/** @brief Restarts every capture with the current policy.
 * @return The first failure; such a counter does not count.
 */
edges::Result reopen() {
    rising = option(159); // SetOption159 - (Counter) Count on both rising and falling edges
    auto failure = edges::Result::success;
    for (std::size_t i = 0; i < kCounters; ++i) {
        if (!channels()[i].used)
            continue;
        close(i);
        const auto result = open(i);
        if (result == edges::Result::success)
            continue;
        if (failure == edges::Result::success)
            failure = result;
        AddLog(LogLevel::error, "CNT: counter %u on GPIO%u failed (%u)", unsigned(i + 1),
            unsigned(channels()[i].pin.value()), unsigned(result));
    }
    return failure;
}

void reset() {
    if (!counters)
        return;
    save();
    for (std::size_t i = 0; i < kCounters; ++i) {
        close(i);
        channels()[i].used = false;
    }
}

void initialize(std::uint32_t, const Hardware* hardware) {
    if (hardware == nullptr)
        return;
    if (!counters) {
        bool configured = false;
        for (std::uint8_t i = 1; i <= kCounters; ++i)
            configured = configured || hardware->find_function(PinRole::counter, i) != nullptr;
        if (!configured)
            return;
        counters.reset(new (std::nothrow) std::array<Channel, kCounters>{});
        if (!counters) {
            AddLog(LogLevel::error, "CNT: counter allocation failed");
            return;
        }
    }
    for (std::size_t i = 0; i < kCounters; ++i) {
        const auto* const binding =
            hardware->find_function(PinRole::counter, static_cast<std::uint8_t>(i + 1));
        if (binding == nullptr)
            continue;
        const bool no_pull =
            (binding->modifiers & static_cast<std::uint8_t>(PinModifier::no_pull)) != 0;
        channels()[i].pin = binding->pin;
        channels()[i].pull = no_pull ? platform::GpioPull::none : platform::GpioPull::up;
        channels()[i].used = true;
    }
    if (!any_used())
        return;
    if (!loaded)
        load();
    for (auto& channel : channels())
        channel.shown = channel.value;
    (void)reopen();
}

void poll(const std::uint32_t now) {
    if (!any_used())
        return;
    if (policy.levels() && rising != option(159))
        (void)reopen();
    for (std::size_t i = 0; i < kCounters; ++i) {
        sync(i);
        channels()[i].shown = channels()[i].value;
    }
    // As in Tasmota, pulses alone cause a save only at local midnight, to spare the flash.
    const auto time = time_source->snapshot(now);
    if (!time.valid)
        return;
    const auto today = time.local_seconds / 86400U;
    if (day != 0 && today != day)
        save();
    day = today;
}

bool visit_readings(const SensorReadingVisitor visitor, void* context) {
    if (!counters)
        return true;
    for (std::size_t i = 0; i < kCounters; ++i) {
        if (!channels()[i].used)
            continue;
        SensorReading reading{"COUNTER", kFields[i],
            measures_period(i) ? SensorQuantity::pulse_period : SensorQuantity::pulses,
            static_cast<std::int32_t>(channels()[i].shown)};
        reading.no_history = true;
        reading.own_unit = measures_period(i);
        if (!visitor(context, reading))
            return false;
    }
    return true;
}

/** @brief Sets one debounce time; the old one stays when a counter cannot apply it. */
[[nodiscard]] CommandStatus debounce_command(const CommandRequest& request, const char* const name,
    std::uint16_t& setting, CommandOutput& output) {
    std::uint32_t value{};
    if (!request.is_query()) {
        if (!support::parse_unsigned_decimal(request.payload, kMaximumDebounceMs, value))
            return CommandStatus::invalid;
        const auto previous = setting;
        if (value != previous) {
            setting = static_cast<std::uint16_t>(value);
            const auto result = reopen();
            if (result != edges::Result::success) {
                // Only low and high times need both edges.
                const bool both_edges = result == edges::Result::unsupported && policy.levels();
                setting = previous;
                if (reopen() != edges::Result::success || !both_edges)
                    return CommandStatus::failed;
                return output.format("{\"%s\":\"Both edges unsupported\"}", name)
                           ? CommandStatus::handled
                           : CommandStatus::failed;
            }
            store_policy();
        }
    }
    return output.format("{\"%s\":%u}", name, unsigned(setting)) ? CommandStatus::handled
                                                                 : CommandStatus::failed;
}

[[nodiscard]] CommandStatus value_command(
    const CommandRequest& request, const std::size_t index, CommandOutput& output) {
    if (!request.is_query()) {
        auto text = request.payload;
        const bool minus = !text.empty() && text.front() == '-';
        const bool add = minus || (!text.empty() && text.front() == '+');
        if (add)
            text.remove_prefix(1);
        std::uint32_t value{};
        if (!channels()[index].used || !support::parse_unsigned_decimal(text, UINT32_MAX, value))
            return CommandStatus::invalid;
        if (minus)
            value = 0U - value;
        (void)write(index, add, value);
        store_values();
    }
    sync(index);
    return output.format("{\"Counter%u\":%lu}", unsigned(index + 1),
               static_cast<unsigned long>(channels()[index].value))
               ? CommandStatus::handled
               : CommandStatus::failed;
}

[[nodiscard]] CommandStatus type_command(
    const CommandRequest& request, const std::size_t index, CommandOutput& output) {
    if (!request.is_query()) {
        std::uint32_t type{};
        if (!channels()[index].used || !support::parse_unsigned_decimal(request.payload, 1, type))
            return CommandStatus::invalid;
        sync(index);
        policy.period_mask =
            static_cast<std::uint8_t>((policy.period_mask & ~(1U << index)) | (type << index));
        channels()[index].value = channels()[index].shown = 0;
        store_values();
    }
    return output.format(
               "{\"CounterType%u\":%u}", unsigned(index + 1), unsigned(measures_period(index)))
               ? CommandStatus::handled
               : CommandStatus::failed;
}
} // namespace

void bind(const Settings& settings, const TimeService& time) {
    options = &settings;
    time_source = &time;
}

bool read(const std::size_t index, std::uint32_t& value) {
    if (index >= kCounters || !counters || !channels()[index].used)
        return false;
    sync(index);
    value = channels()[index].value;
    return true;
}

bool write(const std::size_t index, const bool add, std::uint32_t& value) {
    if (index >= kCounters || !counters || !channels()[index].used)
        return false;
    sync(index);
    auto& channel = channels()[index];
    value = channel.value = add ? channel.value + value : value;
    channel.shown = channel.value;
    dirty = true;
    return true;
}

bool restarts_after_telemetry() {
    return option(79); // SetOption79 - (Counter) Reset counters at TelePeriod time
}

void telemetry_accepted() {
    if (!counters || !restarts_after_telemetry())
        return;
    for (std::size_t i = 0; i < kCounters; ++i) {
        auto& channel = channels()[i];
        if (!channel.used || channel.shown == 0)
            continue;
        // Pulses since the published poll stay counted.
        channel.value = measures_period(i) ? 0 : channel.value - channel.shown;
        channel.shown = 0;
        dirty = true;
    }
}

bool save() {
    if (!counters)
        return true;
    for (std::size_t i = 0; i < kCounters; ++i)
        sync(i);
    if (dirty)
        store_values();
    return !dirty;
}

#define NEWMOTA_COUNTER_COMMANDS(X)                                                                \
    X(CounterDebounce)                                                                             \
    X(CounterDebounceLow)                                                                          \
    X(CounterDebounceHigh)                                                                         \
    X(CounterType)                                                                                 \
    X(Counter)

NEWMOTA_LISTED_COMMAND_TABLE(CounterCommand, kCounterCommands, NEWMOTA_COUNTER_COMMANDS);

CommandStatus command(const CommandRequest& request, CommandOutput& output) {
    if (!any_used())
        return CommandStatus::unknown;
    using Command = CounterCommand;
    const auto command = find_command<Command>(kCounterCommands, request.name);
    const char* const name = command_table_name(kCounterCommands, command);
    switch (command) {
    case Command::CounterDebounce:
        return debounce_command(request, name, policy.debounce_ms, output);
    case Command::CounterDebounceLow:
        return debounce_command(request, name, policy.low_ms, output);
    case Command::CounterDebounceHigh:
        return debounce_command(request, name, policy.high_ms, output);
    case Command::CounterType:
    case Command::Counter:
        break;
    case Command::count_:
        return CommandStatus::unknown;
    }
    const bool type = command == Command::CounterType;
    const std::size_t number = request.index;
    if (number < 1 || number > kCounters)
        return CommandStatus::invalid;
    return type ? type_command(request, number - 1, output)
                : value_command(request, number - 1, output);
}
} // namespace newmota::counter

namespace newmota {
extern const SensorDriverHooks counter_driver{
    counter::reset, counter::initialize, counter::poll, counter::visit_readings};
} // namespace newmota
