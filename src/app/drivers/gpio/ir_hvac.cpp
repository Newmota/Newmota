/*
  ir_hvac.cpp - Daikin160 and Haier AC infrared states

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file ir_hvac.cpp
 * @brief Full-state IR codes and Tasmota's IRHVAC fields.
 */
#include "drivers/gpio/ir_hvac.h"
#include "support/json.h"
#include "support/text.h"

#include <cstdio>
#include <cstring>

namespace newmota::ir::hvac {
namespace {
using support::JsonKind;

constexpr unsigned kDaikinBytes = 20;
constexpr unsigned kYrw02Bytes = 14; ///< Also the first checksum block of AC160 and AC176.

struct Variant {
    Type type;
    std::uint8_t bytes;
    const char* name;
};

constexpr Variant variants[]{
    {Type::daikin160, kDaikinBytes, "DAIKIN160"},
    {Type::haier, 9, "HAIER_AC"},
    {Type::yrw02, kYrw02Bytes, "HAIER_AC_YRW02"},
    {Type::haier160, 20, "HAIER_AC160"},
    {Type::haier176, 22, "HAIER_AC176"},
};

struct Timing {
    std::uint16_t leader, space, mark, zero, one;
};

constexpr Timing kDaikin{5000, 2145, 342, 700, 1786};
constexpr Timing kHaier{3000, 4300, 520, 650, 1650};

/** IRremoteESP8266 allows 35 percent for Daikin and 25 for Haier after adding 50 µs to marks and
 * removing it from spaces, computed as in IRrecv::ticksLow() and ticksHigh().
 */
struct Window {
    unsigned low, high;

    constexpr bool operator()(unsigned us) const { return us >= low && us <= high; }
};

constexpr Window window(unsigned us, unsigned tolerance) {
    return {static_cast<unsigned>(us * (1.0 - tolerance / 100.0)),
        static_cast<unsigned>(us * (1.0 + tolerance / 100.0)) + 1};
}

struct Windows {
    Window leader, space, mark, zero, one;

    constexpr Windows(Timing t, unsigned tolerance)
        : leader(window(t.leader + 50, tolerance)), space(window(t.space - 50, tolerance)),
          mark(window(t.mark + 50, tolerance)), zero(window(t.zero - 50, tolerance)),
          one(window(t.one - 50, tolerance)) {}
};

constexpr Windows kDaikinRx{kDaikin, 35}, kHaierRx{kHaier, 25};
constexpr Window kGap = window(kDaikinGapUs - 50, 35);
constexpr Window kHaierFirstSpace = window(kHaier.leader - 50, 25);

constexpr std::uint8_t checksum(const std::uint8_t* bytes, unsigned count) {
    std::uint8_t sum{};
    for (unsigned i = 0; i < count; ++i)
        sum += bytes[i];
    return sum;
}

bool valid_checksum(const std::uint8_t* bytes, unsigned count) {
    return checksum(bytes, count - 1) == bytes[count - 1];
}

bool unpack(const RawView& frame, std::uint8_t* out, unsigned count, bool haier = false) {
    const auto& w = haier ? kHaierRx : kDaikinRx;
    unsigned pos = haier ? 2 : 0;
    if (frame.lost || frame.first_high || frame.count != pos + 3 + count * 16 ||
        !w.leader(frame[pos]) || !w.space(frame[pos + 1]) || !w.mark(frame[frame.count - 1]))
        return false;
    if (haier && (!w.leader(frame[0]) || !kHaierFirstSpace(frame[1])))
        return false;
    pos += 2;
    for (unsigned i = 0; i < count; ++i) {
        unsigned byte{};
        for (unsigned bit = 0; bit < 8; ++bit) {
            if (!w.mark(frame[pos++]))
                return false;
            const auto space = frame[pos++];
            if (w.one(space))
                byte |= haier ? 0x80U >> bit : 1U << bit;
            else if (!w.zero(space))
                return false;
        }
        out[i] = static_cast<std::uint8_t>(byte);
    }
    return true;
}

/** Name groups as in IRac::strToOpmode(), strToFanspeed() and strToSwingV(): a control
 * character groups synonyms by Daikin value. Haier maps the groups to its own codes.
 * Each group starts with the name Tasmota reports.
 */
constexpr std::uint8_t kModeOff = 1;
constexpr char kModes[] = "\1"
                          "Off\0Stop\0"
                          "\3"
                          "Cool\0Cooling\0"
                          "\4"
                          "Heat\0Heating\0"
                          "\2"
                          "Dry\0Drying\0Dehumidify\0"
                          "\6"
                          "Fan\0fan-only\0fan_only\0Fan Only\0FanOnly\0";
constexpr char kFans[] = "\3"
                         "Min\0Minimum\0Lowest\0"
                         "\4"
                         "Low\0Lo\0"
                         "\5"
                         "Medium\0Med\0Mid\0"
                         "\12"
                         "Med-High\0"
                         "\6"
                         "High\0Hi\0"
                         "\7"
                         "Max\0Maximum\0Highest\0";
constexpr char kSwings[] = "\17"
                           "Auto\0Automatic\0On\0Swing\0"
                           "\17"
                           "Upper-Middle\0"
                           "\1"
                           "Lowest\0Min\0Minimum\0Bottom\0Down\0"
                           "\2"
                           "Low\0"
                           "\3"
                           "Middle\0Mid\0Med\0Medium\0Centre\0"
                           "\4"
                           "High\0Hi\0"
                           "\5"
                           "Highest\0Max\0Maximum\0Top\0Up\0";
/** YRW02 uses Middle (0) for Off and unrecognized horizontal positions. The value 8 keeps
 * Middle and Wide apart from Off in the reply and drops out of the three bits sent.
 */
constexpr char kHorizontal[] = "\3"
                               "Left Max\0LeftMax\0MaxLeft\0Max Left\0"
                               "\4"
                               "Left\0"
                               "\5"
                               "Right\0"
                               "\6"
                               "Right Max\0RightMax\0MaxRight\0Max Right\0"
                               "\7"
                               "Auto\0Automatic\0On\0Swing\0"
                               "\10"
                               "Middle\0Mid\0Med\0Medium\0Centre\0"
                               "\10"
                               "Wide\0";
/** Tasmota's FanSpeed 1-6. Daikin160 and Haier send Med-High as Auto. */
constexpr const char* kFanNumbers[]{"Min", "Low", "Medium", "Med-High", "High", "Max"};
constexpr unsigned kFanAuto = 10, kSwingAuto = 15;

/** @brief Finds the group of @p name and its first entry. @p first is kept without a match. */
unsigned lookup(
    std::string_view name, const char* table, unsigned fallback, const char** first = nullptr) {
    unsigned value = fallback;
    const char* group = table;
    for (const char* p = table; *p;) {
        if (static_cast<unsigned char>(*p) < ' ') {
            value = static_cast<unsigned char>(*p++);
            group = p;
            continue;
        }
        const std::string_view entry{p};
        if (support::ascii_iequals(name, entry)) {
            if (first)
                *first = group;
            return value;
        }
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
            return lookup(json.text(token),
                       "\1On\0"
                       "1\0Yes\0True\0",
                       0) != 0;
        default:
            return is(token, "true") || (!is(token, "false") && fallback);
        }
    }

    /** getUInt(). */
    std::uint32_t unsigned_value(std::size_t token) const {
        return is(token, "true") ? 1 : c_strtoul(text(token));
    }

    /** Optional signed minutes as stored in stdAc::state_t. */
    int minutes(std::size_t token) const {
        return token ? static_cast<std::int16_t>(unsigned_value(token)) : -1;
    }

    /** getFloat(). */
    float real(std::size_t token) const {
        return is(token, "true") ? 1.0f : static_cast<float>(json_strtof(text(token)));
    }
};

/** @brief Rounds to tenths within the range Tasmota's text field holds. */
int tenths(float value) {
    const float scaled = value * 10.0f;
    return scaled >= 9999.0f    ? 9999
           : scaled <= -9999.0f ? -9999
                                : static_cast<int>(scaled + (scaled < 0 ? -0.5f : 0.5f));
}

struct TenthsText {
    char text[12];
};

/** @brief Drops a zero fraction like Tasmota's %-1_f. */
TenthsText tenths_text(int value) {
    TenthsText result;
    const unsigned size = value < 0 ? 0U - static_cast<unsigned>(value) : value;
    const int length =
        std::snprintf(result.text, sizeof(result.text), "%s%u", value < 0 ? "-" : "", size / 10);
    if (size % 10)
        std::snprintf(result.text + length, sizeof(result.text) - length, ".%u", size % 10);
    return result;
}

/** @brief IRHVAC also accepts the decimal protocol number with atoi semantics. */
Type vendor_type(std::string_view name) {
    if (const auto type = protocol(name); type != Type::none)
        return type;
    std::size_t i = 0;
    while (i < name.size() && c_space(name[i]))
        ++i;
    const bool negative = i < name.size() && name[i] == '-';
    if (i < name.size() && (name[i] == '-' || name[i] == '+'))
        ++i;
    std::uint32_t value{};
    for (; i < name.size() && name[i] >= '0' && name[i] <= '9' && value <= UINT8_MAX; ++i)
        value = value * 10 + static_cast<unsigned>(name[i] - '0');
    for (const auto& variant : variants)
        if (!negative && value == static_cast<unsigned>(variant.type))
            return variant.type;
    return Type::none;
}
} // namespace

Type protocol(std::string_view name) {
    for (const auto& variant : variants)
        if (support::ascii_iequals(name, variant.name))
            return variant.type;
    return Type::none;
}

const char* State::name() const {
    for (const auto& variant : variants)
        if (variant.type == type)
            return variant.name;
    return "";
}

unsigned State::size() const {
    for (const auto& variant : variants)
        if (variant.type == type)
            return variant.bytes;
    return 0;
}

bool State::pack(std::string_view text, Command& command) {
    using namespace support;

    // The first fields have the numbers of Climate::Flag.
    enum Field {
        vendor = Climate::celsius + 1,
        protocol,
        mode,
        temp,
        fan,
        swing,
        state_mode,
        channel,
        sleep,
        clock,
        horizontal,
        model,
        sensor,
        count
    };

    static constexpr std::string_view keys[count]{"Quiet", "Turbo", "Econo", "Light", "Filter",
        "Clean", "Beep", "iFeel", "Power", "Celsius", "Vendor", "Protocol", "Mode", "Temp",
        "FanSpeed", "SwingV", "StateMode", "Channel", "Sleep", "Clock", "SwingH", "Model",
        "SensorTemp"};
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
    const auto vendor_field = fields[protocol] ? fields[protocol] : fields[vendor];
    command = {};
    type = vendor_type(read.text(vendor_field));
    if (type == Type::none ||
        (fields[channel] &&
            (!json_decimal(json, fields[channel], 4, command.channel) || !command.channel)))
        return false;
    command.send = !(fields[state_mode] && tokens[fields[state_mode]].kind == JsonKind::string &&
                     ascii_iequals(json.text(fields[state_mode]), "StoreOnly"));

    // stdAc::state_t defaults: power and mode off, 25 degrees, automatic fan, swing off.
    auto& climate = command.climate;
    for (unsigned f = 0; f <= Climate::celsius; ++f)
        climate.set(f, read.boolean(fields[f], f == Climate::celsius));
    unsigned operation = kModeOff;
    if (fields[mode])
        operation = lookup(read.text(fields[mode]), kModes, 0, &climate.mode);
    else
        climate.mode = "Off";
    // IRac::cleanState() turns the power off when the mode is Off.
    if (operation == kModeOff)
        climate.flags &= ~(1U << Climate::power);
    const bool on = climate.on(Climate::power);
    unsigned speed = kFanAuto;
    if (fields[fan]) {
        const auto number = read.unsigned_value(fields[fan]);
        speed =
            lookup(number >= 1 && number <= 6 ? kFanNumbers[number - 1] : read.text(fields[fan]),
                kFans, kFanAuto, &climate.fan);
    }
    const unsigned position = lookup(read.text(fields[swing]), kSwings, 0, &climate.vertical);
    const unsigned side =
        lookup(read.text(fields[horizontal]), kHorizontal, 0, &climate.horizontal);
    if (fields[model]) {
        const auto name = read.text(fields[model]);
        const int number = static_cast<std::int16_t>(read.unsigned_value(fields[model]));
        climate.model = ascii_iequals(name, "V9014557-A")   ? 1
                        : ascii_iequals(name, "V9014557-B") ? 2
                        : number > 0                        ? number
                                                            : -1;
    }
    climate.sleep = read.minutes(fields[sleep]);
    climate.clock = read.minutes(fields[clock]);
    if (fields[sensor])
        climate.sensor = tenths(read.real(fields[sensor]));
    float degrees = fields[temp] ? read.real(fields[temp]) : 25.0f;
    climate.temp = tenths(degrees);
    const bool fahrenheit = !climate.on(Climate::celsius);
    const bool native_f = fahrenheit && type != Type::haier && type != Type::daikin160;
    if (fahrenheit && !native_f)
        degrees = static_cast<float>((degrees - 32.0) * 5.0 / 9.0); // fahrenheitToCelsius()
    // Clamp before integer conversion, including temperatures outside the uint8_t range.
    const bool haier = type != Type::daikin160;
    const unsigned low = native_f ? 60 : haier ? 16 : 10;
    const unsigned high = native_f ? 86 : haier ? 30 : 32;
    const unsigned whole = !(degrees >= low) ? low
                           : degrees >= high ? high
                                             : static_cast<unsigned>(degrees);

    if (haier) {
        static constexpr std::uint8_t fans[]{3, 3, 2, 1, 1}; // Min through Max
        const unsigned fan_bits = speed == kFanAuto ? 0 : fans[speed - 3];
        const bool sleeping = climate.sleep >= 0;
        const bool health = climate.on(Climate::filter);
        if (type != Type::haier) {
            const bool ac160 = type == Type::haier160;
            const bool model_b = type == Type::haier176 && climate.model == 2;
            static constexpr std::uint8_t modes[]{0, 0, 2, 1, 4, 0, 6};
            static constexpr std::uint8_t vanes[]{0, 2, 10, 2, 1, 1};
            static constexpr std::uint8_t vanes160[]{0, 3, 8, 6, 4, 1};
            const unsigned mode_bits = modes[operation];
            unsigned vane = position == kSwingAuto ? 12 : (ac160 ? vanes160 : vanes)[position];
            if (!ac160 && vane == 2 && mode_bits == 4)
                vane = 3; // Heat uses Bottom in place of Middle.
            // The Fahrenheit scale skips codes 17 and 19. Its low bit lives in byte 10.
            unsigned temperature = whole - low;
            bytes[10] = 0;
            if (native_f) {
                temperature += (whole >= 77) + (whole >= 78);
                bytes[10] = static_cast<std::uint8_t>(0x20 | (temperature & 1));
                temperature /= 2;
            }
            bytes[0] = model_b ? 0x59 : 0xA6;
            bytes[1] = static_cast<std::uint8_t>(temperature << 4 | vane);
            bytes[2] = static_cast<std::uint8_t>(ac160 ? 0 : side << 5);
            bytes[3] = health ? 2 : 0;
            bytes[4] = on ? 0x40 : 0;
            bytes[5] = static_cast<std::uint8_t>((fan_bits ? fan_bits : 5) << 5);
            bytes[6] = 0;
            if (mode_bits == 1 || mode_bits == 4)
                bytes[6] = climate.on(Climate::turbo)   ? 0x40
                           : climate.on(Climate::quiet) ? 0x80
                                                        : 0;
            bytes[7] = static_cast<std::uint8_t>(mode_bits << 5);
            bytes[8] = sleeping ? 0x80 : 0;
            bytes[9] = 0;
            bytes[11] = 0;
            bytes[12] = 5; // Power button.
            if (type != Type::yrw02) {
                const auto length = size();
                std::memset(bytes + kYrw02Bytes, 0, length - kYrw02Bytes);
                bytes[14] = ac160 ? 0xB5 : 0xB7;
                bytes[16] = static_cast<std::uint8_t>(fan_bits << (ac160 ? 5 : 6));
                if (ac160) {
                    if (mode_bits == 4)
                        bytes[4] |= 0x80; // Auxiliary heating.
                    if (climate.on(Climate::clean)) {
                        bytes[10] |= 0x10;
                        bytes[15] = 0x40;
                    }
                    // Without history only an explicit Light On requests a toggle.
                    if (climate.on(Climate::light))
                        bytes[12] = 21;
                }
                bytes[length - 1] = checksum(bytes + kYrw02Bytes, length - kYrw02Bytes - 1);
            }
            bytes[13] = checksum(bytes, 13);
            return true;
        }
        // Translate the common name groups into Haier's wire values. Auto and Off
        // use the same mode. The low nibble holds the final On/Off command.
        static constexpr std::uint8_t modes[]{0, 0, 2, 1, 3, 0, 4};
        static constexpr std::uint8_t vanes[]{0, 2, 2, 1, 1, 1}; // Off, Lowest through Highest
        const unsigned vane = position == kSwingAuto ? 3 : vanes[position];
        const int time = climate.clock;
        const unsigned minutes = time < 0 ? 0 : time > 1439 ? 1439 : time;
        bytes[0] = 0xA5;
        bytes[1] = static_cast<std::uint8_t>((whole - 16) << 4 | on);
        bytes[2] = static_cast<std::uint8_t>(vane << 6 | 0x20 | (minutes / 60));
        bytes[3] = static_cast<std::uint8_t>(minutes % 60);
        // IRHaierAC resets the disabled off timer to noon.
        bytes[4] = health ? 0x2C : 0x0C;
        bytes[5] = static_cast<std::uint8_t>(fan_bits << 6);
        bytes[6] = static_cast<std::uint8_t>(modes[operation] << 5);
        bytes[7] = sleeping ? 0x40 : 0;
        bytes[8] = checksum(bytes, 8);
        return true;
    }

    // IRDaikin160::stateReset() and its setters.
    static constexpr std::uint8_t base[]{0x11, 0xDA, 0x27, 0xF0, 0x0D, 0x00, 0x00, 0x11, 0xDA, 0x27,
        0x00, 0xD3, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x08};
    std::memcpy(bytes, base, sizeof(base));
    bytes[12] = static_cast<std::uint8_t>((operation == kModeOff ? 0 : operation) << 4 | on);
    bytes[13] = static_cast<std::uint8_t>((position ? position : kSwingAuto) << 4 | 1);
    bytes[16] = static_cast<std::uint8_t>((whole - 10) << 1);
    bytes[17] = static_cast<std::uint8_t>(speed);
    bytes[kFirstBytes - 1] = checksum(bytes, kFirstBytes - 1);
    bytes[19] = checksum(bytes + kFirstBytes, kDaikinBytes - kFirstBytes - 1);
    return true;
}

bool State::parse(std::string_view text, bool lsb, unsigned bits) {
    const unsigned count = size();
    if (!count || (bits + 7U) / 8 != count || text.size() != 2 + 2 * count ||
        !support::ascii_iequals(text.substr(0, 2), "0x"))
        return false;
    for (unsigned i = 0; i < count; ++i) {
        const int high = digit(text[2 + 2 * i]), low = digit(text[3 + 2 * i]);
        if (high < 0 || low < 0)
            return false;
        bytes[i] = static_cast<std::uint8_t>(high << 4 | low);
    }
    if (lsb)
        reverse_bits(bytes, static_cast<int>(bits));
    return true;
}

void State::format(char (&text)[kStateText]) const {
    constexpr char digits[] = "0123456789ABCDEF";
    auto* p = text;
    *p++ = '0';
    *p++ = 'x';
    for (unsigned i = 0, count = size(); i < count; ++i) {
        const auto byte = bytes[i];
        *p++ = digits[byte >> 4];
        *p++ = digits[byte & 15];
    }
    *p = '\0';
}

Climate State::climate() const {
    Climate out;
    unsigned temp;
    bool fahrenheit{}, sleeping{};
    static constexpr const char* haier_fans[]{"Auto", "Max", "Medium", "Min"};
    if (type != Type::haier && type != Type::daikin160) {
        static constexpr const char* modes[]{
            "Auto", "Cool", "Dry", "Auto", "Heat", "Auto", "Fan", "Auto"};
        static constexpr const char* vertical[]{"Off", "Highest", "Middle", "Lowest"};
        static constexpr const char* sides[]{
            "Middle", "Off", "Off", "Left Max", "Left", "Right", "Right Max", "Auto"};
        out.set(Climate::power, bytes[4] & 0x40);
        out.mode = modes[bytes[7] >> 5];
        const unsigned fan = bytes[5] >> 5;
        out.fan = haier_fans[fan < 4 ? fan : 0];
        const unsigned vane = bytes[1] & 15;
        if (type == Type::haier160) {
            static constexpr const char* vertical160[]{
                "Off", "Highest", "Highest", "Lowest", "High", "Auto", "Middle", "Auto", "Low"};
            out.vertical = vane <= 8 ? vertical160[vane] : "Auto";
            out.set(Climate::light, (bytes[12] & 31) == 21);
            out.set(Climate::clean, (bytes[10] & 0x10) && (bytes[15] & 0x40));
        } else {
            out.vertical = vane < 4 ? vertical[vane] : vane == 10 ? "Low" : "Auto";
            out.horizontal = sides[bytes[2] >> 5];
            out.model = type == Type::haier176 && bytes[0] == 0x59 ? 2 : 1;
        }
        fahrenheit = bytes[10] & 0x20;
        temp = bytes[1] >> 4;
        if (fahrenheit) {
            temp = 60 + temp * 2 + (bytes[10] & 1);
            temp -= (temp >= 77) + (temp >= 80);
        } else {
            temp += 16;
        }
        out.set(Climate::quiet, bytes[6] & 0x80);
        out.set(Climate::turbo, bytes[6] & 0x40);
        out.set(Climate::filter, bytes[3] & 2);
        sleeping = bytes[8] & 0x80;
    } else if (type == Type::haier) {
        static constexpr const char* modes[]{
            "Auto", "Cool", "Dry", "Heat", "Fan", "Auto", "Auto", "Auto"};
        static constexpr const char* swings[]{"Off", "Highest", "Lowest", "Auto"};
        out.set(Climate::power, (bytes[1] & 15) != 0);
        temp = (bytes[1] >> 4) + 16U;
        out.mode = modes[bytes[6] >> 5];
        out.fan = haier_fans[bytes[5] >> 6];
        out.vertical = swings[bytes[2] >> 6];
        out.set(Climate::filter, bytes[4] & 0x20);
        sleeping = bytes[7] & 0x40;
    } else {
        // Daikin's getFan() subtracts two except for Auto and Quiet. The common
        // conversion then maps both raw 4 and 5 to Medium and Quiet to Min.
        static constexpr const char* modes[]{
            "Auto", "Auto", "Dry", "Cool", "Heat", "Auto", "Fan", "Auto"};
        static constexpr const char* fans[]{"Auto", "Auto", "Auto", "Low", "Medium", "Medium",
            "High", "Max", "Auto", "Auto", "Auto", "Min", "Auto", "Min", "Auto", "Auto"};
        out.mode = modes[bytes[12] >> 4 & 7];
        out.fan = fans[bytes[17] & 15];
        static constexpr const char* swings[]{"Auto", "Lowest", "Low", "Middle", "High", "Highest"};
        const unsigned vane = bytes[13] >> 4;
        out.vertical = swings[vane <= 5 ? vane : 0];
        out.set(Climate::power, bytes[12] & 1);
        temp = (bytes[16] >> 1 & 63) + 10U;
    }
    out.set(Climate::celsius, !fahrenheit);
    out.set(Climate::beep, type != Type::daikin160);
    out.temp = static_cast<int>(temp) * 10;
    out.sleep = sleeping ? 0 : -1;
    return out;
}

unsigned Climate::format(const State& state, char* out, std::size_t capacity) const {
    // Tasmota's sendACJsonState() for a control command, unsupported features included.
    const auto text = [this](Flag flag) { return on(flag) ? "On" : "Off"; };
    char number[12], time[24]{};
    std::snprintf(number, sizeof(number), "%d", model);
    if (clock != -1)
        std::snprintf(time, sizeof(time), ",\"Clock\":%d", clock);
    const char* name = number;
    if (state.type == Type::haier176 && (model == 1 || model == 2))
        name = model == 1 ? R"("V9014557-A")" : R"("V9014557-B")";
    const int size = std::snprintf(out, capacity,
        "{\"Vendor\":\"%s\",\"Model\":%s,\"Command\":\"Control\",\"Mode\":\"%s\","
        "\"Power\":\"%s\",\"Celsius\":\"%s\",\"Temp\":%s,\"FanSpeed\":\"%s\",\"SwingV\":\"%s\","
        "\"SwingH\":\"%s\",\"Quiet\":\"%s\",\"Turbo\":\"%s\",\"Econo\":\"%s\","
        "\"Light\":\"%s\",\"Filter\":\"%s\",\"Clean\":\"%s\",\"Beep\":\"%s\",\"Sleep\":%d%s,"
        "\"iFeel\":\"%s\",\"SensorTemp\":%s}",
        state.name(), name, mode, text(power), text(celsius), tenths_text(temp).text, fan, vertical,
        horizontal, text(quiet), text(turbo), text(econo), text(light), text(filter), text(clean),
        text(beep), sleep, time, text(ifeel),
        sensor == kNoSensor ? "null" : tenths_text(sensor).text);
    return size > 0 && static_cast<std::size_t>(size) < capacity ? static_cast<unsigned>(size) : 0;
}

void State::encode(Frame& frame, bool second) const {
    static_assert(3 + 16 * (kDaikinBytes - kFirstBytes) <= kFrameCapacity);
    static_assert(5 + 16 * kMaxBytes <= kFrameCapacity);
    const bool haier = type != Type::daikin160;
    const auto& t = haier ? kHaier : kDaikin;
    frame.count = 0;
    if (haier) {
        frame.us[frame.count++] = t.leader;
        frame.us[frame.count++] = t.leader;
    }
    frame.us[frame.count++] = t.leader;
    frame.us[frame.count++] = t.space;
    const unsigned end = haier || second ? size() : kFirstBytes;
    for (unsigned i = second ? kFirstBytes : 0; i < end; ++i) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            frame.us[frame.count++] = t.mark;
            const unsigned mask = haier ? 0x80U >> bit : 1U << bit;
            frame.us[frame.count++] = bytes[i] & mask ? t.one : t.zero;
        }
    }
    frame.us[frame.count++] = t.mark;
}

Match decode(const RawView& frame, unsigned gap_us, const std::uint8_t* first, State& state) {
    for (const auto& variant : variants) {
        const unsigned count = variant.bytes;
        if (variant.type == Type::daikin160 || frame.count != 5 + 16 * count)
            continue;
        const auto* bytes = state.bytes;
        if (!unpack(frame, state.bytes, count, true))
            return Match::other;
        // AC160 uses two checksums without a model restriction. AC176 accepts A and B.
        if ((variant.type == Type::haier && bytes[0] != 0xA5) ||
            (variant.type == Type::yrw02 && bytes[0] != 0xA6) ||
            (variant.type == Type::haier176 && bytes[0] != 0xA6 && bytes[0] != 0x59))
            return Match::other;
        const unsigned split = count > kYrw02Bytes ? kYrw02Bytes : 0;
        if ((split && !valid_checksum(bytes, split)) ||
            !valid_checksum(bytes + split, count - split))
            return Match::other;
        state.type = variant.type;
        return Match::complete;
    }
    state.type = Type::daikin160;
    if (unpack(frame, state.bytes, kFirstBytes))
        return Match::first;
    if (!unpack(frame, state.bytes + kFirstBytes, kDaikinBytes - kFirstBytes))
        return Match::other;
    if (!first || !kGap(gap_us) || !valid_checksum(first, kFirstBytes) ||
        !valid_checksum(state.bytes + kFirstBytes, kDaikinBytes - kFirstBytes))
        return Match::fragment;
    std::memcpy(state.bytes, first, kFirstBytes);
    return Match::complete;
}
} // namespace newmota::ir::hvac
