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

/**
 * @brief Finds the SubjectPublicKeyInfo in a leaf certificate's DER as it streams in.
 *
 * Certificate and TBSCertificate are entered; in TBSCertificate the optional [0] version
 * is skipped, then serial number, signature algorithm, issuer, validity and subject. The
 * sixth field, tag and length included, goes to the digest. DER that does not fit this
 * shape, or a length above 32 bits, stops the search.
 */
class KeyLocator final {
  public:
    /** @brief Feeds certificate bytes and hashes those of the SubjectPublicKeyInfo. */
    void push(const unsigned char* data, std::size_t size, br_sha256_context& digest) {
        while (size != 0U && phase_ != Phase::found && phase_ != Phase::invalid) {
            if (phase_ == Phase::header) {
                header_[header_size_++] = *data++;
                --size;
                header_complete(digest);
                continue;
            }
            const auto amount = std::min<std::size_t>(size, remaining_);
            if (phase_ == Phase::key)
                br_sha256_update(&digest, data, amount);
            data += amount;
            size -= amount;
            remaining_ -= static_cast<std::uint32_t>(amount);
            if (remaining_ == 0U)
                phase_ = phase_ == Phase::key ? Phase::found : Phase::header;
        }
    }

    /** @brief Reports whether the whole SubjectPublicKeyInfo went to the digest. */
    [[nodiscard]] bool found() const { return phase_ == Phase::found; }

  private:
    enum class Phase : std::uint8_t { header, skip, key, found, invalid };

    /** @brief Acts on one tag and length once all their bytes have arrived. */
    void header_complete(br_sha256_context& digest) {
        if (header_size_ == 1U) {
            if ((header_[0] & 0x1fU) == 0x1fU)
                phase_ = Phase::invalid; // no multi-byte tags in these fields
            return;
        }
        const unsigned first = header_[1];
        const std::size_t extra = first < 0x80U ? 0U : first & 0x7fU;
        if (first == 0x80U || extra > 4U) {
            phase_ = Phase::invalid;
            return;
        }
        if (header_size_ < 2U + extra)
            return;
        std::uint32_t length = first < 0x80U ? first : 0U;
        for (std::size_t i = 0U; i < extra; ++i)
            length = length << 8U | header_[2U + i];
        const unsigned tag = header_[0];
        const auto header_size = header_size_;
        header_size_ = 0U;
        remaining_ = length;
        if (depth_ < 2U) {
            // Certificate, then TBSCertificate: both SEQUENCEs whose content follows.
            phase_ = tag == 0x30U ? Phase::header : Phase::invalid;
            ++depth_;
            return;
        }
        if (fields_ == 0U && !version_seen_ && tag == 0xa0U) {
            version_seen_ = true;
            phase_ = length == 0U ? Phase::header : Phase::skip;
            return;
        }
        if (fields_ == 5U) {
            if (tag != 0x30U || length == 0U) {
                phase_ = Phase::invalid;
                return;
            }
            br_sha256_update(&digest, header_.data(), header_size);
            phase_ = Phase::key;
            return;
        }
        ++fields_;
        phase_ = length == 0U ? Phase::header : Phase::skip;
    }

    std::array<unsigned char, 6U> header_{};
    std::uint32_t remaining_{};
    std::uint8_t header_size_{};
    std::uint8_t depth_{};
    std::uint8_t fields_{};
    bool version_seen_{};
    Phase phase_{Phase::header};
};

/**
 * @brief Accepts the leaf by a SHA-256 pin and exposes its decoded key for ECDHE signatures.
 *
 * A certificate pin hashes the whole leaf DER; a key pin hashes only its SubjectPublicKeyInfo.
 * Either way the leaf must also decode, because the handshake needs its key.
 */
struct PinValidator {
    const br_x509_class* vtable{};
    std::array<TlsDigest, 2U> expected{};
    TlsDigest actual{};
    br_sha256_context digest{};
    br_x509_decoder_context decoder{};
    KeyLocator locator{};
    bool key_pins{};
    bool leaf_seen{};
    bool reading_leaf{};
    bool hashed{};
    bool matched{};

    static void start_chain(const br_x509_class** context, const char*) {
        auto& self = *reinterpret_cast<PinValidator*>(context);
        self.leaf_seen = false;
        self.reading_leaf = false;
        self.hashed = false;
        self.matched = false;
    }

    static void start_cert(const br_x509_class** context, std::uint32_t) {
        auto& self = *reinterpret_cast<PinValidator*>(context);
        self.reading_leaf = !self.leaf_seen;
        self.leaf_seen = true;
        if (self.reading_leaf) {
            br_sha256_init(&self.digest);
            br_x509_decoder_init(&self.decoder, nullptr, nullptr, nullptr, nullptr);
            self.locator = {};
        }
    }

    static void append(
        const br_x509_class** context, const unsigned char* data, const std::size_t size) {
        auto& self = *reinterpret_cast<PinValidator*>(context);
        if (!self.reading_leaf)
            return;
        if (self.key_pins)
            self.locator.push(data, size, self.digest);
        else
            br_sha256_update(&self.digest, data, size);
        br_x509_decoder_push(&self.decoder, data, size);
    }

    static void end_cert(const br_x509_class** context) {
        auto& self = *reinterpret_cast<PinValidator*>(context);
        if (!self.reading_leaf)
            return;
        self.reading_leaf = false;
        self.hashed = !self.key_pins || self.locator.found();
        if (!self.hashed)
            return;
        br_sha256_out(&self.digest, self.actual.data());
        bool match = false;
        for (const auto& slot : self.expected)
            match |= slot != TlsDigest{} && slot == self.actual;
        self.matched = match && br_x509_decoder_last_error(&self.decoder) == 0;
    }

    static unsigned end_chain(const br_x509_class** context) {
        const auto& self = *reinterpret_cast<const PinValidator*>(context);
        return self.matched ? 0U : BR_ERR_X509_NOT_TRUSTED;
    }

    static const br_x509_pkey* get_key(const br_x509_class* const* context, unsigned* usage) {
        const auto& self = *reinterpret_cast<const PinValidator*>(context);
        if (!self.matched)
            return nullptr;
        if (usage)
            *usage = BR_KEYTYPE_SIGN;
        return &self.decoder.pkey;
    }
};

constexpr br_x509_class kPinValidator = {sizeof(PinValidator), PinValidator::start_chain,
    PinValidator::start_cert, PinValidator::append, PinValidator::end_cert, PinValidator::end_chain,
    PinValidator::get_key};

/** @brief Pumps encrypted bytes until the engine can accept or deliver application data;
 * @p received counts the encrypted bytes taken from the stream. */
TcpStreamIoState advance(br_ssl_engine_context& engine, const TcpStream& stream, unsigned wanted,
    const bool sending, std::uint32_t& received) {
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
            received += static_cast<std::uint32_t>(result.size);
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
    PinValidator validator{};
    RecordBuffer record{};
    std::uint32_t received{};
};

TlsClient::TlsClient() = default;
TlsClient::~TlsClient() = default;

TlsStartResult TlsClient::start_session(const TcpStream stream, const char* host) {
    close();
    Seed entropy;
    if (crypto_random(entropy, sizeof(entropy)) != CryptoRandomResult::success)
        return TlsStartResult::failed;
    session_.reset(new (std::nothrow) Session);
    auto result = session_ ? TlsStartResult::failed : TlsStartResult::no_memory;
    if (session_) {
        auto& state = *session_;
        state.stream = stream;
        state.validator.vtable = &kPinValidator;
        if (start_engine(state.client, &state.validator.vtable, state.record, host, entropy))
            result = TlsStartResult::started;
    }
    for (volatile auto& byte : entropy)
        byte = 0U;
    if (result != TlsStartResult::started)
        close();
    return result;
}

TlsStartResult TlsClient::start(
    const TcpStream stream, const char* host, const TlsCertificatePin& pin) {
    const auto result = start_session(stream, host);
    if (result == TlsStartResult::started)
        session_->validator.expected[0] = pin;
    return result;
}

TlsStartResult TlsClient::start(const TcpStream stream, const char* host, const TlsKeyPins& pins) {
    const auto result = start_session(stream, host);
    if (result == TlsStartResult::started) {
        session_->validator.expected = pins.slots;
        session_->validator.key_pins = true;
    }
    return result;
}

TcpStreamIoState TlsClient::handshake() {
    return advance(
        session_->client.eng, session_->stream, BR_SSL_SENDAPP, false, session_->received);
}

TcpStreamIoResult TlsClient::read(std::uint8_t* output, const std::size_t capacity) {
    auto& engine = session_->client.eng;
    const auto state = advance(engine, session_->stream, BR_SSL_RECVAPP, false, session_->received);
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
    const auto state = advance(engine, session_->stream, BR_SSL_SENDAPP, true, session_->received);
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
    return advance(
        engine, session_->stream, BR_SSL_SENDAPP | BR_SSL_RECVREC, true, session_->received);
}

std::uint32_t TlsClient::received() const {
    return session_->received;
}

bool TlsClient::receive_pending() const {
    // The one record buffer serves both directions: while it holds a partial or a decrypted
    // incoming record, the engine offers neither an outgoing record nor room for data.
    const auto state = br_ssl_engine_current_state(&session_->client.eng);
    return (state & (BR_SSL_CLOSED | BR_SSL_SENDREC | BR_SSL_SENDAPP)) == 0U;
}

int TlsClient::last_error() const {
    return br_ssl_engine_last_error(&session_->client.eng);
}

bool TlsClient::server_key(TlsDigest& digest) const {
    const auto& validator = session_->validator;
    if (!validator.key_pins || !validator.hashed)
        return false;
    digest = validator.actual;
    return true;
}

void TlsClient::close_notify() {
    auto& engine = session_->client.eng;
    br_ssl_engine_close(&engine);
    std::size_t size{};
    const auto* data = br_ssl_engine_sendrec_buf(&engine, &size);
    if (data == nullptr)
        return;
    const auto result = session_->stream.write(session_->stream.context, data, size);
    if (result.state == TcpStreamIoState::progressed)
        br_ssl_engine_sendrec_ack(&engine, result.size);
}

void TlsClient::close() {
    session_.reset();
}

} // namespace newmota::platform
