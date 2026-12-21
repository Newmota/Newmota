/*
  rc_switch.cpp - Fixed-code RF remote transmitter and receiver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Command conventions from Tasmota xdrv_17_rcswitch.ino,
  Copyright (C) 2021 Theo Arends, GPL version 3 or later.
*/

/** @file rc_switch.cpp
 * @brief Fixed-code RF remote transmitter and receiver.
 */

#include "drivers/gpio/rc_switch.h"
#include "core/hardware/runtime_pin_claims.h"
#include "core/storage/driver_settings_file.h"
#include "drivers/gpio/edge_capture_service.h"
#include "drivers/gpio/rc_protocol.h"
#include "newmota/log.h"
#include "newmota/platform/platform.h"
#include "services/settings/settings.h"
#include "support/json.h"
#include "support/number.h"
#include "support/text.h"

#include <algorithm>
#include <charconv>
#include <cstdio>

namespace newmota::rc_switch {
namespace {
constexpr auto kSupported = [] {
    std::uint64_t mask{};
    for (const auto& row : protocols)
        mask |= row.bit();
    return mask;
}();
constexpr auto kIdleUs = [] {
    unsigned longest{};
    for (const auto& row : protocols)
        if (row.gap_units() > longest)
            longest = row.gap_units();
    return longest * kMaxPulse + 1;
}();
/** @brief Longest usual loop pass: a 10 ms tick on ESP plus the work of the other services. */
constexpr unsigned kLoopPassUs = 15000;
constexpr DriverSettingsSpec kSpec{{"/.newmota/rf.a", "/.newmota/rf.b"}, {'N', 'M', 'R', 'F'}, 1,
    10, [](const std::uint8_t* p) { return p[9] != 0 || p[8] >= 10; }};

std::uint64_t enabled{kSupported};
unsigned timeout_ms{1000};
PinId tx;
edges::RawInput rx;
std::uint16_t consumed{};
std::uint32_t last_report{};
bool reported{};

struct Transmission {
    const Protocol* row{};
    std::uint64_t data{};
    unsigned bits{}, repeat{}, unit{};
    std::uint64_t gap_start{};
};

Transmission pending;

void encode(std::uint8_t* payload, std::uint64_t mask, unsigned timeout) {
    for (unsigned i = 0; i < 8; ++i)
        payload[i] = static_cast<std::uint8_t>(mask >> (8 * i));
    payload[8] = static_cast<std::uint8_t>(timeout);
    payload[9] = static_cast<std::uint8_t>(timeout >> 8);
}

const Protocol* protocol(std::uint64_t id) {
    for (const auto& row : protocols)
        if (row.id == id)
            return &row;
    return nullptr;
}

bool number(std::string_view text, std::uint64_t& value) {
    text = support::trim_ascii(text);
    const bool hex = support::ascii_iequals(text.substr(0, 2), "0x");
    if (hex)
        text.remove_prefix(2);
    if (text.empty())
        return false;
    const auto* end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value, hex ? 16 : 10);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool parse(std::string_view text, Transmission& out) {
    text = support::trim_ascii(text);
    if (text.empty())
        return false;
    std::uint64_t fields[5]{};
    if (text.front() == '{') {
        constexpr std::string_view keys[]{"Data", "Bits", "Protocol", "Repeat", "Pulse"};
        support::JsonToken tokens[11]{};
        support::JsonReader json{text, tokens, 11};
        std::size_t root{};
        if (!json.parse(root) || tokens[root].kind != support::JsonKind::object)
            return false;
        unsigned seen{};
        for (auto k = json.first(root); k < json.token_count();) {
            unsigned i{};
            while (i < 5 && !support::ascii_iequals(keys[i], json.text(k)))
                ++i;
            const auto v = json.next(root, k);
            if (i == 5 || (seen & (1U << i)) || v >= json.token_count() ||
                (tokens[v].kind != support::JsonKind::number &&
                    tokens[v].kind != support::JsonKind::string) ||
                !number(json.text(v), fields[i]))
                return false;
            seen |= 1U << i;
            k = json.next(root, v);
        }
    } else {
        for (unsigned i = 0; !text.empty(); ++i) {
            const auto end = std::min(text.find_first_of(", "), text.size());
            if (i >= 5 || !number(text.substr(0, end), fields[i]))
                return false;
            text.remove_prefix(end);
            text.remove_prefix(std::min(text.find_first_not_of(", "), text.size()));
        }
    }
    constexpr std::uint64_t defaults[]{0, 24, 1, 10, 0};
    for (unsigned i = 0; i < 5; ++i)
        if (!fields[i])
            fields[i] = defaults[i];
    const auto [data, bits, id, repeat, pulse] = fields;
    const auto* row = protocol(id);
    if (!row || !data || bits > 64 || (bits < 64 && (data >> bits)) || repeat > 20 ||
        pulse > UINT32_MAX)
        return false;
    const auto unit = pulse ? static_cast<unsigned>(pulse) : row->unit;
    if (!row->accepts(unit))
        return false;
    const auto frame =
        unit * (row->sync.first + row->sync.second + bits * (row->zero.first + row->zero.second));
    const auto leading = row->inverted ? 0U : unit * row->sync.first;
    if (frame + leading > 150000 || frame * repeat + leading > 1500000)
        return false;
    out = {row, data, static_cast<unsigned>(bits), static_cast<unsigned>(repeat), unit};
    return true;
}

/** @brief Sends one frame and leaves the line low. A repeat waits for the rest of its sync gap. */
bool send_frame() {
    const auto& row = *pending.row;
    auto segment = [](bool high, unsigned units) {
        if (platform::gpio_write(tx, high) != platform::GpioResult::success)
            return false;
        edges::hold(units * pending.unit);
        return true;
    };
    auto pair = [&](Pair p) {
        return segment(!row.inverted, p.first) && segment(row.inverted, p.second);
    };
    // Normal frames need a mark before the first sync. Subsequent frames use the
    // preceding frame's closing mark. Count the loop's work towards the low time.
    bool ok = true;
    if (!pending.gap_start && !row.inverted)
        ok = segment(true, row.sync.first);
    const auto gap = pending.unit * row.gap_units();
    if (ok)
        ok = platform::gpio_write(tx, false) == platform::GpioResult::success;
    if (ok) {
        const auto elapsed =
            pending.gap_start ? platform::edge_capture::monotonic_microseconds() - pending.gap_start
                              : 0;
        if (elapsed < gap)
            edges::hold(gap - static_cast<unsigned>(elapsed));
        if (row.inverted)
            ok = segment(true, row.sync.second);
    }
    for (unsigned i = pending.bits; ok && i; --i)
        ok = pair((pending.data >> (i - 1)) & 1U ? row.one : row.zero);
    if (ok && !row.inverted)
        ok = segment(true, row.sync.first);
    if (platform::gpio_write(tx, false) != platform::GpioResult::success)
        ok = false;
    if (ok && --pending.repeat)
        pending.gap_start = platform::edge_capture::monotonic_microseconds();
    else {
        pending.repeat = 0;
        if (NEWMOTA_GPIO_BOTH_EDGES) {
            rx.discard();
            consumed = 0;
        }
    }
    return ok;
}

/** @brief Leaves the sync gap to the application loop only when it outlasts a loop pass. */
bool transmit() {
    do {
        if (!send_frame())
            return false;
    } while (pending.repeat && pending.unit * pending.row->gap_units() < kLoopPassUs);
    return true;
}

bool receive(Code& code) {
    const auto view = rx.read(consumed);
    consumed = 0;
    if (!view.count)
        return false;
    const bool idle = edges::idle_low(view, kIdleUs);
    unsigned start = view.count;
    bool found{};
    for (unsigned i = view.first_high ? 1 : 0; i <= view.count; i += 2) {
        if (i == view.count ? !idle : view[i] < kMinGap)
            continue;
        if (start < i && !found)
            found = decode(view, start, i, enabled, code);
        start = i;
    }
    consumed = static_cast<std::uint16_t>(start);
    return found;
}
} // namespace

void initialize(const Hardware& hardware) {
    if (const auto* pin = hardware.find_function(PinRole::rf_send, 1)) {
        if (runtime_pins::claim({runtime_pins::OwnerKind::rf_send, 1}, &pin->pin, 1) &&
            platform::gpio_configure_output(pin->pin, false) == platform::GpioResult::success)
            tx = pin->pin;
        else
            AddLog(LogLevel::error, "RF: TX unavailable");
    }
    const auto* pin = hardware.find_function(PinRole::rf_receive, 1);
    if (!pin)
        return;
    if (!NEWMOTA_GPIO_BOTH_EDGES) {
        AddLog(LogLevel::error, "RF: RX unsupported");
        return;
    }
    const auto result = rx.open(pin->pin, 256);
    if (result != edges::Result::success) {
        AddLog(LogLevel::error, "RF: RX %s",
            result == edges::Result::unsupported ? "unsupported" : "busy or failed");
        return;
    }
    std::uint8_t payload[10]{};
    encode(payload, enabled, timeout_ms);
    (void)load_driver_settings(kSpec, payload);
    enabled = 0;
    for (unsigned i = 0; i < 8; ++i)
        enabled |= std::uint64_t(payload[i]) << (8 * i);
    enabled &= kSupported;
    timeout_ms = payload[8] | (unsigned(payload[9]) << 8);
}

const char* poll(std::uint32_t now, const Settings& settings) {
    if (pending.repeat) {
        if (!transmit())
            AddLog(LogLevel::error, "RF: TX failed");
        return nullptr;
    }
    if (!NEWMOTA_GPIO_BOTH_EDGES || !rx || !enabled)
        return nullptr;
    Code code{};
    if (!receive(code))
        return nullptr;
    if (reported && now - last_report < timeout_ms)
        return nullptr;
    last_report = now;
    reported = true;
    std::uint8_t decimal{};
    (void)settings.option(28, decimal);
    const auto data = support::digits(code.data, decimal ? 10 : 16, 0);
    static char event[96];
    std::snprintf(event, sizeof(event),
        "{\"RfReceived\":{\"Data\":%s%s%s,\"Bits\":%u,\"Protocol\":%u,\"Pulse\":%u}}",
        decimal ? "" : "\"0x", data.text, decimal ? "" : "\"", code.bits, code.protocol,
        code.pulse);
    return event;
}

#define NEWMOTA_RF_COMMANDS(X) X(RfSend) X(RfProtocol) X(RfTimeOut)
NEWMOTA_LISTED_COMMAND_TABLE(RfCommand, kRfCommands, NEWMOTA_RF_COMMANDS);

CommandStatus command(const CommandRequest& request, CommandOutput& output) {
    const auto cmd = find_command<RfCommand>(kRfCommands, request.name);
    if (cmd == RfCommand::RfSend) {
        if (!tx.valid())
            return CommandStatus::unknown;
        if (pending.repeat)
            return output.write("{\"RfSend\":\"Busy\"}") ? CommandStatus::handled
                                                         : CommandStatus::failed;
        if (!parse(request.payload, pending))
            return CommandStatus::invalid;
        return transmit() && output.write("{\"RfSend\":\"Done\"}") ? CommandStatus::handled
                                                                   : CommandStatus::failed;
    }
    if (!NEWMOTA_GPIO_BOTH_EDGES || !rx || cmd == RfCommand::count_)
        return CommandStatus::unknown;
    auto mask = enabled;
    auto timeout = timeout_ms;
    if (cmd == RfCommand::RfProtocol && request.has_index && !protocol(request.index))
        return CommandStatus::invalid;
    if (!request.is_query()) {
        std::uint64_t value{};
        if (cmd == RfCommand::RfProtocol && !request.has_index &&
            support::ascii_iequals(request.payload.substr(0, 1), "A"))
            mask = kSupported;
        else if (cmd == RfCommand::RfProtocol && request.has_index) {
            const auto state = parse_command_state(request.payload);
            if (state != CommandState::invalid)
                value = state == CommandState::on;
            else if (!number(request.payload, value))
                return CommandStatus::invalid;
            const auto bit = protocol(request.index)->bit();
            mask = value & 1U ? mask | bit : mask & ~bit;
        } else if (!number(request.payload, value))
            return CommandStatus::invalid;
        else if (cmd == RfCommand::RfTimeOut) {
            if (value < 10 || value > 65535)
                return CommandStatus::invalid;
            timeout = static_cast<unsigned>(value);
        } else
            mask = value & kSupported;
    }
    if (mask != enabled || timeout != timeout_ms) {
        std::uint8_t payload[10]{};
        encode(payload, mask, timeout);
        if (!save_driver_settings(kSpec, payload))
            return CommandStatus::failed;
        enabled = mask;
        timeout_ms = timeout;
        rx.discard();
        consumed = 0;
    }
    if (cmd == RfCommand::RfTimeOut)
        return output.format("{\"RfTimeOut\":%u}", timeout_ms) ? CommandStatus::handled
                                                               : CommandStatus::failed;
    bool first = true;
    bool ok = output.write("{\"RfProtocol\":\"");
    for (const auto& row : protocols)
        if (enabled & row.bit()) {
            ok = ok && output.format("%s%u", first ? "" : ",", row.id);
            first = false;
        }
    return ok && output.write(first ? "None Enabled\"}" : "\"}") ? CommandStatus::handled
                                                                 : CommandStatus::failed;
}
} // namespace newmota::rc_switch
