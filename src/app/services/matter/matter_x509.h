/*
  matter_x509.h - checks of values a Matter controller provisions for TLS and NTP

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file matter_x509.h
 * @brief X.509 decoding for TLS Certificate Management and server names for Time Synchronization.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace newmota::matter {

inline constexpr std::size_t kP256PointSize = 65;

enum class CertificateCheck : std::uint8_t { valid, invalid, no_memory };

/**
 * @brief Decodes one DER certificate and tests its validity period.
 * @param now Unix seconds, or 0 while the time is unknown, which leaves the period unchecked.
 * @param point Receives the uncompressed point of a P-256 key.
 * @param point_size kP256PointSize, or 0 for any other key.
 */
[[nodiscard]] CertificateCheck check_certificate(const std::uint8_t* der, std::size_t size,
    std::uint32_t now, std::uint8_t (&point)[kP256PointSize], std::size_t& point_size);

/** @brief Accepts a domain name with at least one dot, an IPv4 address or an IPv6 address. */
[[nodiscard]] bool valid_server_name(std::string_view text);

} // namespace newmota::matter
