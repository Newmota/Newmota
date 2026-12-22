/*
  number.cpp - bounded number parsing helpers for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "support/number.h"

#include <cstring>
#include <limits>

namespace newmota::support {

/**
 * @brief Parses a non-empty unsigned decimal value within an inclusive bound.
 */
bool parse_unsigned_decimal(
    const std::string_view text, const std::uint32_t maximum, std::uint32_t& value) {
    if (text.empty()) {
        return false;
    }

    std::uint32_t parsed = 0;
    for (const char character : text) {
        if (character < '0' || character > '9') {
            return false;
        }
        const auto digit = static_cast<std::uint32_t>(character - '0');
        if (parsed > maximum / 10U || (parsed == maximum / 10U && digit > maximum % 10U)) {
            return false;
        }
        parsed = parsed * 10U + digit;
    }
    value = parsed;
    return true;
}

/**
 * @brief Parses a signed decimal value within inclusive bounds.
 */
bool parse_signed_decimal(std::string_view text, const std::int32_t minimum,
    const std::int32_t maximum, std::int32_t& value) {
    if (text.empty() || minimum > maximum) {
        return false;
    }

    bool negative = false;
    if (text.front() == '+' || text.front() == '-') {
        negative = text.front() == '-';
        text.remove_prefix(1);
    }
    if (text.empty()) {
        return false;
    }

    const auto negative_limit =
        minimum == std::numeric_limits<std::int32_t>::min()
            ? static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) + 1U
        : minimum < 0 ? static_cast<std::uint32_t>(-minimum)
                      : 0U;
    const auto positive_limit = maximum > 0 ? static_cast<std::uint32_t>(maximum) : 0U;
    std::uint32_t magnitude = 0;
    if (!parse_unsigned_decimal(text, negative ? negative_limit : positive_limit, magnitude)) {
        return false;
    }

    if (negative) {
        value = magnitude == negative_limit && minimum == std::numeric_limits<std::int32_t>::min()
                    ? minimum
                    : -static_cast<std::int32_t>(magnitude);
    } else {
        value = static_cast<std::int32_t>(magnitude);
    }
    if (value < minimum || value > maximum) {
        return false;
    }
    return true;
}

/**
 * @brief Parses an unsigned decimal fraction into tenths, dropping further digits.
 */
bool parse_unsigned_tenths(const std::string_view text, std::uint32_t& value) {
    constexpr auto kMaximum = std::numeric_limits<std::uint32_t>::max();
    std::uint32_t parsed = 0;
    bool any_digit = false;
    bool in_fraction = false;
    bool tenth_seen = false;
    for (const char character : text) {
        if (character == '.' && !in_fraction) {
            in_fraction = true;
            continue;
        }
        if (character < '0' || character > '9') {
            return false;
        }
        any_digit = true;
        if (in_fraction && tenth_seen) {
            continue;
        }
        tenth_seen = in_fraction;
        const auto digit = static_cast<std::uint32_t>(character - '0');
        parsed = parsed > (kMaximum - digit) / 10U ? kMaximum : parsed * 10U + digit;
    }
    if (!any_digit) {
        return false;
    }
    if (!tenth_seen) {
        parsed = parsed > kMaximum / 10U ? kMaximum : parsed * 10U;
    }
    value = parsed;
    return true;
}

/** @brief Parses a signed decimal fraction into a scaled integer, dropping further digits. */
bool parse_fixed(std::string_view text, const unsigned decimals, std::int32_t& value) {
    const bool negative = !text.empty() && text.front() == '-';
    if (negative || (!text.empty() && text.front() == '+')) {
        text.remove_prefix(1);
    }
    const std::uint64_t limit = std::uint64_t{std::numeric_limits<std::int32_t>::max()} + negative;
    std::uint64_t parsed = 0;
    unsigned kept = 0;
    bool any_digit = false;
    bool in_fraction = false;
    for (const char character : text) {
        if (character == '.' && !in_fraction) {
            in_fraction = true;
            continue;
        }
        if (character < '0' || character > '9') {
            return false;
        }
        any_digit = true;
        if (in_fraction && kept == decimals) {
            continue;
        }
        kept += in_fraction;
        parsed = parsed * 10U + static_cast<unsigned>(character - '0');
        if (parsed > limit) {
            return false;
        }
    }
    for (; kept < decimals; ++kept) {
        parsed *= 10U;
    }
    if (!any_digit || parsed > limit) {
        return false;
    }
    const auto scaled = static_cast<std::int64_t>(parsed);
    value = static_cast<std::int32_t>(negative ? -scaled : scaled);
    return true;
}

/** @brief Formats an unsigned 64-bit integer in base 10 or 16, padded with leading zeros. */
IntegerText digits(std::uint64_t value, const int base, const unsigned width) {
    // Not std::to_chars: with a run-time base it links its code for every base from 2 to 36.
    const auto radix = static_cast<unsigned>(base);
    char raw[20];
    std::size_t first = sizeof(raw);
    do {
        raw[--first] = "0123456789ABCDEF"[value % radix];
        value /= radix;
    } while (value != 0U);
    while (first != 0U && sizeof(raw) - first < width) {
        raw[--first] = '0';
    }
    IntegerText out{};
    out.size = sizeof(raw) - first;
    std::memcpy(out.text, raw + first, out.size);
    return out;
}

/** @brief Formats an unsigned 64-bit integer in decimal. */
IntegerText decimal(const std::uint64_t value) {
    return digits(value, 10, 0U);
}

/** @brief Formats a signed 64-bit integer in decimal. */
IntegerText decimal(const std::int64_t value) {
    const auto magnitude = static_cast<std::uint64_t>(value);
    IntegerText out = digits(value < 0 ? 0U - magnitude : magnitude, 10, 0U);
    if (value < 0) {
        std::memmove(out.text + 1, out.text, ++out.size);
        out.text[0] = '-';
    }
    return out;
}

} // namespace newmota::support
