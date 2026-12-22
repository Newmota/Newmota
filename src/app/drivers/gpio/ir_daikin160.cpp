/*
  ir_daikin160.cpp - Two-section Daikin160 infrared states

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file ir_daikin160.cpp
 * @brief Daikin160 states as IRremoteESP8266 and Tasmota's IRHVAC handle them.
 */
#include "drivers/gpio/ir_daikin160.h"
#include "support/json.h"
#include "support/text.h"

#include <cstdio>
#include <cstring>

namespace newmota::ir::daikin160 {
namespace {
using support::JsonKind;

constexpr unsigned kLeader = 5000, kSpace = 2145, kMark = 342, kZero = 700, kOne = 1786;

/** IRremoteESP8266 allows Daikin timings 35 percent off after adding 50 µs to marks and
 * removing it from spaces, computed as in IRrecv::ticksLow() and ticksHigh().
 */
struct Window {
    unsigned low, high;
    constexpr bool operator()(unsigned us) const { return us >= low && us <= high; }
};

constexpr Window window(unsigned us) {
    return {static_cast<unsigned>(us * (1.0 - 35 / 100.0)),
        static_cast<unsigned>(us * (1.0 + 35 / 100.0)) + 1};
}

constexpr Window kLeaderMark = window(kLeader + 50), kLeaderSpace = window(kSpace - 50),
                 kBitMark = window(kMark + 50), kZeroSpace = window(kZero - 50),
                 kOneSpace = window(kOne - 50), kGap = window(kGapUs - 50);

constexpr std::uint8_t checksum(const std::uint8_t* bytes, unsigned count) {
    std::uint8_t sum{};
    for (unsigned i = 0; i < count; ++i)
        sum += bytes[i];
    return sum;
}

bool valid_checksums(const std::uint8_t (&bytes)[20]) {
    return checksum(bytes, kFirstBytes - 1) == bytes[kFirstBytes - 1] &&
           checksum(bytes + kFirstBytes, sizeof(bytes) - kFirstBytes - 1) == bytes[19];
}

bool unpack(const RawView& frame, std::uint8_t* out, unsigned count) {
    if (frame.lost || frame.first_high || frame.count != 3 + count * 16 ||
        !kLeaderMark(frame[0]) || !kLeaderSpace(frame[1]) || !kBitMark(frame[frame.count - 1]))
        return false;
    unsigned pos = 2;
    for (unsigned i = 0; i < count; ++i) {
        unsigned byte{};
        for (unsigned bit = 0; bit < 8; ++bit) {
            if (!kBitMark(frame[pos++]))
                return false;
            const auto space = frame[pos++];
            if (kOneSpace(space))
                byte |= 1U << bit;
            else if (!kZeroSpace(space))
                return false;
        }
        out[i] = static_cast<std::uint8_t>(byte);
    }
    return true;
}

/** Name groups as in IRac::strToOpmode(), strToFanspeed() and strToSwingV(): a control
 * character sets the native value of the names after it. Unlisted names get the fallback.
 */
constexpr std::uint8_t kModeOff = 1;
constexpr char kModes[] = "\1" "Off\0Stop\0"
                          "\3" "Cool\0Cooling\0"
                          "\4" "Heat\0Heating\0"
                          "\2" "Dry\0Drying\0Dehumidify\0"
                          "\6" "Fan\0fan-only\0fan_only\0Fan Only\0FanOnly\0";
constexpr char kFans[] = "\3" "Min\0Minimum\0Lowest\0"
                         "\4" "Low\0Lo\0"
                         "\5" "Med\0Medium\0Mid\0"
                         "\6" "High\0Hi\0"
                         "\7" "Max\0Maximum\0Highest\0";
constexpr char kSwings[] = "\1" "Min\0Minimum\0Lowest\0Bottom\0Down\0"
                           "\2" "Low\0"
                           "\3" "Mid\0Middle\0Med\0Medium\0Centre\0"
                           "\4" "High\0Hi\0"
                           "\5" "Highest\0Max\0Maximum\0Top\0Up\0";
/** Tasmota's FanSpeed 1-6: Min, Low, Medium, Medium-High (Auto on Daikin160), High, Max. */
constexpr std::uint8_t kFanNumbers[]{3, 4, 5, 10, 6, 7};
constexpr unsigned kFanAuto = 10, kSwingAuto = 15;

unsigned lookup(std::string_view name, const char* table, unsigned fallback) {
    unsigned value = fallback;
    for (const char* p = table; *p;) {
        if (static_cast<unsigned char>(*p) < ' ') {
            value = static_cast<unsigned char>(*p++);
            continue;
        }
        const std::string_view entry{p};
        if (support::ascii_iequals(name, entry))
            return value;
        p += entry.size() + 1;
    }
    return fallback;
}

bool c_space(char c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

int digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if ((c | 32) >= 'a' && (c | 32) <= 'f')
        return (c | 32) - 'a' + 10;
    return -1;
}

/** @brief strtoul(text, nullptr, 0) with a 32-bit unsigned long, as on the ESP chips. */
std::uint32_t c_strtoul(std::string_view text) {
    std::size_t i = 0;
    while (i < text.size() && c_space(text[i]))
        ++i;
    const bool negative = i < text.size() && text[i] == '-';
    if (i < text.size() && (text[i] == '-' || text[i] == '+'))
        ++i;
    int base = 10;
    if (i < text.size() && text[i] == '0') {
        base = 8;
        if (i + 2 < text.size() && (text[i + 1] | 32) == 'x' && digit(text[i + 2]) >= 0) {
            base = 16;
            i += 2;
        }
    }
    std::uint64_t value{};
    for (int d; i < text.size() && (d = digit(text[i])) >= 0 && d < base; ++i)
        if ((value = value * base + d) > 0xFFFFFFFFU)
            return 0xFFFFFFFFU;
    return negative ? 0U - static_cast<std::uint32_t>(value) : static_cast<std::uint32_t>(value);
}

/** @brief Tasmota's JsonParserToken::json_strtof(): hex digits count even in decimal. */
double json_strtof(std::string_view text) {
    std::size_t i = 0;
    while (i < text.size() && c_space(text[i]))
        ++i;
    double sign = 1;
    if (i < text.size() && (text[i] == '-' || text[i] == '+'))
        sign = text[i++] == '-' ? -1 : 1;
    unsigned base = 10;
    if (i + 1 < text.size() && text[i] == '0' && (text[i + 1] | 32) == 'x') {
        base = 16;
        i += 2;
    }
    double value = 0.;
    for (int d; i < text.size() && (d = digit(text[i])) >= 0; ++i)
        value = value * base + d;
    if (i < text.size() && text[i] == '.') {
        double factor = 1.0f;
        for (int d; ++i < text.size() && (d = digit(text[i])) >= 0;) {
            factor /= base;
            value += d * factor;
        }
    }
    return value * sign;
}

/** @brief Tasmota's DataLSB conversion for long states, including its in-place overlap. */
void reverse_bits(std::uint8_t* arr, int n) {
    const int bytes = (n + 7) / 8;
    for (int i = 0; i < bytes; i++) {
        arr[i] = static_cast<std::uint8_t>((arr[i] & 0x55) << 1 | (arr[i] & 0xAA) >> 1);
        arr[i] = static_cast<std::uint8_t>((arr[i] & 0x33) << 2 | (arr[i] & 0xCC) >> 2);
        arr[i] = static_cast<std::uint8_t>((arr[i] & 0x0F) << 4 | (arr[i] & 0xF0) >> 4);
    }
    for (int i = 0; i < bytes / 2; i++) {
        const auto temp = arr[i];
        arr[i] = arr[bytes - i - 1];
        arr[bytes - i - 1] = temp;
    }
    int index = 0;
    for (int i = bytes - 1; i >= 0; i--) {
        const auto byte = arr[i];
        for (int j = 7; j >= 0 && index < n; j--, index++) {
            const auto mask = static_cast<std::uint8_t>(1 << (7 - (index % 8)));
            if ((byte >> j) & 1)
                arr[index / 8] |= mask;
            else
                arr[index / 8] &= static_cast<std::uint8_t>(~mask);
        }
    }
}

/** @brief Reads tokens the way Tasmota's JsonParserToken getters do. */
struct Reader {
    const support::JsonReader& json;

    /** getStr(): string content or primitive text; containers read as empty. */
    std::string_view text(std::size_t token) const {
        const auto kind = json.token(token).kind;
        return kind == JsonKind::object || kind == JsonKind::array ? std::string_view{}
                                                                   : json.text(token);
    }
    bool is(std::size_t token, std::string_view literal) const {
        return json.token(token).kind == JsonKind::other && json.text(token) == literal;
    }
    /** strToBool(): booleans and numbers by value, strings by IRac::strToBool(). */
    bool boolean(std::size_t token, bool fallback) const {
        if (!token)
            return fallback;
        switch (json.token(token).kind) {
        case JsonKind::number:
            return c_strtoul(json.text(token)) != 0;
        case JsonKind::string:
            return lookup(json.text(token), "\1On\0" "1\0Yes\0True\0", 0) != 0;
        default:
            return is(token, "true") || (!is(token, "false") && fallback);
        }
    }
    /** getUInt(). */
    std::uint32_t unsigned_value(std::size_t token) const {
        return is(token, "true") ? 1 : c_strtoul(text(token));
    }
    /** getFloat(). */
    float real(std::size_t token) const {
        return is(token, "true") ? 1.0f : static_cast<float>(json_strtof(text(token)));
    }
};

/** @brief strToDecodeType() for DAIKIN160: its name or atoi() of its number 65. */
bool daikin160_type(std::string_view name) {
    if (support::ascii_iequals(name, "DAIKIN160"))
        return true;
    std::size_t i = 0;
    while (i < name.size() && c_space(name[i]))
        ++i;
    const bool negative = i < name.size() && name[i] == '-';
    if (i < name.size() && (name[i] == '-' || name[i] == '+'))
        ++i;
    std::uint32_t value{};
    for (; i < name.size() && name[i] >= '0' && name[i] <= '9' && value <= 65; ++i)
        value = value * 10 + static_cast<unsigned>(name[i] - '0');
    return !negative && value == 65 && (i == name.size() || name[i] < '0' || name[i] > '9');
}
} // namespace

bool State::pack(std::string_view text, Command& command) {
    using namespace support;
    enum Field { vendor, protocol, power, mode, temp, fan, swing, celsius, state_mode, channel, count };
    static constexpr std::string_view keys[count]{"Vendor", "Protocol", "Power", "Mode", "Temp",
        "FanSpeed", "SwingV", "Celsius", "StateMode", "Channel"};
    // Room for Tasmota's whole IRHVAC state plus the request-only keys.
    constexpr std::size_t kTokens = 64;
    JsonToken tokens[kTokens]{};
    JsonReader json{text, tokens, kTokens};
    std::size_t root{}, fields[count]{};
    if (!json.parse(root) || json.token(root).kind != JsonKind::object)
        return false;
    // Like Tasmota: keys ignore case, the first occurrence counts and others are ignored.
    for (auto k = json.first(root); k < json.token_count();) {
        const auto value = json.next(root, k);
        for (unsigned f = 0; f < count; ++f)
            if (ascii_iequals(json.text(k), keys[f])) {
                if (!fields[f])
                    fields[f] = value;
                break;
            }
        k = json.next(root, value);
    }
    const Reader read{json};
    const auto type = fields[protocol] ? fields[protocol] : fields[vendor];
    command = {};
    if (!type || !daikin160_type(read.text(type)) ||
        (fields[channel] && (!json_decimal(json, fields[channel], 4, command.channel) ||
                                !command.channel)))
        return false;
    command.send = !(fields[state_mode] && tokens[fields[state_mode]].kind == JsonKind::string &&
                     ascii_iequals(json.text(fields[state_mode]), "StoreOnly"));

    // stdAc::state_t defaults: power and mode off, 25 degrees, automatic fan, swing off.
    const unsigned operation = fields[mode] ? lookup(read.text(fields[mode]), kModes, 0) : kModeOff;
    // IRac::cleanState() turns the power off with the mode; IRDaikin160 has no off mode.
    const bool on = read.boolean(fields[power], false) && operation != kModeOff;
    unsigned speed = kFanAuto;
    if (fields[fan]) {
        const auto number = read.unsigned_value(fields[fan]);
        speed = number >= 1 && number <= 6 ? kFanNumbers[number - 1]
                                           : lookup(read.text(fields[fan]), kFans, kFanAuto);
    }
    const unsigned position =
        fields[swing] ? lookup(read.text(fields[swing]), kSwings, kSwingAuto) : kSwingAuto;
    float degrees = fields[temp] ? read.real(fields[temp]) : 25.0f;
    if (!read.boolean(fields[celsius], true))
        degrees = static_cast<float>((degrees - 32.0) * 5.0 / 9.0); // fahrenheitToCelsius()
    // IRDaikin160::setTemp() truncates to whole degrees and clamps to 10..32. Values its
    // uint8_t conversion cannot represent clamp the same way.
    const unsigned whole = !(degrees >= 10) ? 10 : degrees >= 32 ? 32 : static_cast<unsigned>(degrees);

    // IRDaikin160::stateReset() and its setters.
    static constexpr std::uint8_t base[]{0x11, 0xDA, 0x27, 0xF0, 0x0D, 0x00, 0x00, 0x11, 0xDA, 0x27,
        0x00, 0xD3, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x08};
    std::memcpy(bytes, base, sizeof(base));
    bytes[12] = static_cast<std::uint8_t>((operation == kModeOff ? 0 : operation) << 4 | on);
    bytes[13] = static_cast<std::uint8_t>(position << 4 | 1);
    bytes[16] = static_cast<std::uint8_t>((whole - 10) << 1);
    bytes[17] = static_cast<std::uint8_t>(speed);
    bytes[kFirstBytes - 1] = checksum(bytes, kFirstBytes - 1);
    bytes[19] = checksum(bytes + kFirstBytes, sizeof(bytes) - kFirstBytes - 1);
    return true;
}

bool State::parse(std::string_view text, bool lsb, unsigned bits) {
    if (text.size() != 2 + 2 * sizeof(bytes) || !support::ascii_iequals(text.substr(0, 2), "0x"))
        return false;
    for (unsigned i = 0; i < sizeof(bytes); ++i) {
        const int high = digit(text[2 + 2 * i]), low = digit(text[3 + 2 * i]);
        if (high < 0 || low < 0)
            return false;
        bytes[i] = static_cast<std::uint8_t>(high << 4 | low);
    }
    if (lsb)
        reverse_bits(bytes, static_cast<int>(bits));
    return true;
}

void State::format(char (&text)[43]) const {
    constexpr char digits[] = "0123456789ABCDEF";
    auto* p = text;
    *p++ = '0';
    *p++ = 'x';
    for (auto byte : bytes) {
        *p++ = digits[byte >> 4];
        *p++ = digits[byte & 15];
    }
    *p = '\0';
}

unsigned State::format_hvac(char* out, std::size_t capacity) const {
    // IRDaikin160::toCommon() through IRDaikinESP::toCommonMode() and toCommonFanSpeed().
    const char* mode;
    switch (bytes[12] >> 4 & 7) {
    case 3: mode = "Cool"; break;
    case 4: mode = "Heat"; break;
    case 2: mode = "Dry"; break;
    case 6: mode = "Fan"; break;
    default: mode = "Auto";
    }
    auto fan = static_cast<std::uint8_t>(bytes[17] & 15);
    if (fan != 10 && fan != 11)
        fan = static_cast<std::uint8_t>(fan - 2);
    const char* speed;
    switch (fan) {
    case 5: speed = "Max"; break;
    case 4: speed = "High"; break;
    case 3:
    case 2: speed = "Medium"; break;
    case 1: speed = "Low"; break;
    case 11: speed = "Min"; break;
    default: speed = "Auto";
    }
    static constexpr const char* swings[]{"Auto", "Lowest", "Low", "Middle", "High", "Highest"};
    const unsigned swing = bytes[13] >> 4;
    // Tasmota's sendACJsonState() for a control command, unsupported features included.
    const int size = std::snprintf(out, capacity,
        "{\"Vendor\":\"DAIKIN160\",\"Model\":-1,\"Command\":\"Control\",\"Mode\":\"%s\","
        "\"Power\":\"%s\",\"Celsius\":\"On\",\"Temp\":%u,\"FanSpeed\":\"%s\",\"SwingV\":\"%s\","
        "\"SwingH\":\"Off\",\"Quiet\":\"Off\",\"Turbo\":\"Off\",\"Econo\":\"Off\","
        "\"Light\":\"Off\",\"Filter\":\"Off\",\"Clean\":\"Off\",\"Beep\":\"Off\",\"Sleep\":-1,"
        "\"iFeel\":\"Off\",\"SensorTemp\":null}",
        mode, bytes[12] & 1 ? "On" : "Off", (bytes[16] >> 1 & 63) + 10U, speed,
        swings[swing <= 5 ? swing : 0]);
    return size > 0 && static_cast<std::size_t>(size) < capacity ? static_cast<unsigned>(size) : 0;
}

void State::encode(Frame& frame, bool second) const {
    static_assert(3 + 16 * (sizeof(bytes) - kFirstBytes) <= sizeof(frame.us) / sizeof(frame.us[0]));
    frame.count = 0;
    frame.us[frame.count++] = kLeader;
    frame.us[frame.count++] = kSpace;
    const unsigned end = second ? sizeof(bytes) : kFirstBytes;
    for (unsigned i = second ? kFirstBytes : 0; i < end; ++i) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            frame.us[frame.count++] = kMark;
            frame.us[frame.count++] = bytes[i] & (1U << bit) ? kOne : kZero;
        }
    }
    frame.us[frame.count++] = kMark;
}

Match decode(const RawView& frame, unsigned gap_us, const std::uint8_t* first, State& state) {
    if (unpack(frame, state.bytes, kFirstBytes))
        return Match::first;
    if (!unpack(frame, state.bytes + kFirstBytes, sizeof(state.bytes) - kFirstBytes))
        return Match::other;
    if (!first || !kGap(gap_us))
        return Match::fragment;
    std::memcpy(state.bytes, first, kFirstBytes);
    return valid_checksums(state.bytes) ? Match::complete : Match::fragment;
}
} // namespace newmota::ir::daikin160
