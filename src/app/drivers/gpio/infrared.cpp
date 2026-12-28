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
#if USE_IR_FULL
#include "drivers/gpio/ir_hvac.h"
#endif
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
#if USE_IR_FULL
    bool daikin_pending{};
    std::uint8_t daikin_first[hvac::kFirstBytes]{};
#endif
    std::uint32_t last_ms{};
    Code previous{};
};

struct Transmission {
    Frame frame;
    Code code;
    unsigned channel{}, frequency{}, remaining{}, period{};
    std::uint64_t next_us{};
    platform::PwmHandle carrier;
#if USE_IR_FULL
    hvac::State state;
#endif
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
#if USE_IR_FULL
        rx.daikin_pending = false;
#endif
        rx.dropping = true;
    }
}

std::uint64_t reverse_bits_in_bytes(std::uint64_t x) {
    x = ((x & 0x5555555555555555ULL) << 1) | ((x >> 1) & 0x5555555555555555ULL);
    x = ((x & 0x3333333333333333ULL) << 2) | ((x >> 2) & 0x3333333333333333ULL);
    return ((x & 0x0F0F0F0F0F0F0F0FULL) << 4) | ((x >> 4) & 0x0F0F0F0F0F0F0F0FULL);
}

bool scalar(std::string_view text, std::uint64_t& result) {
    const bool hex = support::ascii_iequals(text.substr(0, 2), "0x");
    if (hex)
        text.remove_prefix(2);
    if (text.empty())
        return false;
    const auto* end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, result, hex ? 16 : 10);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

/** @brief Kept out of parse() so its tokens never share the stack with IRHVAC's. */
[[gnu::noinline]] bool parse_json(std::string_view text, Transmission& out) {
    using namespace support;
    // FULL accepts the complete inner IrReceived object, including IRHVAC and SO58.
    constexpr unsigned kTokens = USE_IR_FULL ? 64 : 28;
    JsonToken tokens[kTokens]{};
    JsonReader json{text, tokens, kTokens};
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
#if USE_IR_FULL
        hvac_info,
#endif
        count
    };

    constexpr std::string_view keys[]{
        "Protocol",
        "Bits",
        "Data",
        "DataLSB",
        "Repeat",
        "Channel",
        "Frequency",
        "RawData",
        "RawDataInfo",
        "Hash",
        "RawDataOmitted",
#if USE_IR_FULL
        "IRHVAC",
#endif
    };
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
        (fields[protocol] && tokens[fields[protocol]].kind != JsonKind::string))
        return false;
    out.channel = ch;
    const auto name = json.text(fields[protocol]);
#if USE_IR_FULL
    out.state.type = hvac::protocol(name);
    if (out.state.type != hvac::Type::none) {
        // Like Tasmota's path for more than 64 bits: any full state, sent once.
        const auto value = fields[data] ? fields[data] : fields[lsb];
        out.frequency = 38000;
        return value && !fields[frequency] &&
               json_decimal(json, fields[bits], sizeof(out.state.bytes) * 8, width) &&
               (tokens[value].kind == JsonKind::string || tokens[value].kind == JsonKind::number) &&
               out.state.parse(json.text(value), !fields[data], width);
    }
#endif
    if ((fields[repeat] && !json_decimal(json, fields[repeat], 19, extra)) ||
        (fields[frequency] && !json_decimal(json, fields[frequency], 60000, hz)))
        return false;
    out.remaining = extra + 1;
    if (!fields[protocol] || ascii_iequals(name, "UNKNOWN")) {
        out.frequency = hz;
        return tokens[fields[raw]].kind == JsonKind::string &&
               parse_raw(json.text(fields[raw]), out.frame);
    }
    const auto value = fields[data] ? fields[data] : fields[lsb];
    std::uint64_t number{};
    if (!value || fields[frequency] || !json_decimal(json, fields[bits], 48, width) ||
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
    const unsigned minimum = request.index;
    if (text.empty() || !minimum || minimum > 20)
        return false;
    out.code = {};
#if USE_IR_FULL
    out.state.type = hvac::Type::none;
#endif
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
#if USE_IR_FULL
    if (out.state.type != hvac::Type::none)
        return true;
#endif
    out.remaining = std::max(minimum, out.remaining);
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

/** @brief Use absolute edge deadlines to account for PWM register writes. */
bool emit(std::uint64_t deadline) {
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
    return gate(false) && ok;
}

bool send_frame() {
#if USE_IR_FULL
    if (tx->state.type != hvac::Type::none)
        tx->state.encode(tx->frame, false);
#endif
    const auto start = monotonic_microseconds();
    bool ok = emit(start);
#if USE_IR_FULL
    if (ok && tx->state.type == hvac::Type::daikin160) {
        // The two sections form one message. Poll latency must not stretch this gap.
        const auto next = monotonic_microseconds() + hvac::kDaikinGapUs;
        tx->state.encode(tx->frame, true);
        const auto now = monotonic_microseconds();
        if (now < next)
            edges::hold(static_cast<unsigned>(next - now));
        ok = emit(next);
    }
#endif
    if (ok && --tx->remaining) {
        tx->next_us = start + tx->period;
        const auto* protocol = tx->code.protocol;
        if (protocol && !tx->code.repeat &&
            (protocol->repeat_space || protocol->headerless_repeat)) {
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
/** @brief Keep the decoded report intact when a complete raw replay would not fit. */
void append_raw(unsigned offset, const RawView& frame) {
    constexpr char prefix[] = ",\"RawData\":\"";
    constexpr char omitted[] = ",\"RawDataOmitted\":true}}";
    if (offset > kCapacity - sizeof(omitted))
        return;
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
    std::memcpy(out, omitted, sizeof(omitted));
}

/** @brief Adds Tasmota's decoded IRHVAC state after Repeat. */
bool report_hvac(const hvac::State& state, const RawView& frame, unsigned channel, bool raw) {
    char value[hvac::kStateText];
    state.format(value);
    const int head = std::snprintf(event, kCapacity,
        "{\"IrReceived\":{\"Protocol\":\"%s\",\"Bits\":%u,\"Data\":\"%s\","
        "\"Repeat\":0,\"IRHVAC\":",
        state.name(), state.size() * 8, value);
    if (head <= 0 || static_cast<unsigned>(head) >= kCapacity)
        return false;
    const unsigned length = state.climate().format(state, event + head, kCapacity - head);
    const unsigned size = head + length;
    const int tail = std::snprintf(event + size, kCapacity - size, ",\"Channel\":%u}}", channel);
    if (!length || tail <= 0 || static_cast<unsigned>(tail) >= kCapacity - size)
        return false;
    if (raw) {
        // Daikin sections cannot be replayed separately.
        append_raw(size + static_cast<unsigned>(tail) - 2,
            state.type == hvac::Type::daikin160 ? RawView{} : frame);
    }
    return true;
}
#endif

bool report(Receiver& rx, unsigned channel, const RawView& frame, std::uint32_t now,
    const Settings& settings) {
    auto code = decode(frame, now - rx.last_ms <= 160 ? rx.previous.protocol : nullptr);
    // NEC and LG share a data-less repeat. A headerless JVC repeat carries its own code.
    if (code.repeat && !code.bits) {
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
    char value[64];
    if (decimal)
        std::snprintf(value, sizeof(value), "%s", support::decimal(code.data).text);
    else if (code.protocol)
        std::snprintf(value, sizeof(value), "\"0x%s\",\"DataLSB\":\"0x%s\"",
            support::digits(code.data, 16, 0).text,
            support::digits(reverse_bits_in_bytes(code.data), 16, 0).text);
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
#if USE_IR_FULL
        rx.daikin_pending = false;
#endif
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
#if USE_IR_FULL
        if (!rx.dropping) {
            const bool pending = rx.daikin_pending;
            const unsigned gap = pending && view.first_high ? view[0] : 0;
            rx.daikin_pending = false;
            hvac::State state;
            const auto match = hvac::decode(frame, gap, pending ? rx.daikin_first : nullptr, state);
            if (match != hvac::Match::other) {
                rx.previous = {};
                rx.daikin_pending = match == hvac::Match::first;
                if (rx.daikin_pending)
                    std::memcpy(rx.daikin_first, state.bytes, sizeof(rx.daikin_first));
                // Leave the gap at the head of the next read even if it already ended.
                if (rx.daikin_pending && !view.high(rx.consumed))
                    --rx.consumed;
                if (match != hvac::Match::complete)
                    return false;
                std::uint8_t raw{};
                return report_hvac(state, frame, channel, settings.option(58, raw) && raw);
            }
        }
#endif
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
        if (rx.input.open(pin->pin, kCaptureCapacity) == edges::Result::success) {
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

#if USE_IR_FULL
#define NEWMOTA_IR_HVAC(X) X(IRHVAC)
#else
#define NEWMOTA_IR_HVAC(X)
#endif
#define NEWMOTA_IR_COMMANDS(X) X(IRSend) X(IrReceiveEnable) NEWMOTA_IR_HVAC(X)
NEWMOTA_LISTED_COMMAND_TABLE(IrCommand, kIrCommands, NEWMOTA_IR_COMMANDS);

#if USE_IR_FULL
/** @brief Kept out of send_hvac() so the text does not share the stack with a transmission. */
[[gnu::noinline]] bool reply_hvac(const hvac::Climate& climate, CommandOutput& output) {
    char text[384]; // The longest object has 352 characters.
    const unsigned length = climate.format(tx->state, text, sizeof(text));
    return length && output.write("{\"IRHVAC\":") && output.write({text, length}) &&
           output.write("}");
}

/** @brief Replies with the requested settings like Tasmota, also when StoreOnly sends nothing. */
CommandStatus send_hvac(std::string_view text, CommandOutput& output) {
    hvac::Command command;
    if (!tx->state.pack(support::trim_ascii(text), command))
        return CommandStatus::invalid;
    if (command.send) {
        tx->channel = command.channel;
        tx->frequency = 38000;
        tx->remaining = 1;
        if (!pins[tx->channel - 1].valid())
            return CommandStatus::invalid;
        if (!start())
            return CommandStatus::failed;
    }
    return reply_hvac(command.climate, output) ? CommandStatus::handled : CommandStatus::failed;
}
#endif

CommandStatus command(const CommandRequest& request, CommandOutput& output) {
    const auto cmd = find_command<IrCommand>(kIrCommands, request.name);
#if USE_IR_FULL
    const bool hvac = cmd == IrCommand::IRHVAC;
#else
    constexpr bool hvac = false;
#endif
    if ((cmd == IrCommand::IRSend || hvac) && tx) {
        const auto* name = command_table_name(kIrCommands, cmd);
        if (tx->carrier.valid())
            return output.format("{\"%s\":\"Busy\"}", name) ? CommandStatus::handled
                                                            : CommandStatus::failed;
#if USE_IR_FULL
        if (hvac)
            return send_hvac(request.payload, output);
#endif
        if (!parse(request, *tx))
            return CommandStatus::invalid;
        return start() && output.format("{\"%s\":\"Done\"}", name) ? CommandStatus::handled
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
