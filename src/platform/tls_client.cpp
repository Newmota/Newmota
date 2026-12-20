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

#include "newmota/log.h"
#include "newmota/platform/crypto_random.h"
#include "tls_trust_anchors.h"

extern "C" {
#include "bearssl.h"
}

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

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

/** @brief Hashes the first certificate of a chain, or only its SubjectPublicKeyInfo. */
struct LeafHash {
    TlsDigest actual{};
    br_sha256_context digest{};
    KeyLocator locator{};
    bool whole{};
    bool seen{};
    bool reading{};
    bool hashed{};

    void start_chain() { seen = reading = hashed = false; }

    void start_cert() {
        reading = !seen;
        seen = true;
        if (reading) {
            br_sha256_init(&digest);
            locator = {};
        }
    }

    void append(const unsigned char* data, const std::size_t size) {
        if (!reading)
            return;
        if (whole)
            br_sha256_update(&digest, data, size);
        else
            locator.push(data, size, digest);
    }

    void end_cert() {
        if (!reading)
            return;
        reading = false;
        hashed = whole || locator.found();
        if (hashed)
            br_sha256_out(&digest, actual.data());
    }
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
    LeafHash leaf{};
    br_x509_decoder_context decoder{};
    bool matched{};

    static void start_chain(const br_x509_class** context, const char*) {
        auto& self = *reinterpret_cast<PinValidator*>(context);
        self.leaf.start_chain();
        self.matched = false;
    }

    static void start_cert(const br_x509_class** context, std::uint32_t) {
        auto& self = *reinterpret_cast<PinValidator*>(context);
        self.leaf.start_cert();
        if (self.leaf.reading)
            br_x509_decoder_init(&self.decoder, nullptr, nullptr, nullptr, nullptr);
    }

    static void append(
        const br_x509_class** context, const unsigned char* data, const std::size_t size) {
        auto& self = *reinterpret_cast<PinValidator*>(context);
        self.leaf.append(data, size);
        if (self.leaf.reading)
            br_x509_decoder_push(&self.decoder, data, size);
    }

    static void end_cert(const br_x509_class** context) {
        auto& self = *reinterpret_cast<PinValidator*>(context);
        if (!self.leaf.reading)
            return;
        self.leaf.end_cert();
        if (!self.leaf.hashed)
            return;
        bool match = false;
        for (const auto& slot : self.expected)
            match |= slot != TlsDigest{} && slot == self.leaf.actual;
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

/** @brief The user CA as a BearSSL dynamic trust anchor, whose name is the hash of its DN. */
struct UserAnchor {
    br_x509_trust_anchor anchor{};
    TlsDigest name{};
    std::array<unsigned char, BR_X509_BUFSIZE_KEY> key{};
};

/** @brief Runs BearSSL's chain validation and hashes the leaf's key for the log beside it. */
struct CaValidator {
    const br_x509_class* vtable{};
    std::array<char, 128U> host{}; ///< Always checked; the engine has no name for an IP address.
    LeafHash leaf{};
    br_x509_minimal_context minimal{};
    std::unique_ptr<UserAnchor> user{};

    static void start_chain(const br_x509_class** context, const char*) {
        auto& self = *reinterpret_cast<CaValidator*>(context);
        self.leaf.start_chain();
        self.minimal.vtable->start_chain(&self.minimal.vtable, self.host.data());
    }

    static void start_cert(const br_x509_class** context, const std::uint32_t size) {
        auto& self = *reinterpret_cast<CaValidator*>(context);
        self.leaf.start_cert();
        self.minimal.vtable->start_cert(&self.minimal.vtable, size);
    }

    static void append(
        const br_x509_class** context, const unsigned char* data, const std::size_t size) {
        auto& self = *reinterpret_cast<CaValidator*>(context);
        self.leaf.append(data, size);
        self.minimal.vtable->append(&self.minimal.vtable, data, size);
    }

    static void end_cert(const br_x509_class** context) {
        auto& self = *reinterpret_cast<CaValidator*>(context);
        self.leaf.end_cert();
        self.minimal.vtable->end_cert(&self.minimal.vtable);
    }

    static unsigned end_chain(const br_x509_class** context) {
        auto& self = *reinterpret_cast<CaValidator*>(context);
        return self.minimal.vtable->end_chain(&self.minimal.vtable);
    }

    static const br_x509_pkey* get_key(const br_x509_class* const* context, unsigned* usage) {
        const auto& self = *reinterpret_cast<const CaValidator*>(context);
        return self.minimal.vtable->get_pkey(&self.minimal.vtable, usage);
    }
};

constexpr br_x509_class kCaValidator = {sizeof(CaValidator), CaValidator::start_chain,
    CaValidator::start_cert, CaValidator::append, CaValidator::end_cert, CaValidator::end_chain,
    CaValidator::get_key};

/** @brief Working state for decoding the user CA file, freed before the session exists. */
struct UserCaFile {
    static constexpr std::size_t kMaximumBytes = 4096U;

    std::array<char, kMaximumBytes + 1U> text{};
    br_pem_decoder_context pem{};
    br_x509_decoder_context certificate{};
    br_sha256_context name{};

    /** @brief Decodes exactly one PEM certificate of @p size bytes into @p user. */
    [[nodiscard]] bool decode(std::size_t size, UserAnchor& user) {
        br_pem_decoder_init(&pem);
        br_sha256_init(&name);
        br_x509_decoder_init(
            &certificate,
            [](void* context, const void* data, std::size_t length) {
                br_sha256_update(static_cast<br_sha256_context*>(context), data, length);
            },
            &name, nullptr, nullptr);
        text[size++] = '\n'; // BearSSL ends the last line only at a newline.
        bool started = false;
        bool ended = false;
        for (std::size_t offset = 0U; offset < size;) {
            offset += br_pem_decoder_push(&pem, text.data() + offset, size - offset);
            const int event = br_pem_decoder_event(&pem);
            if (event == BR_PEM_BEGIN_OBJ) {
                if (started || std::strcmp(br_pem_decoder_name(&pem), "CERTIFICATE") != 0)
                    return false;
                started = true;
                br_pem_decoder_setdest(
                    &pem,
                    [](void* context, const void* data, std::size_t length) {
                        br_x509_decoder_push(
                            static_cast<br_x509_decoder_context*>(context), data, length);
                    },
                    &certificate);
            } else if (event == BR_PEM_END_OBJ) {
                ended = true;
            } else if (event == BR_PEM_ERROR) {
                return false;
            }
        }
        const auto* key = ended ? br_x509_decoder_get_pkey(&certificate) : nullptr;
        if (key == nullptr)
            return false;
        br_sha256_out(&name, user.name.data());
        user.anchor.dn = {user.name.data(), user.name.size()};
        // As BearSSL's own tools: a certificate that is no CA is trusted only as the leaf.
        user.anchor.flags = br_x509_decoder_isCA(&certificate) ? BR_X509_TA_CA : 0U;
        user.anchor.pkey = *key;
        // The decoder's key buffer starts with the RSA modulus, then the exponent, or the point.
        static_assert(sizeof(certificate.pkey_data) == sizeof(user.key));
        std::memcpy(user.key.data(), certificate.pkey_data, user.key.size());
        if (key->key_type == BR_KEYTYPE_RSA) {
            user.anchor.pkey.key.rsa.n = user.key.data();
            user.anchor.pkey.key.rsa.e = user.key.data() + key->key.rsa.nlen;
        } else {
            user.anchor.pkey.key.ec.q = user.key.data();
        }
        return true;
    }
};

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
std::uint32_t (*utc_clock)(){};
TlsUserCaReader user_ca_reader{};

/** @brief Loads the optional user CA; @p user stays empty without the file. */
TlsStartResult load_user_ca(std::unique_ptr<UserAnchor>& user) {
    if (user_ca_reader == nullptr)
        return TlsStartResult::started;
    const std::unique_ptr<UserCaFile> file{new (std::nothrow) UserCaFile};
    if (!file)
        return TlsStartResult::no_memory;
    std::size_t size{};
    const auto found = user_ca_reader(file->text.data(), UserCaFile::kMaximumBytes, size);
    if (found == TlsUserCa::missing)
        return TlsStartResult::started;
    user.reset(new (std::nothrow) UserAnchor);
    if (!user)
        return TlsStartResult::no_memory;
    if (found == TlsUserCa::loaded && file->decode(size, *user))
        return TlsStartResult::started;
    AddLog(LogLevel::error, "TLS: %s is not one readable PEM certificate of at most %u bytes",
        kTlsUserCaPath, static_cast<unsigned>(UserCaFile::kMaximumBytes));
    return TlsStartResult::failed;
}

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
    // RFC 6066 allows no IP address as SNI; the TCP stream connects to IPv4 only.
    const bool address = host[std::strspn(host, "0123456789.")] == '\0';
    return br_ssl_client_reset(&client, address ? nullptr : host, 0) != 0;
}

} // namespace

struct TlsClient::Session {
    TcpStream stream{};
    br_ssl_client_context client{};
    std::unique_ptr<PinValidator> pin{};
    std::unique_ptr<CaValidator> ca{};
    RecordBuffer record{};
    std::uint32_t received{};
};

TlsClient::TlsClient() = default;
TlsClient::~TlsClient() = default;

void TlsClient::bind_ca(std::uint32_t (*clock)(), const TlsUserCaReader user_ca) {
    utc_clock = clock;
    user_ca_reader = user_ca;
}

bool TlsClient::ca_time_ready() {
    return utc_clock != nullptr && utc_clock() != 0U;
}

TlsStartResult TlsClient::start_session(const TcpStream stream, const char* host) {
    Seed entropy{};
    auto& state = *session_;
    state.stream = stream;
    auto** validator = state.pin ? &state.pin->vtable : &state.ca->vtable;
    const bool started = crypto_random(entropy, sizeof(entropy)) == CryptoRandomResult::success &&
                         start_engine(state.client, validator, state.record, host, entropy);
    for (volatile auto& byte : entropy)
        byte = 0U;
    if (!started)
        close();
    return started ? TlsStartResult::started : TlsStartResult::failed;
}

TlsStartResult TlsClient::start_pinned(
    const TcpStream stream, const char* host, const TlsKeyPins& pins, const bool key_pins) {
    close();
    session_.reset(new (std::nothrow) Session);
    if (session_)
        session_->pin.reset(new (std::nothrow) PinValidator);
    if (!session_ || !session_->pin) {
        close();
        return TlsStartResult::no_memory;
    }
    auto& validator = *session_->pin;
    validator.vtable = &kPinValidator;
    validator.expected = pins.slots;
    validator.leaf.whole = !key_pins;
    return start_session(stream, host);
}

TlsStartResult TlsClient::start(
    const TcpStream stream, const char* host, const TlsCertificatePin& pin) {
    TlsKeyPins pins{};
    pins.slots[0] = pin;
    return start_pinned(stream, host, pins, false);
}

TlsStartResult TlsClient::start(const TcpStream stream, const char* host, const TlsKeyPins& pins) {
    return start_pinned(stream, host, pins, true);
}

TlsStartResult TlsClient::start_ca(const TcpStream stream, const char* host) {
    close();
    // BearSSL skips the name check without a name, so a CA session needs one.
    const std::size_t length = host == nullptr ? 0U : std::strlen(host);
    if (length == 0U || length >= sizeof(CaValidator::host))
        return TlsStartResult::failed;
    const auto utc = utc_clock ? utc_clock() : 0U;
    if (utc == 0U)
        return TlsStartResult::time_unavailable;
    std::unique_ptr<UserAnchor> user{};
    if (const auto loaded = load_user_ca(user); loaded != TlsStartResult::started)
        return loaded;
    session_.reset(new (std::nothrow) Session);
    if (session_)
        session_->ca.reset(new (std::nothrow) CaValidator);
    if (!session_ || !session_->ca) {
        close();
        return TlsStartResult::no_memory;
    }
    session_->ca->vtable = &kCaValidator;
    std::memcpy(session_->ca->host.data(), host, length);
    session_->ca->user = std::move(user);
    auto& validator = session_->ca->minimal;
    std::size_t count{};
    const auto* anchors = tls_trust_anchors(count);
    br_x509_minimal_init(&validator, &br_sha256_vtable, anchors, count);
    br_x509_minimal_set_hash(&validator, br_sha256_ID, &br_sha256_vtable);
    br_x509_minimal_set_hash(&validator, br_sha384_ID, &br_sha384_vtable);
    br_x509_minimal_set_hash(&validator, br_sha512_ID, &br_sha512_vtable);
    br_x509_minimal_set_rsa(&validator, br_rsa_i15_pkcs1_vrfy);
    br_x509_minimal_set_ecdsa(&validator, &br_ec_all_m15, br_ecdsa_i15_vrfy_asn1);
    br_x509_minimal_set_time(&validator, 719528U + utc / 86400U, utc % 86400U);
    br_x509_minimal_set_minrsa(&validator, 256);
    if (session_->ca->user)
        br_x509_minimal_set_dynamic(
            &validator, session_->ca->user.get(),
            [](void* context, void*, std::size_t) -> const br_x509_trust_anchor* {
                return &static_cast<const UserAnchor*>(context)->anchor;
            },
            nullptr);
    return start_session(stream, host);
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
    const auto& leaf = session_->pin ? session_->pin->leaf : session_->ca->leaf;
    if (leaf.whole || !leaf.hashed)
        return false;
    digest = leaf.actual;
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
