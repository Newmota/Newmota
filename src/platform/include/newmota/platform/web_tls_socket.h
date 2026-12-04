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

/** @brief One TLS connection, which exists from a successful handshake until close_tls(). */
struct Session;

/**
 * @brief Prepares the TLS server around a persistent identity.
 * @param identity Must stay valid and unchanged; the server reads it in every handshake.
 * @return False for an unusable identity or without a random source; nothing may listen then.
 */
[[nodiscard]] bool start_server(const WebTlsIdentity& identity);
/**
 * @brief Runs a TLS handshake on the accepted socket within a bounded time.
 * @param socket A blocking socket with receive and send timeouts. The caller closes it, after
 *               close_tls() if there is a session.
 * @return The session, or nullptr if the handshake failed or there is not enough memory.
 */
[[nodiscard]] Session* accept_client(int socket);
constexpr int retry_read = -2;
constexpr int retry_write = -3;
/** @brief Waits briefly for the socket readiness requested by a retry result. */
void wait_retry(const Session& session, int result);
/**
 * @brief Reads decrypted bytes.
 * @return The number of bytes, 0 after the client's close-notify, a retry value, or -1.
 *         No decrypted bytes are left after retry_read, so waiting for the socket is safe.
 */
[[nodiscard]] int read_tls(Session& session, void* destination, std::size_t size);
/** @brief Returns the decrypted bytes that read_tls() gives without touching the socket. */
[[nodiscard]] std::size_t pending_tls(const Session& session);
/**
 * @brief Writes one encrypted record, which may take only a part of the data.
 * @return The number of bytes after the socket took the whole record, a retry value, or -1.
 *         After a retry value, call again with the same data.
 */
[[nodiscard]] int write_tls(Session& session, const void* source, std::size_t size);
/** @brief Sends close-notify when possible and frees the session; nullptr is ignored. */
void close_tls(Session* session);

} // namespace newmota::platform::web_tls_socket
