/*
  web_tls_identity_pem.h - PEM server identity of the mbedTLS generator (AmebaD, Pico)

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <array>
#include <cstddef>

namespace newmota::platform {

/** @brief Bounded persistent server identity supplied to an HTTPS adapter. */
struct WebTlsIdentity final {
    std::array<char, 2048> certificate_pem{};
    std::array<char, 1024> private_key_pem{};
    std::size_t certificate_size{};
    std::size_t private_key_size{};
};

} // namespace newmota::platform
