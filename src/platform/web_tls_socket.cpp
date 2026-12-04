/*
  web_tls_socket.cpp - BearSSL server for the native web adapters

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file web_tls_socket.cpp
 * @brief TLS 1.2 server on blocking lwIP sockets with timeouts (ESP, Beken, Bouffalo).
 *
 * Every connection has its own session. One task may serve several of them, one call at a time.
 */
#include "newmota/platform/web_tls_socket.h"

extern "C" {
#include "lwip/errno.h"
#include "lwip/sockets.h"
}

#include "newmota/platform/platform.h"
#include "newmota/platform/web_tls_identity_der.h"

#include "bearssl.h"
#include "newmota_crypto.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <new>
#include <utility>

namespace newmota::platform::web_tls_socket {
namespace {

// A browser may send records of up to 16 KiB, and a record is decrypted only when it is complete,
// so the input buffer holds the largest one. Our own records stay small to save memory.
constexpr std::size_t kOutputPayload = 2048U;
constexpr std::size_t kOutputOverhead = BR_SSL_BUFSIZE_OUTPUT - 16384U;
constexpr std::uint32_t kHandshakeMilliseconds = 12000U;
// A call returns after this time even when the client sends a few bytes again and again.
constexpr std::uint32_t kStepMilliseconds = 500U;

// Start of the SEC1 ECPrivateKey that the identity generator writes; the 32-byte scalar follows.
constexpr std::uint8_t kPrivateKeyHeader[] = {0x30U, 0x77U, 0x02U, 0x01U, 0x01U, 0x04U, 0x20U};
constexpr std::size_t kScalarSize = 32U;

} // namespace

// The TLS state is large, so it is allocated per connection.
struct Session {
    br_ssl_server_context server;
    int socket;
    std::size_t unsent; // Accepted payload whose record is not completely sent yet.
    std::array<unsigned char, BR_SSL_BUFSIZE_INPUT> input;
    std::array<unsigned char, kOutputPayload + kOutputOverhead> output;
};

namespace {

// Both point into the persistent identity, which outlives the server.
br_x509_certificate server_certificate{};
br_ec_private_key server_key{};
bool server_ready{};

// Results of advance() besides retry_read and retry_write.
constexpr int kReady = 1;
constexpr int kClosed = 0;
constexpr int kFailed = -1;

/** @brief Result of a socket call that moved no bytes. */
int socket_error(const int retry) {
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ? retry : kFailed;
}

/** @brief Sends pending record bytes; the socket may take only some of them. */
int send_records(Session& session) {
    auto& engine = session.server.eng;
    std::size_t size{};
    const auto* const data = br_ssl_engine_sendrec_buf(&engine, &size);
    const auto sent = ::send(session.socket, data, size, 0);
    if (sent <= 0)
        return socket_error(retry_write);
    br_ssl_engine_sendrec_ack(&engine, static_cast<std::size_t>(sent));
    return kReady;
}

/** @brief Receives bytes of the current record, never more than it still needs. */
int receive_record(Session& session) {
    auto& engine = session.server.eng;
    std::size_t size{};
    auto* const data = br_ssl_engine_recvrec_buf(&engine, &size);
    const auto received = ::recv(session.socket, data, size, 0);
    if (received == 0)
        return kFailed; // The connection ended without close-notify.
    if (received < 0)
        return socket_error(retry_read);
    br_ssl_engine_recvrec_ack(&engine, static_cast<std::size_t>(received));
    return kReady;
}

/** @brief Moves record bytes until the engine is in the wanted state and has nothing to send. */
int advance(Session& session, const unsigned wanted) {
    auto& engine = session.server.eng;
    const auto started = monotonic_milliseconds();
    for (;;) {
        const unsigned state = br_ssl_engine_current_state(&engine);
        if ((state & BR_SSL_CLOSED) != 0U)
            return br_ssl_engine_last_error(&engine) == BR_ERR_OK ? kClosed : kFailed;
        const bool sending = (state & BR_SSL_SENDREC) != 0U;
        if (!sending && (state & wanted) != 0U)
            return kReady;
        if (!sending && (state & BR_SSL_RECVREC) == 0U)
            return kFailed;
        if (monotonic_milliseconds() - started >= kStepMilliseconds)
            return sending ? retry_write : retry_read;
        const int result = sending ? send_records(session) : receive_record(session);
        if (result != kReady)
            return result;
    }
}

/**
 * @brief Prepares the engine for TLS 1.2 with ECDHE_ECDSA on P-256 and AES-128-GCM.
 * Current browsers offer this suite. Everything that depends on the TLS version is set here.
 */
bool start_session(Session& session, const std::uint8_t* const seed, const std::size_t seed_size) {
    auto& server = session.server;
    auto& engine = server.eng;
    constexpr std::uint16_t kSuites[] = {BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256};
    br_ssl_server_zero(&server);
    br_ssl_engine_set_versions(&engine, BR_TLS12, BR_TLS12);
    br_ssl_engine_set_suites(&engine, kSuites, sizeof(kSuites) / sizeof(kSuites[0]));
    br_ssl_engine_set_ec(&engine, &br_ec_p256_m15);
    br_ssl_engine_set_hash(&engine, br_sha256_ID, &br_sha256_vtable);
    br_ssl_engine_set_prf_sha256(&engine, br_tls12_sha256_prf);
    br_ssl_engine_set_aes_ctr(&engine, &br_aes_ct_ctr_vtable);
    br_ssl_engine_set_ghash(&engine, br_ghash_ctmul32);
    br_ssl_engine_set_gcm(&engine, &br_sslrec_in_gcm_vtable, &br_sslrec_out_gcm_vtable);
    br_ssl_engine_add_flags(&engine, BR_OPT_NO_RENEGOTIATION);
    br_ssl_server_set_single_ec(&server, &server_certificate, 1U, &server_key, BR_KEYTYPE_SIGN, 0U,
        &br_ec_p256_m15, br_ecdsa_i15_sign_asn1);
    br_ssl_engine_inject_entropy(&engine, seed, seed_size);
    br_ssl_engine_set_buffers_bidi(&engine, session.input.data(), session.input.size(),
        session.output.data(), session.output.size());
    return br_ssl_server_reset(&server) != 0;
}

/** @brief Clears keys and plaintext and frees the session. */
void release_session(Session* const session) {
    nm_crypto_zero(session, sizeof(Session));
    delete session;
}

} // namespace

bool start_server(const WebTlsIdentity& identity) {
    if (server_ready)
        return true;
    if (identity.certificate_size == 0U ||
        !std::equal(std::begin(kPrivateKeyHeader), std::end(kPrivateKeyHeader),
            identity.private_key.begin()))
        return false;
    // Without a working random source every handshake would fail, so do not listen at all.
    std::array<std::uint8_t, 32> sample{};
    if (!web_random(sample.data(), sample.size()))
        return false;
    // BearSSL only reads both, but its structures have no const pointers.
    server_certificate.data = const_cast<unsigned char*>(identity.certificate.data());
    server_certificate.data_len = identity.certificate_size;
    server_key.curve = BR_EC_secp256r1;
    server_key.x =
        const_cast<unsigned char*>(identity.private_key.data()) + sizeof(kPrivateKeyHeader);
    server_key.xlen = kScalarSize;
    server_ready = true;
    return true;
}

Session* accept_client(const int socket) {
    if (!server_ready || socket < 0)
        return nullptr;
    std::array<std::uint8_t, 32> seed{};
    if (!web_random(seed.data(), seed.size()))
        return nullptr;
    auto* const session = new (std::nothrow) Session;
    bool connected = false;
    if (session != nullptr) {
        session->socket = socket;
        session->unsent = 0U;
        connected = start_session(*session, seed.data(), seed.size());
    }
    nm_crypto_zero(seed.data(), seed.size());
    if (connected) {
        // Socket calls return after their timeout. Continue then, but do not let a stalled client
        // hold the web task.
        const auto started = monotonic_milliseconds();
        int result{};
        do {
            result = advance(*session, BR_SSL_SENDAPP);
        } while ((result == retry_read || result == retry_write) &&
                 monotonic_milliseconds() - started < kHandshakeMilliseconds);
        connected = result == kReady;
    }
    if (connected || session == nullptr)
        return session;
    release_session(session);
    return nullptr;
}

int read_tls(Session& session, void* const destination, const std::size_t size) {
    if (destination == nullptr || size == 0U)
        return kFailed;
    const int result = advance(session, BR_SSL_RECVAPP);
    if (result != kReady)
        return result;
    auto& engine = session.server.eng;
    std::size_t available{};
    const auto* const source = br_ssl_engine_recvapp_buf(&engine, &available);
    const auto count = std::min(size, available);
    std::memcpy(destination, source, count);
    br_ssl_engine_recvapp_ack(&engine, count);
    return static_cast<int>(count);
}

std::size_t pending_tls(const Session& session) {
    std::size_t available{};
    (void)br_ssl_engine_recvapp_buf(&session.server.eng, &available);
    return available;
}

int write_tls(Session& session, const void* const source, const std::size_t size) {
    if (source == nullptr || size == 0U)
        return kFailed;
    auto& engine = session.server.eng;
    int result = advance(session, BR_SSL_SENDAPP);
    if (result == kReady && session.unsent == 0U) {
        std::size_t capacity{};
        auto* const record = br_ssl_engine_sendapp_buf(&engine, &capacity);
        session.unsent = std::min(size, capacity);
        std::memcpy(record, source, session.unsent);
        br_ssl_engine_sendapp_ack(&engine, session.unsent);
        br_ssl_engine_flush(&engine, 0);
        result = advance(session, BR_SSL_SENDAPP);
    }
    if (result != kReady)
        return result == kClosed ? kFailed : result;
    return static_cast<int>(std::exchange(session.unsent, 0U));
}

void wait_retry(const Session& session, const int result) {
    fd_set sockets;
    FD_ZERO(&sockets);
    FD_SET(session.socket, &sockets);
    timeval timeout{0, 100000};
    (void)select(session.socket + 1, result == retry_read ? &sockets : nullptr,
        result == retry_write ? &sockets : nullptr, nullptr, &timeout);
}

void close_tls(Session* const session) {
    if (session == nullptr)
        return;
    auto& engine = session->server.eng;
    const auto started = monotonic_milliseconds();
    br_ssl_engine_close(&engine);
    while ((br_ssl_engine_current_state(&engine) & BR_SSL_SENDREC) != 0U &&
           monotonic_milliseconds() - started < kStepMilliseconds &&
           send_records(*session) == kReady) {}
    release_session(session);
}

} // namespace newmota::platform::web_tls_socket
