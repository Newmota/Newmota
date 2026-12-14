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

/** @brief One SHA-256 digest, as used by certificate and public-key pins. */
using TlsDigest = std::array<std::uint8_t, 32U>;

/** @brief SHA-256 of the server's whole leaf certificate in DER. */
using TlsCertificatePin = TlsDigest;

/**
 * @brief Accepted SHA-256 digests of the leaf's SubjectPublicKeyInfo DER.
 *
 * The value is what `openssl x509 -pubkey -noout | openssl pkey -pubin -outform der |
 * openssl dgst -sha256` prints. A match in either slot accepts; an all-zero slot is empty.
 */
struct TlsKeyPins final {
    std::array<TlsDigest, 2U> slots{};
};

enum class TlsStartResult : std::uint8_t { started, no_memory, failed };

/**
 * @brief One owner's TLS 1.2 client connection over a plain TcpStream.
 *
 * Idle, the object holds only a pointer. start() allocates the session with its full-size
 * record buffer; close() and the destructor free it. Each owner keeps its own object, so
 * several sessions can exist at once. Calls are serialized by the application loop, and the
 * caller keeps the stream open while the session exists. A pin is the only check: no chain,
 * date or name is verified.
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

    /**
     * @brief Like the leaf pin, but accepts the leaf whose public key matches a slot.
     *
     * The session needs no stream I/O until handshake(), so an owner may start it before it
     * opens @p stream. server_key() reports the key seen, matched or not.
     */
    [[nodiscard]] TlsStartResult start(TcpStream stream, const char* host, const TlsKeyPins& pins);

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

    /**
     * @brief Reports whether received bytes hold the single record buffer.
     *
     * While true, write() cannot take data; the owner reads first.
     */
    [[nodiscard]] bool receive_pending() const;

    /**
     * @brief Counts the encrypted bytes taken from the stream, wrapping.
     *
     * A change shows transport progress while read() still waits for a complete record.
     */
    [[nodiscard]] std::uint32_t received() const;

    /** @brief Returns the BearSSL error that ended the session, or 0. */
    [[nodiscard]] int last_error() const;

    /**
     * @brief Copies the SHA-256 of the leaf's SubjectPublicKeyInfo of a key-pinned session.
     * @return False before the leaf was received or when its key could not be found.
     */
    [[nodiscard]] bool server_key(TlsDigest& digest) const;

    /** @brief Queues a close_notify alert and tries once to hand it to the stream. */
    void close_notify();
    /** @} */

    /** @brief Releases the session and its record buffer; the stream stays open. */
    void close();

  private:
    struct Session;
    std::unique_ptr<Session> session_{};

    [[nodiscard]] TlsStartResult start_session(TcpStream stream, const char* host);
};

} // namespace newmota::platform
