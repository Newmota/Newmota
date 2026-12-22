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
bool matches(unsigned actual, unsigned nominal) {
    return actual * 4 >= nominal * 3 && actual * 4 <= nominal * 5;
}

bool valid_duration(unsigned us) {
    return us >= 100 && us <= 65530;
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
        if (i == frame.count || !matches(frame[i], us))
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
    if (!code.protocol || !code.protocol->accepts(code.bits) ||
        (code.bits < 32 && (code.data >> code.bits)))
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

Code decode(const RawView& frame) {
    if (frame.lost || frame.first_high || frame.count < 3 || !(frame.count & 1U))
        return {};
    for (const auto& p : protocols) {
        if (p.rc5_half_us) {
            if (const auto code = decode_rc5(frame, p); code.protocol)
                return code;
            continue;
        }
        const bool repeat = !matches(frame[0], p.leader.mark);
        if (repeat && !p.headerless_repeat)
            continue;
        if (p.repeat_space && frame.count == 3 && matches(frame[1], p.repeat_space) &&
            matches(frame[2], p.trailer))
            return {&p, 0, 0, true};
        const unsigned start = repeat ? 0 : 2;
        // Without a trailer the final data space is part of the idle gap.
        const unsigned end = p.trailer ? frame.count - 1U : frame.count + 1U;
        const unsigned bits = (end - start) / 2;
        if (!p.accepts(bits) || (!repeat && !matches(frame[1], p.leader.space)) ||
            (p.trailer && !matches(frame[frame.count - 1], p.trailer)))
            continue;
        std::uint32_t data{};
        unsigned i = start;
        for (; i < end; i += 2) {
            auto fits = [&](Pair pair) {
                return matches(frame[i], pair.mark) &&
                       (i + 1 == frame.count || matches(frame[i + 1], pair.space));
            };
            const bool one = fits(p.one);
            if (one == fits(p.zero))
                break;
            data = (data << 1) | one;
        }
        if (i != end)
            continue;
        if (p.check != Protocol::none && ((data ^ (data >> 8)) & 255U) != 255U)
            continue;
        if (p.check == Protocol::duplicate_and_inverse && (data >> 24) != ((data >> 16) & 255U))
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
        if (frame.count == 255)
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
