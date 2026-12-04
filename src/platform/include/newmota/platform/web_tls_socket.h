/*
  web_tls_socket.h - bounded BearSSL socket transport for native web adapters

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include "newmota/platform/web.h"

#include <cstddef>

namespace newmota::platform::web_tls_socket {

/**
 * @brief Prepares the single-client TLS server around a persistent identity.
 * @param identity Must stay valid and unchanged; the server reads it in every handshake.
 * @return False for an unusable identity or without a random source; nothing may listen then.
 */
[[nodiscard]] bool start_server(const WebTlsIdentity& identity);
/**
 * @brief Runs a TLS handshake on the accepted socket within a bounded time.
 * @param socket A blocking socket with receive and send timeouts. The caller closes it.
 */
[[nodiscard]] bool accept_client(int socket);
constexpr int retry_read = -2;
constexpr int retry_write = -3;
/** @brief Waits briefly for the socket readiness requested by a retry result. */
void wait_retry(int result);
/**
 * @brief Reads decrypted bytes from the active TLS socket.
 * @return The number of bytes, 0 after the client's close-notify, a retry value, or -1.
 *         No decrypted bytes are left after retry_read, so waiting for the socket is safe.
 */
[[nodiscard]] int read_tls(void* destination, std::size_t size);
/**
 * @brief Writes one encrypted record, which may take only a part of the data.
 * @return The number of bytes after the socket took the whole record, a retry value, or -1.
 *         After a retry value, call again with the same data.
 */
[[nodiscard]] int write_tls(const void* source, std::size_t size);
/** @brief Sends close-notify when possible and releases the session before its socket is closed. */
void close_tls();

} // namespace newmota::platform::web_tls_socket
