/*
  tls_fingerprint.h - Tasmota-style SHA-256 fingerprint text

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file tls_fingerprint.h
 * @brief Parses and prints 32-byte TLS fingerprints as Tasmota's MqttFingerprint does.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace newmota::support {

using Fingerprint = std::array<std::uint8_t, 32U>;
/** @brief Uppercase hex pairs separated by spaces, NUL-terminated. */
using FingerprintText = std::array<char, 3U * sizeof(Fingerprint)>;

/** @brief Parses 64 hex digits; spaces, colons and dashes between them are ignored. */
[[nodiscard]] inline bool parse_fingerprint(const std::string_view text, Fingerprint& output) {
    Fingerprint value{};
    std::size_t digits = 0U;
    for (const char c : text) {
        if (c == ' ' || c == ':' || c == '-')
            continue;
        unsigned nibble = 0U;
        if (c >= '0' && c <= '9')
            nibble = static_cast<unsigned>(c - '0');
        else if (c >= 'a' && c <= 'f')
            nibble = static_cast<unsigned>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            nibble = static_cast<unsigned>(c - 'A' + 10);
        else
            return false;
        if (digits == value.size() * 2U)
            return false;
        auto& byte = value[digits / 2U];
        byte = static_cast<std::uint8_t>(byte << 4U | nibble);
        ++digits;
    }
    if (digits != value.size() * 2U)
        return false;
    output = value;
    return true;
}

/** @brief Formats a fingerprint as Tasmota prints it: uppercase hex pairs and spaces. */
[[nodiscard]] inline FingerprintText fingerprint_text(const Fingerprint& value) {
    constexpr char kHex[] = "0123456789ABCDEF";
    FingerprintText text{};
    for (std::size_t i = 0U; i < value.size(); ++i) {
        text[i * 3U] = kHex[value[i] >> 4U];
        text[i * 3U + 1U] = kHex[value[i] & 0x0fU];
        text[i * 3U + 2U] = i + 1U < value.size() ? ' ' : '\0';
    }
    return text;
}

} // namespace newmota::support
