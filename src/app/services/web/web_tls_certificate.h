/*
  web_tls_certificate.h - P-256 key and self-signed server certificate on BearSSL

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include "newmota/platform/web_tls_identity_der.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace newmota {

/** @brief Names the certificate is valid for; an empty or 0.0.0.0 address is left out. */
struct WebTlsNames final {
    std::string_view hostname;
    std::string_view station_address;
    std::string_view access_point_address;
};

/** @brief Seed size of create_web_tls_identity(). */
inline constexpr std::size_t kWebTlsSeedSize = 64;

/**
 * @brief Creates a P-256 key and its self-signed certificate.
 * @param seed kWebTlsSeedSize bytes from a hardware random source; the key depends on nothing else.
 * @return False for a hostname that cannot be a DNS name; the identity is then unusable.
 */
[[nodiscard]] bool create_web_tls_identity(
    const std::uint8_t* seed, const WebTlsNames& names, platform::WebTlsIdentity& identity);

} // namespace newmota
