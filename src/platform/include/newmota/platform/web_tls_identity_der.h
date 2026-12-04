/*
  web_tls_identity_der.h - DER server identity of the BearSSL generator (ESP, Beken, Bouffalo)

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace newmota::platform {

/** @brief Bounded persistent server identity supplied to an HTTPS adapter. */
struct WebTlsIdentity final {
    std::array<std::uint8_t, 640> certificate{}; // X.509 DER
    std::size_t certificate_size{};
    std::array<std::uint8_t, 121> private_key{}; // SEC1 ECPrivateKey DER of a P-256 key
};

} // namespace newmota::platform
