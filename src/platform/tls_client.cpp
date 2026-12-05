/*
  tls_client.cpp - portable outbound BearSSL TLS client sessions

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file tls_client.cpp
 * @brief Adapts the BearSSL client engine to a nonblocking TcpStream.
 */
#include "newmota/platform/tls_client.h"

#include "newmota/platform/crypto_random.h"

extern "C" {
#include "bearssl.h"
}

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <string_view>

namespace newmota::platform {
namespace {

/** @brief Verifies the pinned leaf and exposes its decoded key for ECDHE signature verification. */
struct LeafValidator {
    const br_x509_class* vtable{};
    TlsCertificatePin expected{};
    br_sha256_context digest{};
    br_x509_decoder_context decoder{};
    bool leaf_seen{};
    bool reading_leaf{};
    bool matched{};

    static void start_chain(const br_x509_class** context, const char*) {
        auto& self = *reinterpret_cast<LeafValidator*>(context);
        self.leaf_seen = false;
        self.reading_leaf = false;
        self.matched = false;
    }

    static void start_cert(const br_x509_class** context, std::uint32_t) {
        auto& self = *reinterpret_cast<LeafValidator*>(context);
        self.reading_leaf = !self.leaf_seen;
        self.leaf_seen = true;
        if (self.reading_leaf) {
            br_sha256_init(&self.digest);
            br_x509_decoder_init(&self.decoder, nullptr, nullptr, nullptr, nullptr);
        }
    }

    static void append(
        const br_x509_class** context, const unsigned char* data, const std::size_t size) {
        auto& self = *reinterpret_cast<LeafValidator*>(context);
        if (self.reading_leaf) {
            br_sha256_update(&self.digest, data, size);
            br_x509_decoder_push(&self.decoder, data, size);
        }
    }

    static void end_cert(const br_x509_class** context) {
        auto& self = *reinterpret_cast<LeafValidator*>(context);
        if (!self.reading_leaf)
            return;
        TlsCertificatePin actual{};
        br_sha256_out(&self.digest, actual.data());
        self.matched = actual == self.expected && br_x509_decoder_last_error(&self.decoder) == 0;
    }

    static unsigned end_chain(const br_x509_class** context) {
        const auto& self = *reinterpret_cast<const LeafValidator*>(context);
        return self.matched ? 0U : BR_ERR_X509_NOT_TRUSTED;
    }

    static const br_x509_pkey* get_key(const br_x509_class* const* context, unsigned* usage) {
        const auto& self = *reinterpret_cast<const LeafValidator*>(context);
        if (!self.matched)
            return nullptr;
        if (usage)
            *usage = BR_KEYTYPE_SIGN;
        return &self.decoder.pkey;
    }
};

constexpr br_x509_class kLeafValidator = {sizeof(LeafValidator), LeafValidator::start_chain,
    LeafValidator::start_cert, LeafValidator::append, LeafValidator::end_cert,
    LeafValidator::end_chain, LeafValidator::get_key};

/** @brief Pumps encrypted bytes until the engine can accept or deliver application data. */
TcpStreamIoState advance(
    br_ssl_engine_context& engine, const TcpStream& stream, unsigned wanted, const bool sending) {
    for (unsigned count = 0U; count < 8U; ++count) {
        const unsigned state = br_ssl_engine_current_state(&engine);
        if (state & BR_SSL_CLOSED)
            return br_ssl_engine_last_error(&engine) == 0 ? TcpStreamIoState::closed
                                                          : TcpStreamIoState::failed;
        std::size_t size{};
        if (state & BR_SSL_SENDREC) {
            const auto* data = br_ssl_engine_sendrec_buf(&engine, &size);
            const auto result = stream.write(stream.context, data, size);
            if (result.state != TcpStreamIoState::progressed)
                return result.state == TcpStreamIoState::would_block ? result.state
                                                                     : TcpStreamIoState::failed;
            br_ssl_engine_sendrec_ack(&engine, result.size);
        } else if (state & wanted) {
            return TcpStreamIoState::progressed;
        } else if (sending && (state & BR_SSL_RECVAPP)) {
            return TcpStreamIoState::failed;
        } else if (state & BR_SSL_RECVREC) {
            auto* data = br_ssl_engine_recvrec_buf(&engine, &size);
            const auto result = stream.read(stream.context, data, size);
            if (result.state != TcpStreamIoState::progressed)
                return result.state == TcpStreamIoState::would_block ? result.state
                                                                     : TcpStreamIoState::failed;
            br_ssl_engine_recvrec_ack(&engine, result.size);
        } else {
            return TcpStreamIoState::failed;
        }
    }
    return TcpStreamIoState::would_block;
}

// One full-size record accommodates peers without maximum-fragment negotiation.
using RecordBuffer = std::array<unsigned char, BR_SSL_BUFSIZE_MONO>;
using Seed = unsigned char[32];

/**
 * @brief Configures the engine shared by every validator and starts the handshake.
 * @param validator The owner's validator; it and @p record live as long as @p client.
 * @return False when the engine refuses to start.
 */
bool start_engine(br_ssl_client_context& client, const br_x509_class** validator,
    RecordBuffer& record, const char* host, const Seed& entropy) {
    auto& engine = client.eng;
    constexpr std::uint16_t suites[] = {
        BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256};
    br_ssl_client_zero(&client);
    br_ssl_engine_set_versions(&engine, BR_TLS12, BR_TLS12);
    br_ssl_engine_set_suites(&engine, suites, sizeof(suites) / sizeof(suites[0]));
    br_ssl_engine_set_x509(&engine, validator);
    br_ssl_engine_set_ec(&engine, &br_ec_all_m15);
    br_ssl_engine_set_ecdsa(&engine, br_ecdsa_i15_vrfy_asn1);
    br_ssl_engine_set_rsavrfy(&engine, br_rsa_i15_pkcs1_vrfy);
    br_ssl_engine_set_hash(&engine, br_sha256_ID, &br_sha256_vtable);
    br_ssl_engine_set_hash(&engine, br_sha384_ID, &br_sha384_vtable);
    br_ssl_engine_set_hash(&engine, br_sha512_ID, &br_sha512_vtable);
    br_ssl_engine_set_prf_sha256(&engine, br_tls12_sha256_prf);
    br_ssl_engine_set_aes_ctr(&engine, &br_aes_ct_ctr_vtable);
    br_ssl_engine_set_ghash(&engine, br_ghash_ctmul32);
    br_ssl_engine_set_gcm(&engine, &br_sslrec_in_gcm_vtable, &br_sslrec_out_gcm_vtable);
    br_ssl_engine_add_flags(&engine, BR_OPT_NO_RENEGOTIATION);
    br_ssl_engine_set_buffer(&engine, record.data(), record.size(), 0);
    br_ssl_engine_inject_entropy(&engine, entropy, sizeof(entropy));
    const bool numeric =
        std::string_view(host).find_first_not_of("0123456789.") == std::string_view::npos;
    return br_ssl_client_reset(&client, numeric ? nullptr : host, 0) != 0;
}

} // namespace

struct TlsClient::Session {
    TcpStream stream{};
    br_ssl_client_context client{};
    LeafValidator leaf{};
    RecordBuffer record{};
};

TlsClient::TlsClient() = default;
TlsClient::~TlsClient() = default;

TlsStartResult TlsClient::start(
    const TcpStream stream, const char* host, const TlsCertificatePin& pin) {
    close();
    Seed entropy;
    if (crypto_random(entropy, sizeof(entropy)) != CryptoRandomResult::success)
        return TlsStartResult::failed;
    session_.reset(new (std::nothrow) Session);
    auto result = session_ ? TlsStartResult::failed : TlsStartResult::no_memory;
    if (session_) {
        auto& state = *session_;
        state.stream = stream;
        state.leaf.vtable = &kLeafValidator;
        state.leaf.expected = pin;
        if (start_engine(state.client, &state.leaf.vtable, state.record, host, entropy))
            result = TlsStartResult::started;
    }
    for (volatile auto& byte : entropy)
        byte = 0U;
    if (result != TlsStartResult::started)
        close();
    return result;
}

TcpStreamIoState TlsClient::handshake() {
    return advance(session_->client.eng, session_->stream, BR_SSL_SENDAPP, false);
}

TcpStreamIoResult TlsClient::read(std::uint8_t* output, const std::size_t capacity) {
    auto& engine = session_->client.eng;
    const auto state = advance(engine, session_->stream, BR_SSL_RECVAPP, false);
    if (state != TcpStreamIoState::progressed)
        return {state, 0U};
    std::size_t size{};
    const auto* source = br_ssl_engine_recvapp_buf(&engine, &size);
    size = std::min(capacity, size);
    std::memcpy(output, source, size);
    br_ssl_engine_recvapp_ack(&engine, size);
    return {TcpStreamIoState::progressed, size};
}

TcpStreamIoResult TlsClient::write(const std::uint8_t* input, const std::size_t size) {
    auto& engine = session_->client.eng;
    const auto state = advance(engine, session_->stream, BR_SSL_SENDAPP, true);
    if (state != TcpStreamIoState::progressed)
        return {state, 0U};
    std::size_t capacity{};
    auto* destination = br_ssl_engine_sendapp_buf(&engine, &capacity);
    const auto amount = std::min(size, capacity);
    std::memcpy(destination, input, amount);
    br_ssl_engine_sendapp_ack(&engine, amount);
    return {TcpStreamIoState::progressed, amount};
}

TcpStreamIoState TlsClient::flush() {
    auto& engine = session_->client.eng;
    br_ssl_engine_flush(&engine, 0);
    return advance(engine, session_->stream, BR_SSL_SENDAPP | BR_SSL_RECVREC, true);
}

void TlsClient::close() {
    session_.reset();
}

} // namespace newmota::platform
