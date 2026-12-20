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

enum class TlsStartResult : std::uint8_t { started, no_memory, failed, time_unavailable };

/** @brief Optional user CA certificate, one PEM certificate trusted beside the built-in roots. */
inline constexpr char kTlsUserCaPath[] = "/ca.pem";

/** @brief What the application found at kTlsUserCaPath. */
enum class TlsUserCa : std::uint8_t {
    missing,  ///< No file or no mounted filesystem: only the built-in roots apply.
    loaded,   ///< The text was copied.
    unusable, ///< Too large or unreadable: the connection fails.
};

/** @brief Copies the user CA file into caller-owned storage. */
using TlsUserCaReader = TlsUserCa (*)(char* text, std::size_t capacity, std::size_t& size);

/**
 * @brief One owner's TLS 1.2 client connection over a plain TcpStream.
 *
 * Idle, the object holds only a pointer. start() allocates the session with its full-size
 * record buffer; close() and the destructor free it. Each owner keeps its own object, so
 * several sessions can exist at once. Calls are serialized by the application loop, and the
 * caller keeps the stream open while the session exists. Pin sessions authenticate the
 * leaf by digest; CA sessions validate its chain, dates and host name.
 */
class TlsClient final {
  public:
    TlsClient();
    ~TlsClient();
    TlsClient(const TlsClient&) = delete;
    TlsClient& operator=(const TlsClient&) = delete;

    /**
     * @brief Replaces any session and starts a handshake that accepts only the pinned leaf.
     * @param host Sent as SNI unless it is an IP address; no name is checked.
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

    /**
     * @brief Binds what CA sessions need from the application.
     * @param clock Returns UTC seconds, or zero until its time is valid.
     * @param user_ca Reads the user CA file; called at each start_ca().
     */
    static void bind_ca(std::uint32_t (*clock)(), TlsUserCaReader user_ca);
    /** @brief Reports whether the clock can currently validate certificate dates. */
    [[nodiscard]] static bool ca_time_ready();
    /**
     * @brief Starts a handshake that checks chain, dates and host name.
     *
     * The built-in roots and the user CA file are trusted; a user CA that is not a CA
     * certificate is trusted as the server's own, with the same date and host name checks.
     * @param host Copied; 1 to 127 characters. Matched as text, also an IP address, against
     *        the leaf's dNSName entries, or its CN without such entries. Sent as SNI unless it
     *        is an IP address.
     * @return time_unavailable before the clock is valid; failed also for an unusable user CA
     *         file, which is logged.
     */
    [[nodiscard]] TlsStartResult start_ca(TcpStream stream, const char* host);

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
     * @brief Copies the SHA-256 of the leaf's SubjectPublicKeyInfo, accepted or not.
     * @return False before the leaf was received, when its key could not be found, or in a
     *         session with a whole-certificate pin.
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

    [[nodiscard]] TlsStartResult start_pinned(
        TcpStream stream, const char* host, const TlsKeyPins& pins, bool key_pins);
    [[nodiscard]] TlsStartResult start_session(TcpStream stream, const char* host);
};

} // namespace newmota::platform
