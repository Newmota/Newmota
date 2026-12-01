/*
  webclient_tls.h - outbound certificate-pinned TLS for Berry

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file webclient_tls.h
 * @brief Adds TLS to an established webclient TCP connection.
 */
#pragma once

#include "newmota/platform/tcp_stream.h"

#include <array>

namespace newmota::platform::webclient_tls {

using CertificatePin = std::array<std::uint8_t, 32U>;

enum class StartResult { started, no_memory, failed };

/** @brief Allocates a session and starts a TLS 1.2 handshake using an exact SHA-256 leaf pin. */
[[nodiscard]] StartResult start(TcpStream stream, const char* host, const CertificatePin& pin);
/** @brief Drives the nonblocking handshake. */
[[nodiscard]] TcpStreamIoState handshake();
/** @brief Reads up to capacity application bytes from the active session. */
[[nodiscard]] TcpStreamIoResult read(std::uint8_t* output, std::size_t capacity);
/** @brief Copies a fragment into the current TLS record and advances transmission. */
[[nodiscard]] TcpStreamIoResult write(const std::uint8_t* input, std::size_t size);
/** @brief Flushes a pending TLS record and advances transmission. */
[[nodiscard]] TcpStreamIoState flush();
/** @brief Releases the session and record buffer. */
void close();

} // namespace newmota::platform::webclient_tls
