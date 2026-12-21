/*
  infrared.cpp - Infrared remote transmitter and receiver

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file infrared.cpp
 * @brief Infrared remote transmitter and receiver.
 */

#include "drivers/gpio/infrared.h"
#include "core/hardware/runtime_pin_claims.h"
#include "core/message/message.h"
#include "drivers/gpio/edge_capture_service.h"
#include "drivers/gpio/ir_protocol.h"
#include "newmota/log.h"
#include "newmota/platform/platform.h"
#include "newmota/platform/pwm.h"
#include "services/settings/settings.h"
#include "support/json.h"
#include "support/number.h"
#include "support/text.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <new>

namespace newmota::ir {
namespace {
using platform::edge_capture::monotonic_microseconds;
constexpr unsigned kCapacity = USE_IR_FULL ? CanonicalMessage::kPayloadCapacity + 1 : 160;

struct Receiver {
    edges::RawInput input;
    std::uint16_t consumed{};
    bool dropping{};
    std::uint32_t last_ms{};
    Code previous{};
};

struct Transmission {
    Frame frame;
    Code code;
    unsigned channel{}, frequency{}, remaining{}, period{};
    std::uint64_t next_us{};
    platform::PwmHandle carrier;
};

PinId pins[4];
Transmission* tx{};
Receiver receivers[2];
bool enabled{true};
char* event{};

void discard() {
    for (auto& rx : receivers) {
        rx.input.discard();
        rx.consumed = 0;
        rx.previous = {};
        rx.dropping = true;
    }
}

std::uint32_t reverse_bits_in_bytes(std::uint32_t x) {
    x = ((x & 0x55555555U) << 1) | ((x >> 1) & 0x55555555U);
    x = ((x & 0x33333333U) << 2) | ((x >> 2) & 0x33333333U);
    return ((x & 0x0F0F0F0FU) << 4) | ((x >> 4) & 0x0F0F0F0FU);
}

bool scalar(std::string_view text, std::uint32_t& result) {
    const bool hex = support::ascii_iequals(text.substr(0, 2), "0x");
    if (hex)
        text.remove_prefix(2);
    if (text.empty())
        return false;
    const auto* end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, result, hex ? 16 : 10);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool parse_json(std::string_view text, Transmission& out) {
    using namespace support;
    JsonToken tokens[28]{};
    JsonReader json{text, tokens, 28};
    std::size_t root{};
    if (!json.parse(root) || tokens[root].kind != JsonKind::object)
        return false;

    enum Field {
        protocol,
        bits,
        data,
        lsb,
        repeat,
        channel,
        frequency,
        raw,
        info,
        hash,
        omitted,
        count
    };

    constexpr std::string_view keys[]{"Protocol", "Bits", "Data", "DataLSB", "Repeat", "Channel",
        "Frequency", "RawData", "RawDataInfo", "Hash", "RawDataOmitted"};
    std::size_t fields[count]{};
    for (auto k = json.first(root); k < json.token_count();) {
        unsigned key{};
        while (key < count && !ascii_iequals(json.text(k), keys[key]))
            ++key;
        if (key == count || fields[key])
            return false;
        fields[key] = json.next(root, k);
        k = json.next(root, fields[key]);
    }
    std::uint32_t ch = 1, hz = 38000, extra{}, width{};
    if ((fields[channel] && !json_decimal(json, fields[channel], 4, ch)) || !ch ||
        (fields[repeat] && !json_decimal(json, fields[repeat], 19, extra)) ||
        (fields[frequency] && !json_decimal(json, fields[frequency], 60000, hz)))
        return false;
    out.channel = ch;
    out.remaining = extra + 1;
    if (fields[protocol] && tokens[fields[protocol]].kind != JsonKind::string)
        return false;
    const auto name = json.text(fields[protocol]);
    if (!fields[protocol] || ascii_iequals(name, "UNKNOWN")) {
        out.frequency = hz;
        return tokens[fields[raw]].kind == JsonKind::string &&
               parse_raw(json.text(fields[raw]), out.frame);
    }
    const auto value = fields[data] ? fields[data] : fields[lsb];
    std::uint32_t number{};
    if (!value || fields[frequency] || !json_decimal(json, fields[bits], 32, width) ||
        (tokens[value].kind != JsonKind::number && tokens[value].kind != JsonKind::string) ||
        !scalar(json.text(value), number))
        return false;
    for (const auto& p : protocols) {
        if (!ascii_iequals(name, p.name))
            continue;
        out.code = {&p, width, fields[data] ? number : reverse_bits_in_bytes(number)};
        out.frequency = p.frequency;
        out.period = p.period;
        out.remaining = std::max<unsigned>(out.remaining, p.minimum_frames);
        return encode(out.frame, out.code);
    }
    return false;
}

bool parse(const CommandRequest& request, Transmission& out) {
    auto text = support::trim_ascii(request.payload);
    if (text.empty() || !request.index || request.index > 20)
        return false;
    out.code = {};
    out.period = 0;
    out.remaining = 1;
    out.channel = 1;
    if (text.front() == '{') {
        if (!parse_json(text, out))
            return false;
    } else {
        const auto comma = text.find(',');
        std::uint32_t hz{};
        if (comma == text.npos ||
            !support::parse_unsigned_decimal(
                support::trim_ascii(text.substr(0, comma)), 60000, hz) ||
            !parse_raw(text.substr(comma + 1), out.frame))
            return false;
        out.frequency = hz;
    }
    if (!pins[out.channel - 1].valid() || out.frequency < 20000)
        return false;
    out.remaining = std::max<unsigned>(request.index, out.remaining);
    unsigned total{};
    for (unsigned i = 0; i < out.frame.count; ++i)
        total += out.frame.us[i];
    out.period = std::max(out.period, total + 10000U);
    return total <= kMaxFrameUs && total + (out.remaining - 1) * out.period <= 1500000;
}

bool gate(bool mark) {
    const platform::PwmDutyUpdate update{tx->carrier, static_cast<std::uint16_t>(mark ? 21845 : 0)};
    platform::PwmOperationResult result{};
    return platform::pwm_write_batch(&update, 1, &result) == platform::PwmResult::success &&
           result.result == platform::PwmResult::success;
}

/** @brief Use absolute edge deadlines to account for PWM register writes. Leave gaps to poll(). */
bool send_frame() {
    const auto start = monotonic_microseconds();
    auto deadline = start;
    bool ok = true;
    for (unsigned i = 0; ok && i < tx->frame.count; ++i) {
        ok = gate(!(i & 1U));
        deadline += tx->frame.us[i];
        const auto now = monotonic_microseconds();
        if (now >= deadline)
            ok = false;
        if (ok)
            edges::hold(static_cast<unsigned>(deadline - now));
    }
    ok = gate(false) && ok;
    if (ok && --tx->remaining) {
        tx->next_us = start + tx->period;
        if (tx->code.protocol && tx->code.protocol->repeat_space) {
            tx->code.repeat = true;
            (void)encode(tx->frame, tx->code);
        }
        return true;
    }
    ok = platform::pwm_release(tx->carrier) == platform::PwmResult::success && ok;
    tx->carrier = {};
    discard();
    return platform::gpio_configure_output(pins[tx->channel - 1], false) ==
               platform::GpioResult::success &&
           ok;
}

bool start() {
    using namespace platform;
    const auto pin = pins[tx->channel - 1];
    const PwmRequest request{{PwmOutputOwner::infrared, static_cast<std::uint16_t>(tx->channel)},
        pin, tx->frequency, 20000, 3, false, 0};
    PwmPlanToken plan{};
    PwmRequestResult allocation{};
    if (pwm_prepare(&request, 1, plan, &allocation) != PwmResult::success ||
        allocation.result != PwmResult::success ||
        pwm_activate(plan, &allocation, 1) != PwmResult::success ||
        allocation.result != PwmResult::success) {
        (void)gpio_configure_output(pin, false);
        AddLog(LogLevel::error, "IR: PWM unavailable on channel %u", tx->channel);
        return false;
    }
    tx->carrier = allocation.handle;
    return send_frame();
}

#if USE_IR_FULL
/** @brief Keep the scalar report intact when a complete raw replay would not fit. */
void append_raw(unsigned offset, const RawView& frame) {
    constexpr char prefix[] = ",\"RawData\":\"";
    auto* out = event + offset;
    std::memcpy(out, prefix, sizeof(prefix) - 1);
    const auto pos = offset + sizeof(prefix) - 1;
    const auto size = compact(frame, event + pos, kCapacity - pos);
    if (size) {
        const auto left = kCapacity - pos - size;
        const unsigned n = frame.count;
        const int length =
            std::snprintf(event + pos + size, left, "\",\"RawDataInfo\":[%u,%u,0]}}", n, n);
        if (length > 0 && static_cast<unsigned>(length) < left)
            return;
    }
    std::strcpy(out, ",\"RawDataOmitted\":true}}");
}
#endif

bool report(Receiver& rx, unsigned channel, const RawView& frame, std::uint32_t now,
    const Settings& settings) {
    auto code = decode(frame);
    if (code.repeat) {
        if (rx.previous.protocol != code.protocol || now - rx.last_ms > 160)
            return false;
        code = rx.previous;
        code.repeat = true;
    }
    rx.previous = code;
    rx.last_ms = now;
    if (!code.protocol) {
        std::uint8_t threshold{};
        (void)settings.option(38, threshold);
        if (frame.count + 1U < std::max<unsigned>(6, threshold))
            return false;
        code.bits = (frame.count + 1U) / 2;
        code.data = fingerprint(frame);
    }
    std::uint8_t decimal{};
    (void)settings.option(29, decimal);
    char value[48];
    if (decimal)
        std::snprintf(value, sizeof(value), "%u", static_cast<unsigned>(code.data));
    else if (code.protocol)
        std::snprintf(value, sizeof(value), "\"0x%X\",\"DataLSB\":\"0x%X\"",
            static_cast<unsigned>(code.data),
            static_cast<unsigned>(reverse_bits_in_bytes(code.data)));
    else
        std::snprintf(value, sizeof(value), "\"0x%08X\"", static_cast<unsigned>(code.data));
    const int size = std::snprintf(event, kCapacity,
        "{\"IrReceived\":{\"Protocol\":\"%s\",\"Bits\":%u,\"%s\":%s,\"Repeat\":%u,\"Channel\":%u}}",
        code.protocol ? code.protocol->name : "UNKNOWN", code.bits, code.protocol ? "Data" : "Hash",
        value, static_cast<unsigned>(code.repeat), channel);
    if (size < 2 || static_cast<unsigned>(size) >= kCapacity)
        return false;
#if USE_IR_FULL
    std::uint8_t raw{};
    if (settings.option(58, raw) && raw)
        append_raw(static_cast<unsigned>(size) - 2, frame);
#endif
    return true;
}

/** @brief Active-low demodulators end a frame on a long high space, including elapsed idle. */
bool receive(Receiver& rx, unsigned channel, std::uint32_t now, const Settings& settings) {
    const auto view = rx.input.read(rx.consumed);
    rx.consumed = 0;
    if (view.lost) {
        rx.dropping = true;
        rx.previous = {};
        return false;
    }
    // After losing phase the first level is unknown until another edge. A quiet
    // interval also clears the discard state when the sender has already stopped.
    if (!view.count) {
        if (rx.dropping && edges::idle_level(view, view.first_high, kIdleUs))
            rx.dropping = false;
        return false;
    }
    const bool idle = edges::idle_level(view, true, kIdleUs);
    if (view.first_high && view[0] >= kIdleUs)
        rx.dropping = false;
    for (;;) {
        const auto frame = next_frame(view, idle, rx.consumed);
        if (!frame.count)
            return false;
        if (!rx.dropping && report(rx, channel, frame, now, settings))
            return true;
        rx.dropping = false;
    }
}
} // namespace

void initialize(const Hardware& hardware) {
    for (std::uint8_t channel = 1; channel <= 4; ++channel) {
        const auto* pin = hardware.find_function(PinRole::ir_send, channel);
        if (!pin)
            continue;
        if (!tx)
            tx = new (std::nothrow) Transmission{};
        const runtime_pins::Owner owner{runtime_pins::OwnerKind::ir_send, channel};
        if (tx && runtime_pins::claim(owner, &pin->pin, 1)) {
            if (platform::gpio_configure_output(pin->pin, false) == platform::GpioResult::success) {
                pins[channel - 1] = pin->pin;
                continue;
            }
            runtime_pins::release(owner);
        }
        AddLog(LogLevel::error, "IR: TX%u unavailable", unsigned(channel));
    }
    for (std::uint8_t channel = 1; channel <= 2; ++channel) {
        const auto* pin = hardware.find_function(PinRole::ir_receive, channel);
        if (!pin)
            continue;
        if (!NEWMOTA_GPIO_BOTH_EDGES) {
            AddLog(LogLevel::error, "IR: RX%u unsupported", unsigned(channel));
            continue;
        }
        auto& rx = receivers[channel - 1];
        if (rx.input.open(pin->pin, 256) == edges::Result::success) {
            if (!event)
                event = new (std::nothrow) char[kCapacity];
            if (event)
                continue;
            rx.input.close();
        }
        AddLog(LogLevel::error, "IR: RX%u unavailable", unsigned(channel));
    }
}

const char* poll(std::uint32_t now, const Settings& settings) {
    if (tx && tx->carrier.valid()) {
        if (monotonic_microseconds() >= tx->next_us && !send_frame())
            AddLog(LogLevel::error, "IR: repeat failed");
        return nullptr;
    }
    if (!NEWMOTA_GPIO_BOTH_EDGES || !enabled || !event)
        return nullptr;
    static unsigned next{};
    for (unsigned i = 0; i < 2; ++i) {
        const auto index = next;
        next ^= 1U;
        if (receivers[index].input && receive(receivers[index], index + 1, now, settings))
            return event;
    }
    return nullptr;
}

#define NEWMOTA_IR_COMMANDS(X) X(IRSend) X(IrReceiveEnable)
NEWMOTA_LISTED_COMMAND_TABLE(IrCommand, kIrCommands, NEWMOTA_IR_COMMANDS);

CommandStatus command(const CommandRequest& request, CommandOutput& output) {
    const auto cmd = find_command<IrCommand>(kIrCommands, request.name);
    if (cmd == IrCommand::IRSend && tx) {
        if (tx->carrier.valid())
            return output.write("{\"IRSend\":\"Busy\"}") ? CommandStatus::handled
                                                         : CommandStatus::failed;
        if (!parse(request, *tx))
            return CommandStatus::invalid;
        return start() && output.write("{\"IRSend\":\"Done\"}") ? CommandStatus::handled
                                                                : CommandStatus::failed;
    }
    if (cmd != IrCommand::IrReceiveEnable || !event)
        return CommandStatus::unknown;
    if (!request.is_query()) {
        const auto state = parse_command_state(request.payload);
        if (state == CommandState::invalid)
            return CommandStatus::invalid;
        const bool wanted = state == CommandState::toggle ? !enabled : state == CommandState::on;
        if (wanted != enabled) {
            discard();
            enabled = wanted;
        }
    }
    return output.format("{\"IrReceiveEnable\":\"%s\"}", enabled ? "ON" : "OFF")
               ? CommandStatus::handled
               : CommandStatus::failed;
}
} // namespace newmota::ir
