/*
  tls_client.h - outbound BearSSL TLS client sessions

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file tls_client.h
 * @brief Adds TLS to an established nonblocking TCP stream, one session per owner.
 */
#pragma once

#include "newmota/platform/tcp_stream.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace newmota::platform {

/** @brief SHA-256 of the server's whole leaf certificate in DER. */
using TlsCertificatePin = std::array<std::uint8_t, 32U>;

enum class TlsStartResult : std::uint8_t { started, no_memory, failed };

/**
 * @brief One owner's TLS 1.2 client connection over a plain TcpStream.
 *
 * Idle, the object holds only a pointer. start() allocates the session with its full-size
 * record buffer; close() and the destructor free it. Each owner keeps its own object, so
 * several sessions can exist at once. Calls are serialized by the application loop, and the
 * caller keeps the stream open while the session exists.
 */
class TlsClient final {
  public:
    TlsClient();
    ~TlsClient();
    TlsClient(const TlsClient&) = delete;
    TlsClient& operator=(const TlsClient&) = delete;

    /**
     * @brief Replaces any session and starts a handshake that accepts only the pinned leaf.
     * @param host Sent as SNI unless it is a numeric address; no name is checked.
     * @return no_memory when the session cannot be allocated; failed without random seed
     *         bytes or when the engine refuses to start. No session exists after a failure.
     */
    [[nodiscard]] TlsStartResult start(
        TcpStream stream, const char* host, const TlsCertificatePin& pin);

    /** @name Session I/O
     * Valid only between a successful start() and close().
     * @{
     */
    /** @brief Drives the nonblocking handshake; progressed once application data can flow. */
    [[nodiscard]] TcpStreamIoState handshake();
    /** @brief Reads up to capacity application bytes. */
    [[nodiscard]] TcpStreamIoResult read(std::uint8_t* output, std::size_t capacity);
    /** @brief Copies a fragment into the current TLS record and advances transmission. */
    [[nodiscard]] TcpStreamIoResult write(const std::uint8_t* input, std::size_t size);
    /** @brief Flushes a pending TLS record and advances transmission. */
    [[nodiscard]] TcpStreamIoState flush();
    /** @} */

    /** @brief Releases the session and its record buffer; the stream stays open. */
    void close();

  private:
    struct Session;
    std::unique_ptr<Session> session_{};
};

} // namespace newmota::platform
