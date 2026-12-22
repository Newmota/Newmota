/*
  ir_protocol.cpp - Infrared pulse encoding and decoding

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file ir_protocol.cpp
 * @brief Infrared pulse encoding and decoding.
 */

#include "drivers/gpio/ir_protocol.h"
#include "support/text.h"

#include <charconv>
#include <cstdio>

namespace newmota::ir {
namespace {
/** Receivers lengthen marks and shorten spaces by about this, as IRremoteESP8266 assumes. */
constexpr unsigned kMarkExcess = 50;

bool matches(unsigned actual, unsigned nominal) {
    return actual * 4 >= nominal * 3 && actual * 4 <= nominal * 5;
}

bool valid_duration(unsigned us) {
    return us >= 100 && us <= 65530;
}

bool valid_code(Protocol::Check check, unsigned bits, std::uint64_t data) {
    const auto word = static_cast<std::uint32_t>(data);
    switch (check) {
    case Protocol::duplicate_and_inverse:
        if ((word >> 24) != ((word >> 16) & 255U))
            return false;
        [[fallthrough]];
    case Protocol::inverse:
        return ((word ^ (word >> 8)) & 255U) == 255U;
    case Protocol::lg:
        // The last nibble sums the four command nibbles, excluding the address.
        return (((word >> 4) + (word >> 8) + (word >> 12) + (word >> 16)) & 15U) == (word & 15U);
    case Protocol::panasonic:
        // Other makers share the 48-bit frame. IRremoteESP8266 checks only 40 bits.
        return bits == 48 ||
               ((data >> 32) == 0x34U && ((word ^ (word >> 8) ^ (word >> 16)) & 255U) == 0);
    case Protocol::none:
        return true;
    }
    return false;
}

/** @brief Two start ones precede the scalar. The first space and any last space are idle.
 * Consecutive bits with different values share a double-length mark or space.
 */
void encode_rc5(Frame& frame, const Code& code) {
    const auto half = code.protocol->rc5_half_us;
    frame.us[frame.count++] = half;
    frame.us[frame.count++] = half;
    frame.us[frame.count++] = half;
    bool previous = true;
    for (auto bit = code.bits; bit; --bit) {
        const bool one = (code.data >> (bit - 1)) & 1U;
        if (one == previous)
            frame.us[frame.count++] = half;
        else
            frame.us[frame.count - 1] += half;
        if (bit > 1 || one)
            frame.us[frame.count++] = half;
        previous = one;
    }
}

/** @brief Walk between mid-bit transitions. A single long run flips the bit,
 * two short runs preserve it. Only a final one has a visible trailing half-bit.
 */
Code decode_rc5(const RawView& frame, const Protocol& p) {
    const unsigned half = p.rc5_half_us;
    unsigned i{};
    auto take = [&](unsigned us) {
        if (i == frame.count || !matches(frame[i], (i & 1U) ? us - kMarkExcess : us + kMarkExcess))
            return false;
        ++i;
        return true;
    };
    if (!take(half) || !take(half))
        return {};
    bool one = true;
    std::uint32_t data{};
    for (unsigned bit = 0; bit < p.bits[0]; ++bit) {
        if (take(2 * half))
            one = !one;
        else if (!take(half) || !take(half))
            return {};
        data = (data << 1) | one;
    }
    if ((one && !take(half)) || i != frame.count)
        return {};
    return {&p, p.bits[0], data, false};
}
} // namespace

RawView next_frame(const RawView& view, bool idle, std::uint16_t& consumed) {
    if (view.lost || consumed >= view.count)
        return {};
    unsigned begin = consumed;
    if (view.high(begin))
        ++begin;
    for (unsigned end = begin + 1; end <= view.count; end += 2) {
        if (end == view.count ? !idle : view[end] < kIdleUs)
            continue;
        consumed = static_cast<std::uint16_t>(end + (end < view.count));
        RawView frame = view;
        frame.head = (view.head + begin) & view.mask;
        frame.first_high = false;
        frame.count = static_cast<std::uint16_t>(end - begin);
        return frame;
    }
    return {};
}

bool encode(Frame& frame, const Code& code) {
    if (!code.protocol || !code.protocol->accepts(code.bits) || (code.data >> code.bits))
        return false;
    const auto& p = *code.protocol;
    frame.count = 0;
    if (p.rc5_half_us) {
        encode_rc5(frame, code);
        return true;
    }
    if (code.repeat && p.repeat_space) {
        frame.us[frame.count++] = p.leader.mark;
        frame.us[frame.count++] = p.repeat_space;
    } else {
        if (!(code.repeat && p.headerless_repeat)) {
            frame.us[frame.count++] = p.leader.mark;
            frame.us[frame.count++] = p.leader.space;
        }
        for (auto bit = code.bits; bit; --bit) {
            const auto pair = (code.data >> (bit - 1)) & 1U ? p.one : p.zero;
            frame.us[frame.count++] = pair.mark;
            if (p.trailer || bit > 1)
                frame.us[frame.count++] = pair.space;
        }
    }
    if (p.trailer)
        frame.us[frame.count++] = p.trailer;
    return true;
}

Code decode(const RawView& frame, const Protocol* previous) {
    if (frame.lost || frame.first_high || frame.count < 3 || !(frame.count & 1U))
        return {};
    if (frame.count == 3) {
        if (previous && previous->repeat_space &&
            matches(frame[0], previous->leader.mark + kMarkExcess) &&
            matches(frame[1], previous->repeat_space - kMarkExcess) &&
            matches(frame[2], previous->trailer + kMarkExcess))
            return {previous, 0, 0, true};
        return {};
    }
    for (const auto& p : protocols) {
        if (p.rc5_half_us) {
            if (const auto code = decode_rc5(frame, p); code.protocol)
                return code;
            continue;
        }
        // IRremoteESP8266 allows no excess after LG's leader mark and scales Sony's pulses
        // by the measured leader.
        const unsigned excess = p.check == Protocol::lg ? 0 : kMarkExcess;
        auto scaled = [&](unsigned us) { return p.trailer ? us : us * frame[0] / p.leader.mark; };
        const bool repeat = !matches(frame[0], p.leader.mark + kMarkExcess);
        if (repeat && !p.headerless_repeat)
            continue;
        const unsigned start = repeat ? 0 : 2;
        // Without a trailer the final data space is part of the idle gap.
        const unsigned end = p.trailer ? frame.count - 1U : frame.count + 1U;
        const unsigned bits = (end - start) / 2;
        if (!p.accepts(bits) || (!repeat && !matches(frame[1], scaled(p.leader.space) - excess)) ||
            (p.trailer && !matches(frame[frame.count - 1], p.trailer + excess)))
            continue;
        std::uint64_t data{};
        unsigned i = start;
        for (; i < end; i += 2) {
            auto fits = [&](Pair pair) {
                return matches(frame[i], scaled(pair.mark) + excess) &&
                       (i + 1 == frame.count || matches(frame[i + 1], scaled(pair.space) - excess));
            };
            const bool one = fits(p.one);
            if (one == fits(p.zero))
                break;
            data = (data << 1) | one;
        }
        if (i != end || !valid_code(p.check, bits, data))
            continue;
        return {&p, bits, data, repeat};
    }
    return {};
}

std::uint32_t fingerprint(const RawView& frame) {
    std::uint32_t hash = 2166136261U;
    for (unsigned i = 0; i + 2 < frame.count; ++i) {
        const unsigned a = frame[i], b = frame[i + 2];
        hash = hash * 16777619U ^ (5 * b < 4 * a ? 0U : 5 * a < 4 * b ? 2U : 1U);
    }
    return hash;
}

bool parse_raw(std::string_view text, Frame& frame) {
    text = support::trim_ascii(text);
    if (text.empty())
        return false;
    const bool packed = text.front() == '+';
    std::uint16_t table[26]{};
    unsigned used{};
    frame.count = 0;
    while (!text.empty()) {
        if (frame.count == kMaxRaw)
            return false;
        const bool mark = !(frame.count & 1U);
        unsigned value{};
        const char prefix = text.front();
        if (packed && prefix != (mark ? '+' : '-')) {
            const auto index = static_cast<unsigned>(prefix - (mark ? 'A' : 'a'));
            if (index >= used)
                return false;
            value = table[index];
            text.remove_prefix(1);
        } else {
            if (packed)
                text.remove_prefix(1);
            const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
            if (result.ec != std::errc{} || !valid_duration(value))
                return false;
            text.remove_prefix(result.ptr - text.data());
            if (packed) {
                if (used < 26)
                    table[used++] = static_cast<std::uint16_t>(value);
            } else {
                text = support::trim_ascii(text);
                if (!text.empty()) {
                    if (text.front() != ',')
                        return false;
                    text = support::trim_ascii(text.substr(1));
                    if (text.empty())
                        return false;
                }
            }
        }
        frame.us[frame.count++] = static_cast<std::uint16_t>(value);
    }
    return true;
}

#if USE_IR_FULL
unsigned compact(const RawView& frame, char* out, unsigned capacity) {
    if (frame.count > kMaxRaw)
        return 0;
    std::uint16_t table[26]{};
    unsigned used{}, size{}, total{};
    for (unsigned i = 0; i < frame.count; ++i) {
        const unsigned us = (frame[i] + 2U) / 5 * 5;
        total += us;
        if (!valid_duration(us) || total > kMaxFrameUs || size + 1 >= capacity)
            return 0;
        unsigned index{};
        while (index < used && table[index] != us)
            ++index;
        if (index < used)
            out[size++] = static_cast<char>(((i & 1U) ? 'a' : 'A') + index);
        else {
            if (used < 26)
                table[used++] = static_cast<std::uint16_t>(us);
            const int n =
                std::snprintf(out + size, capacity - size, "%c%u", (i & 1U) ? '-' : '+', us);
            if (n <= 0 || static_cast<unsigned>(n) >= capacity - size)
                return 0;
            size += n;
        }
    }
    if (size)
        out[size] = '\0';
    return size;
}
#endif
} // namespace newmota::ir
