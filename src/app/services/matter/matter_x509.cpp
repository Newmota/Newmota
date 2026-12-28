/*
  matter_x509.cpp - checks of values a Matter controller provisions for TLS and NTP

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "services/matter/matter_x509.h"

extern "C" {
#include "bearssl.h"
}

#include <cstring>
#include <memory>
#include <new>

namespace newmota::matter {
namespace {

/** @brief Tests that one DER SEQUENCE fills the buffer; the decoder ignores what follows it. */
[[nodiscard]] bool one_sequence(const std::uint8_t* const der, const std::size_t size) {
    if (size < 2U || der[0] != 0x30U)
        return false;
    const std::size_t extra = der[1] < 0x80U ? 0U : der[1] & 0x7FU;
    if (extra > 2U || size < 2U + extra)
        return false;
    std::size_t length = extra == 0U ? der[1] : 0U;
    for (std::size_t index = 0; index < extra; ++index)
        length = length << 8U | der[2U + index];
    return length == size - 2U - extra;
}

/** @brief Orders the decoder's calendar, days since year 0 and seconds, against Unix seconds. */
[[nodiscard]] std::int64_t unix_seconds(const std::uint32_t days, const std::uint32_t seconds) {
    constexpr std::int64_t kDaysToUnixEpoch = 719528;
    return (static_cast<std::int64_t>(days) - kDaysToUnixEpoch) * 86400 + seconds;
}

[[nodiscard]] bool valid_ipv6(std::string_view text) {
    unsigned groups = 0;
    bool compressed = false;
    if (text.substr(0, 2) == "::") {
        compressed = true;
        text.remove_prefix(2);
    }
    while (!text.empty()) {
        std::size_t digits = 0;
        while (digits < text.size() && ((text[digits] >= '0' && text[digits] <= '9') ||
                                           (text[digits] >= 'a' && text[digits] <= 'f') ||
                                           (text[digits] >= 'A' && text[digits] <= 'F')))
            ++digits;
        if (digits == 0U || digits > 4U)
            return false;
        ++groups;
        text.remove_prefix(digits);
        if (text.empty())
            break;
        if (text.substr(0, 2) == "::" && !compressed) {
            compressed = true;
            text.remove_prefix(2);
        } else if (text[0] == ':' && text.size() > 1U) {
            text.remove_prefix(1);
        } else {
            return false;
        }
    }
    return compressed ? groups < 8U : groups == 8U;
}

} // namespace

CertificateCheck check_certificate(const std::uint8_t* const der, const std::size_t size,
    const std::uint32_t now, std::uint8_t (&point)[kP256PointSize], std::size_t& point_size) {
    point_size = 0;
    if (!one_sequence(der, size))
        return CertificateCheck::invalid;
    const std::unique_ptr<br_x509_decoder_context> decoder{
        new (std::nothrow) br_x509_decoder_context};
    if (!decoder)
        return CertificateCheck::no_memory;
    br_x509_decoder_init(decoder.get(), nullptr, nullptr, nullptr, nullptr);
    br_x509_decoder_push(decoder.get(), der, size);
    const br_x509_pkey* const key = br_x509_decoder_get_pkey(decoder.get());
    if (key == nullptr)
        return CertificateCheck::invalid;
    if (now != 0U && (now < unix_seconds(decoder->notbefore_days, decoder->notbefore_seconds) ||
                         now > unix_seconds(decoder->notafter_days, decoder->notafter_seconds)))
        return CertificateCheck::invalid;
    if (key->key_type == BR_KEYTYPE_EC && key->key.ec.curve == BR_EC_secp256r1 &&
        key->key.ec.qlen == kP256PointSize) {
        std::memcpy(point, key->key.ec.q, kP256PointSize);
        point_size = kP256PointSize;
    }
    return CertificateCheck::valid;
}

bool valid_server_name(const std::string_view text) {
    if (text.find(':') != std::string_view::npos)
        return valid_ipv6(text);
    bool dotted = false;
    char previous = '.';
    for (const char character : text) {
        const bool alphanumeric = (character >= '0' && character <= '9') ||
                                  (character >= 'a' && character <= 'z') ||
                                  (character >= 'A' && character <= 'Z');
        if (!alphanumeric && character != '-' && character != '.')
            return false;
        if (character == '.') {
            if (previous == '.')
                return false;
            dotted = true;
        }
        previous = character;
    }
    return dotted && previous != '.';
}

} // namespace newmota::matter
