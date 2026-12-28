/*
  camera_webrtc.cpp - WebRTC (ICE-lite, DTLS-SRTP) camera streaming for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_webrtc.cpp
 * @brief Ported from Tasmota's xdrv_81_4_esp32_webcam_CSI_webrtc.ino on lwIP and BearSSL.
 *
 * LAN only: the device is an ICE-lite host candidate on UDP 5005 and a passive DTLS 1.2
 * server with one cipher suite, TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, the extended
 * master secret and use_srtp with SRTP_AES128_CM_HMAC_SHA1_80. Both sides show a self-signed P-256
 * certificate, which the SHA-256 fingerprint in the other's SDP pins; this side makes its own at
 * each start(). Only an address that passed a connectivity check with the session's ICE password
 * can take part. Video is H.264 (RFC 6184), audio Opus or G.711 A-law. Each track sends an RTCP
 * sender report every few seconds, and a picture loss or full intra request from the viewer asks
 * the encoder for an IDR. The device either answers an offer or, for Matter, makes one with
 * setup:actpass and stays the DTLS server.
 *
 * One task owns the socket's receive side. It, the tasks that send media and those that bring an
 * offer share the session under one mutex, which a sender holds for one packet at a time.
 */
#include "newmota/platform/camera_webrtc.h"

#include "newmota_features.h"
#include "newmota/log.h"
#include "newmota/platform/crypto_random.h"
#include "newmota/platform/platform.h"
#include "support/crc32.h"
#include "support/number.h"

#include "bearssl.h"

extern "C" {
#include "lwip/errno.h"
#include "lwip/netif.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
}

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <new>
#include <string_view>
#include <utility>

#include <sys/time.h>

namespace newmota::platform::camera_webrtc {
namespace {
constexpr std::uint16_t kPort = 5005;
constexpr std::size_t kAuthTag = 10;
constexpr std::size_t kMasterKey = 16;
constexpr std::size_t kMasterSalt = 14;
constexpr std::size_t kMaxPayload = 1100;
constexpr std::uint8_t kLabelEncryption = 0x00, kLabelAuthentication = 0x01, kLabelSalt = 0x02;
constexpr std::uint8_t kRtcpLabels = 0x03; // SRTCP's labels follow SRTP's
constexpr std::uint32_t kReportMilliseconds = 5000;
constexpr std::size_t kSrtcpTrailer = 4; // E flag and the 31-bit index
constexpr std::uint8_t kOpusType = 111;  // Chrome's; an offer can name another
constexpr std::string_view kH264{"H264/90000"}, kOpus{"opus/48000"};
#if USE_AUDIO_OPUS
constexpr std::string_view kAudioCodec = kOpus;
#else
constexpr std::string_view kAudioCodec{"PCMA/8000"};
#endif
constexpr std::uint32_t kConsentMilliseconds = 30000; // RFC 7675
// A picture is a burst that can fill lwIP's send memory. Its packets wait this long for room.
constexpr std::uint32_t kRoomMilliseconds = 100;

constexpr std::uint16_t kDtlsVersion = 0xFEFD; // DTLS 1.2
constexpr std::uint8_t kChangeCipherSpec = 20, kAlert = 21, kHandshake = 22;
constexpr std::size_t kRecordHeader = 13, kHandshakeHeader = 12;
constexpr std::uint8_t kClientHello = 1, kServerHello = 2, kHelloVerify = 3, kCertificate = 11,
                       kServerKeyExchange = 12, kCertificateRequest = 13, kServerHelloDone = 14,
                       kCertificateVerify = 15, kClientKeyExchange = 16, kFinished = 20;
constexpr std::uint8_t kBadCertificate = 42, kUnsupportedCertificate = 43, kIllegalParameter = 47,
                       kDecryptError = 51;
constexpr std::uint16_t kEcdsaP256Sha256 = 0x0403; // the one signature scheme of both sides
constexpr std::uint16_t kCipherSuite = 0xC02B;     // ECDHE_ECDSA_WITH_AES_128_GCM_SHA256
constexpr std::uint16_t kNamedCurveP256 = 0x0017;
constexpr std::uint16_t kExtUseSrtp = 0x000E, kExtPointFormats = 0x000B,
                        kExtExtendedMasterSecret = 0x0017;
constexpr std::uint16_t kSrtpAes128Sha1_80 = 0x0001;
// Room for a ClientHello with a key share for X25519MLKEM768, 1216 bytes, besides the usual ones.
constexpr std::size_t kMaxClientHello = 2048;
constexpr std::size_t kGcmTag = 16, kGcmExplicitIv = 8, kCookie = 32;
constexpr std::size_t kP256Point = 65; // uncompressed
constexpr std::uint16_t kUsername = 0x0006, kMessageIntegrity = 0x0008, kUseCandidate = 0x0025;

enum class State : std::uint8_t { idle, offer, answered, handshaking, connected, streaming };
enum class Handshake : std::uint8_t { idle, wait_hello, wait_cookie, wait_client, done };

struct Srtp final {
    std::uint8_t master_key[kMasterKey], master_salt[kMasterSalt];
    std::uint8_t encryption_key[16], salt_key[14], auth_key[20];
    br_aes_big_ctr_keys aes;
    br_hmac_key_context hmac;
};

struct Track final {
    bool active; // the viewer takes it
    std::uint8_t payload_type;
    std::uint32_t ssrc, start, timestamp, roc; // start: the random RTP time of zero
    std::uint16_t sequence;
    Srtp srtp, srtcp;
    std::uint32_t packets, octets, report_index, next_report;
};

/** @brief This side's DTLS key and certificate, new at each start(). */
struct Identity final {
    br_ec_private_key key;
    std::uint8_t secret[32];
    std::uint8_t certificate[300]; // the body of its Certificate message
    std::size_t certificate_size;
    char fingerprint[96]; // as the SDP has it
};

struct Session final {
    Handshake hs;
    char ice_ufrag[10], ice_pwd[34];
    std::uint8_t client_random[32], server_random[32];
    br_sha256_context transcript;
    std::uint8_t cookie_secret[32], expected_cookie[kCookie];
    std::uint16_t server_message_seq;
    std::uint16_t epoch_out;
    std::uint64_t seq_out;
    std::uint8_t awaited;          // type of the client's next message after its hello,
    std::uint16_t client_sequence; // and its number
    std::uint8_t client_fingerprint[32], client_point[kP256Point];
    std::uint8_t ecdhe_private[32];
    br_ec_private_key ecdhe_key;
    std::uint8_t master_secret[48];
    std::uint8_t client_write_key[16], server_write_key[16];
    std::uint8_t client_write_iv[4], server_write_iv[4];
    br_aes_big_ctr_keys encrypt_aes, decrypt_aes;
    br_gcm_context encrypt, decrypt;
    std::uint8_t last_flight[700];
    std::size_t last_flight_size;
    std::uint8_t message[kHandshakeHeader + kMaxClientHello]; // one that comes in fragments
    std::size_t message_size;                                 // bytes of its body so far
    Track video, audio;
    Srtp peer_srtcp; // the viewer's reports and feedback

    struct {
        std::uint32_t ssrc, index;
        bool known;
    } peer_reports[2]; // the last index of each of its senders, the latest sender first

    sockaddr_in peer;       // where this side sends to
    sockaddr_in checked[4]; // the viewer's addresses that passed a connectivity check
    std::uint8_t next_checked;
    bool use_srtp;
    bool waiting_for_idr;
    Identity identity; // last, because reset_session() keeps it
};

Session* rtc{};
int udp = -1;
sys_mutex_t mutex{}; // of the session and the socket's send side, from start() to stop()
bool mutex_ready{};
std::atomic<bool> running{};
// Apart from the session, so that streaming() needs no mutex.
std::atomic<State> state{};
std::atomic<bool> consent{};            // the viewer's STUN requests arrive
std::atomic<std::uint32_t> last_stun{}; // time of the last one
std::atomic<std::uint32_t> current{};   // the session's number, 0 without one
std::atomic<bool> with_audio{};

struct Lock final {
    Lock() { sys_mutex_lock(&mutex); }

    ~Lock() { sys_mutex_unlock(&mutex); }

    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
};

// Parts of a certificate in DER.
constexpr std::uint8_t kEcdsaSha256[] = {
    0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02};
// SubjectPublicKeyInfo of a P-256 key up to its point.
constexpr std::uint8_t kP256KeyInfo[] = {0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce,
    0x3d, 0x02, 0x01, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00};
// Issuer CN=newmota, valid from 2020 to 2049, subject CN=newmota.
constexpr std::uint8_t kNamesAndDates[] = {0x30, 0x12, 0x31, 0x10, 0x30, 0x0e, 0x06, 0x03, 0x55,
    0x04, 0x03, 0x0c, 0x07, 'n', 'e', 'w', 'm', 'o', 't', 'a', 0x30, 0x1e, 0x17, 0x0d, '2', '0',
    '0', '1', '0', '1', '0', '0', '0', '0', '0', '0', 'Z', 0x17, 0x0d, '4', '9', '1', '2', '3', '1',
    '2', '3', '5', '9', '5', '9', 'Z', 0x30, 0x12, 0x31, 0x10, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x04,
    0x03, 0x0c, 0x07, 'n', 'e', 'w', 'm', 'o', 't', 'a'};

void put16(std::uint8_t* p, const std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v);
}

void put24(std::uint8_t* p, const std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 16);
    put16(p + 1, v);
}

void put32(std::uint8_t* p, const std::uint32_t v) {
    put16(p, v >> 16);
    put16(p + 2, v);
}

void put48(std::uint8_t* p, const std::uint64_t v) {
    for (int i = 0; i < 6; ++i)
        p[i] = static_cast<std::uint8_t>(v >> (40 - 8 * i));
}

std::uint16_t get16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

std::uint32_t get24(const std::uint8_t* p) {
    return (std::uint32_t(p[0]) << 16) | (std::uint32_t(p[1]) << 8) | p[2];
}

std::uint32_t get32(const std::uint8_t* p) {
    return (std::uint32_t(get16(p)) << 16) | get16(p + 2);
}

std::size_t record_header(std::uint8_t* buffer, const std::uint8_t type, const std::uint16_t epoch,
    const std::uint64_t sequence, const std::uint16_t size) {
    buffer[0] = type;
    put16(buffer + 1, kDtlsVersion);
    put16(buffer + 3, epoch);
    put48(buffer + 5, sequence);
    put16(buffer + 11, size);
    return kRecordHeader;
}

std::size_t handshake_header(std::uint8_t* buffer, const std::uint8_t type,
    const std::uint32_t size, const std::uint16_t sequence) {
    buffer[0] = type;
    put24(buffer + 1, size);
    put16(buffer + 4, sequence);
    put24(buffer + 6, 0);
    put24(buffer + 9, size);
    return kHandshakeHeader;
}

/** @brief Sends one datagram; the caller holds the mutex. @return 0 or the error. */
int send_to(const sockaddr_in& peer, const std::uint8_t* data, const std::size_t size) {
    if (peer.sin_port == 0)
        return EHOSTUNREACH;
    return lwip_sendto(udp, data, size, 0, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) <
                   0
               ? errno
               : 0;
}

void send_raw(const std::uint8_t* data, const std::size_t size) {
    (void)send_to(rtc->peer, data, size);
}

void sha256(const void* data, const std::size_t size, std::uint8_t (&digest)[32]) {
    br_sha256_context hash;
    br_sha256_init(&hash);
    br_sha256_update(&hash, data, size);
    br_sha256_out(&hash, digest);
}

/** @brief Hash of the handshake messages so far. */
void transcript_hash(std::uint8_t (&digest)[32]) {
    br_sha256_context copy = rtc->transcript;
    br_sha256_out(&copy, digest);
}

/** @brief Makes a P-256 key from the platform's random source, and its public point. */
bool make_key(br_ec_private_key& key, std::uint8_t (&secret)[32], std::uint8_t* point) {
    std::uint8_t seed[48];
    if (crypto_random(seed, sizeof(seed)) != CryptoRandomResult::success)
        return false;
    br_hmac_drbg_context rng;
    br_hmac_drbg_init(&rng, &br_sha256_vtable, seed, sizeof(seed));
    const br_ec_impl* ec = br_ec_get_default();
    return br_ec_keygen(&rng.vtable, ec, &key, secret, BR_EC_secp256r1) != 0 &&
           br_ec_compute_pub(ec, nullptr, point, &key) == kP256Point;
}

/** @brief Signs a SHA-256 hash with this side's key. @return The size, or 0. */
std::size_t sign(const Identity& identity, const std::uint8_t (&digest)[32], std::uint8_t* out) {
    return br_ecdsa_sign_asn1_get_default()(
        br_ec_get_default(), &br_sha256_vtable, digest, &identity.key, out);
}

/**
 * @brief Makes the key and a self-signed certificate with no more than the fields X.509 demands.
 *
 * Its serial number is random, because NSS refuses two certificates with one issuer and serial.
 */
bool create_identity(Identity& identity) {
    // Version 3, then the tag and size of the serial number.
    constexpr std::uint8_t kHead[] = {0xa0, 0x03, 0x02, 0x01, 0x02, 0x02, 0x08};
    constexpr std::size_t kSerial = 8, kMaxSignature = 72;
    constexpr std::size_t kBody = sizeof(kHead) + kSerial + sizeof(kEcdsaSha256) +
                                  sizeof(kNamesAndDates) + sizeof(kP256KeyInfo) + kP256Point;
    static_assert(kBody >= 128 && kBody < 256, "its size takes one byte after 0x81");
    static_assert(6 + 4 + 3 + kBody + sizeof(kEcdsaSha256) + 3 + kMaxSignature <=
                  sizeof(identity.certificate));

    std::uint8_t* const der = identity.certificate + 6; // after two sizes, the list's and its own
    std::uint8_t* const signed_part = der + 4;
    std::uint8_t* end = signed_part;
    const auto add = [&end](const auto& bytes) {
        std::memcpy(end, bytes, sizeof(bytes));
        end += sizeof(bytes);
    };
    *end++ = 0x30;
    *end++ = 0x81;
    *end++ = static_cast<std::uint8_t>(kBody);
    add(kHead);
    if (crypto_random(end, kSerial) != CryptoRandomResult::success)
        return false;
    *end = static_cast<std::uint8_t>((*end & 0x3FU) | 0x40U); // positive and in its shortest form
    end += kSerial;
    add(kEcdsaSha256);
    add(kNamesAndDates);
    add(kP256KeyInfo);
    if (!make_key(identity.key, identity.secret, end))
        return false;
    end += kP256Point;
    std::uint8_t digest[32];
    sha256(signed_part, static_cast<std::size_t>(end - signed_part), digest);
    add(kEcdsaSha256);
    const auto signature_size = sign(identity, digest, end + 3);
    if (signature_size == 0)
        return false;
    end[0] = 0x03; // BIT STRING without unused bits
    end[1] = static_cast<std::uint8_t>(signature_size + 1);
    end[2] = 0;
    end += 3 + signature_size;

    der[0] = 0x30;
    der[1] = 0x82;
    put16(der + 2, static_cast<std::uint32_t>(end - signed_part));
    const auto size = static_cast<std::uint32_t>(end - der);
    put24(identity.certificate, 3 + size);
    put24(identity.certificate + 3, size);
    identity.certificate_size = 6 + size;
    sha256(der, size, digest);
    char* text = identity.fingerprint;
    for (int i = 0; i < 32; ++i)
        text += std::snprintf(text, 4, i < 31 ? "%02X:" : "%02X", digest[i]);
    return true;
}

void remember_flight(const std::uint8_t* data, const std::size_t size) {
    std::memcpy(rtc->last_flight, data, size);
    rtc->last_flight_size = size;
}

/** @brief AES-128-GCM record with the 8-byte explicit nonce (RFC 5288). */
std::size_t encrypt_record(std::uint8_t* out, const std::uint8_t type,
    const std::uint8_t* plaintext, const std::size_t size) {
    std::uint8_t nonce[12], aad[13];
    std::memcpy(nonce, rtc->server_write_iv, 4);
    put16(nonce + 4, rtc->epoch_out);
    put48(nonce + 6, rtc->seq_out);
    put16(aad, rtc->epoch_out);
    put48(aad + 2, rtc->seq_out);
    aad[8] = type;
    put16(aad + 9, kDtlsVersion);
    put16(aad + 11, static_cast<std::uint32_t>(size));
    std::size_t position = record_header(out, type, rtc->epoch_out, rtc->seq_out,
        static_cast<std::uint16_t>(kGcmExplicitIv + size + kGcmTag));
    std::memcpy(out + position, nonce + 4, kGcmExplicitIv);
    position += kGcmExplicitIv;
    std::memcpy(out + position, plaintext, size);
    br_gcm_reset(&rtc->encrypt, nonce, 12);
    br_gcm_aad_inject(&rtc->encrypt, aad, 13);
    br_gcm_flip(&rtc->encrypt);
    br_gcm_run(&rtc->encrypt, 1, out + position, size);
    position += size;
    br_gcm_get_tag(&rtc->encrypt, out + position);
    ++rtc->seq_out;
    return position + kGcmTag;
}

bool decrypt_record(const std::uint8_t* record, const std::size_t size, std::uint8_t* out,
    std::size_t capacity, std::size_t& out_size) {
    if (size < kRecordHeader + kGcmExplicitIv + kGcmTag)
        return false;
    const std::uint16_t payload = get16(record + 11);
    if (kRecordHeader + payload > size || payload < kGcmExplicitIv + kGcmTag)
        return false;
    const std::size_t length = payload - kGcmExplicitIv - kGcmTag;
    if (length > capacity)
        return false;
    const std::uint8_t* explicit_iv = record + kRecordHeader;
    const std::uint8_t* ciphertext = explicit_iv + kGcmExplicitIv;
    std::uint8_t nonce[12], aad[13];
    std::memcpy(nonce, rtc->client_write_iv, 4);
    std::memcpy(nonce + 4, explicit_iv, 8);
    std::memcpy(aad, record + 3, 8); // epoch and sequence
    aad[8] = record[0];
    std::memcpy(aad + 9, record + 1, 2);
    put16(aad + 11, static_cast<std::uint32_t>(length));
    std::memcpy(out, ciphertext, length);
    br_gcm_reset(&rtc->decrypt, nonce, 12);
    br_gcm_aad_inject(&rtc->decrypt, aad, 13);
    br_gcm_flip(&rtc->decrypt);
    br_gcm_run(&rtc->decrypt, 0, out, length);
    if (!br_gcm_check_tag(&rtc->decrypt, ciphertext + length)) {
        AddLog(LogLevel::error, "WebRTC: GCM tag check failed");
        return false;
    }
    out_size = length;
    return true;
}

/** @brief MESSAGE-INTEGRITY of a message's first @p size bytes; its length then ends with it. */
void stun_integrity(const std::uint8_t* message, const std::size_t size, std::uint8_t* tag) {
    std::uint8_t head[4];
    std::memcpy(head, message, 2);
    put16(head + 2, static_cast<std::uint32_t>(size - 20 + 24));
    br_hmac_key_context key;
    br_hmac_key_init(&key, &br_sha1_vtable, rtc->ice_pwd, std::strlen(rtc->ice_pwd));
    br_hmac_context hmac;
    br_hmac_init(&hmac, &key, 0);
    br_hmac_update(&hmac, head, sizeof(head));
    br_hmac_update(&hmac, message + sizeof(head), size - sizeof(head));
    br_hmac_out(&hmac, tag);
}

/**
 * @brief Checks a request's USERNAME and MESSAGE-INTEGRITY (RFC 5389 §10.1.2, RFC 8445 §7.3).
 * @param nominated Receives whether it has USE-CANDIDATE.
 */
bool authentic(const std::uint8_t* message, const std::size_t size, bool& nominated) {
    const std::size_t name = std::strlen(rtc->ice_ufrag);
    bool named{};
    for (std::size_t at = 20; at + 4 <= size;) {
        const std::uint16_t type = get16(message + at);
        const std::size_t length = get16(message + at + 2);
        const std::uint8_t* value = message + at + 4;
        if (length > size - at - 4)
            return false;
        if (type == kUsername) { // this side's name, a colon and the viewer's
            named = length > name && std::memcmp(value, rtc->ice_ufrag, name) == 0 &&
                    value[name] == ':';
        } else if (type == kUseCandidate) {
            nominated = true;
        } else if (type == kMessageIntegrity) { // the last attribute that counts
            std::uint8_t tag[20];
            stun_integrity(message, at, tag);
            return named && length == sizeof(tag) && std::memcmp(value, tag, sizeof(tag)) == 0;
        }
        at += 4 + (length + 3) / 4 * 4;
    }
    return false;
}

/** @brief Whether an address of the viewer has passed a connectivity check. */
bool is_checked(const sockaddr_in& from) {
    return from.sin_port != 0 &&
           std::any_of(std::begin(rtc->checked), std::end(rtc->checked), [&](const auto& known) {
               return known.sin_port == from.sin_port &&
                      known.sin_addr.s_addr == from.sin_addr.s_addr;
           });
}

/**
 * @brief Answers an ICE connectivity check (RFC 5389 Binding, RFC 8445 ICE-lite).
 *
 * Others get no answer. A viewer with several addresses checks each one and nominates the one it
 * selected, at the start and after a change of its network.
 */
void handle_stun(const std::uint8_t* message, const std::size_t size, const sockaddr_in& from) {
    bool nominated{};
    if (get16(message) != 1 || get32(message + 4) != 0x2112A442U ||
        20U + get16(message + 2) != size || !authentic(message, size, nominated))
        return;
    if (!is_checked(from)) {
        rtc->checked[rtc->next_checked] = from;
        rtc->next_checked =
            static_cast<std::uint8_t>((rtc->next_checked + 1U) % std::size(rtc->checked));
    }
    if (nominated || rtc->peer.sin_port == 0)
        rtc->peer = from;
    last_stun.store(monotonic_milliseconds());
    consent.store(true);
    std::uint8_t response[100]{};
    response[0] = 0x01; // Binding success
    response[1] = 0x01;
    std::memcpy(response + 4, message + 4, 16); // magic cookie and transaction ID
    std::size_t position = 20;
    // XOR-MAPPED-ADDRESS
    put16(response + position, 0x0020);
    put16(response + position + 2, 8);
    put16(response + position + 4, 0x0001);
    put16(response + position + 6, ntohs(from.sin_port) ^ 0x2112U);
    const auto* ip = reinterpret_cast<const std::uint8_t*>(&from.sin_addr.s_addr);
    static constexpr std::uint8_t kMagic[4] = {0x21, 0x12, 0xA4, 0x42};
    for (std::size_t i = 0; i < 4; ++i)
        response[position + 8 + i] = ip[i] ^ kMagic[i];
    position += 12;
    put16(response + position, kMessageIntegrity);
    put16(response + position + 2, 20);
    stun_integrity(response, position, response + position + 4);
    position += 24;
    // FINGERPRINT: CRC-32 of everything before it, XOR 0x5354554E.
    put16(response + 2, static_cast<std::uint32_t>(position - 20 + 8));
    put16(response + position, 0x8028);
    put16(response + position + 2, 4);
    const std::uint32_t crc = support::crc32_finalize(
        support::crc32_update(support::kCrc32InitialState, response, position));
    put32(response + position + 4, crc ^ 0x5354554EU);
    position += 8;
    (void)send_to(from, response, position);
}

void compute_cookie(std::uint8_t* cookie) {
    br_hmac_key_context key;
    br_hmac_key_init(&key, &br_sha256_vtable, rtc->cookie_secret, sizeof(rtc->cookie_secret));
    br_hmac_context hmac;
    br_hmac_init(&hmac, &key, kCookie);
    br_hmac_update(&hmac, rtc->client_random, 32);
    br_hmac_update(&hmac, &rtc->peer.sin_addr.s_addr, 4);
    br_hmac_update(&hmac, &rtc->peer.sin_port, 2);
    br_hmac_out(&hmac, cookie);
}

void send_hello_verify() {
    compute_cookie(rtc->expected_cookie);
    std::uint8_t packet[kRecordHeader + kHandshakeHeader + 3 + kCookie];
    std::uint8_t* body = packet + kRecordHeader + kHandshakeHeader;
    put16(body, kDtlsVersion);
    body[2] = kCookie;
    std::memcpy(body + 3, rtc->expected_cookie, kCookie);
    handshake_header(packet + kRecordHeader, kHelloVerify, 3 + kCookie, rtc->server_message_seq++);
    record_header(packet, kHandshake, 0, rtc->seq_out++, kHandshakeHeader + 3 + kCookie);
    remember_flight(packet, sizeof(packet));
    send_raw(packet, sizeof(packet));
}

/** @brief Adds one handshake message to the flight, as its own epoch-0 record, and hashes it. */
bool append_message(const std::uint8_t type, const std::uint8_t* body, const std::size_t size) {
    auto& s = *rtc;
    if (s.last_flight_size + kRecordHeader + kHandshakeHeader + size > sizeof(s.last_flight))
        return false;
    std::uint8_t* const record = s.last_flight + s.last_flight_size;
    std::uint8_t* const message = record + record_header(record, kHandshake, 0, s.seq_out++,
                                               static_cast<std::uint16_t>(kHandshakeHeader + size));
    handshake_header(message, type, static_cast<std::uint32_t>(size), s.server_message_seq++);
    if (size)
        std::memcpy(message + kHandshakeHeader, body, size);
    br_sha256_update(&s.transcript, message, kHandshakeHeader + size);
    s.last_flight_size += kRecordHeader + kHandshakeHeader + size;
    return true;
}

/** @brief ServerHello to ServerHelloDone, with a CertificateRequest, in one datagram. */
bool send_server_flight() {
    if (crypto_random(rtc->server_random, 32) != CryptoRandomResult::success)
        return false;
    rtc->last_flight_size = 0;
    // ServerHello with use_srtp, uncompressed points and extended_master_secret.
    std::uint8_t hello[64];
    std::size_t h{};
    put16(hello, kDtlsVersion);
    h += 2;
    std::memcpy(hello + h, rtc->server_random, 32);
    h += 32;
    hello[h++] = 0; // no session ID
    put16(hello + h, kCipherSuite);
    h += 2;
    hello[h++] = 0; // no compression
    const std::size_t extensions = h;
    h += 2;
    put16(hello + h, kExtUseSrtp);
    put16(hello + h + 2, 5);
    put16(hello + h + 4, 2);
    put16(hello + h + 6, kSrtpAes128Sha1_80);
    hello[h + 8] = 0; // no MKI
    h += 9;
    put16(hello + h, kExtPointFormats);
    put16(hello + h + 2, 2);
    hello[h + 4] = 1;
    hello[h + 5] = 0;
    h += 6;
    put16(hello + h, kExtExtendedMasterSecret);
    put16(hello + h + 2, 0);
    h += 4;
    put16(hello + extensions, static_cast<std::uint32_t>(h - extensions - 2));
    if (!append_message(kServerHello, hello, h) ||
        !append_message(kCertificate, rtc->identity.certificate, rtc->identity.certificate_size))
        return false;

    // ServerKeyExchange: ECParameters, the ephemeral key and its ECDSA-SHA256 signature.
    std::uint8_t exchange[4 + kP256Point + 4 + 80];
    std::size_t e{};
    exchange[e++] = 3; // named_curve
    put16(exchange + e, kNamedCurveP256);
    e += 2;
    exchange[e++] = static_cast<std::uint8_t>(kP256Point);
    if (!make_key(rtc->ecdhe_key, rtc->ecdhe_private, exchange + e))
        return false;
    e += kP256Point;
    br_sha256_context hash;
    br_sha256_init(&hash);
    br_sha256_update(&hash, rtc->client_random, 32);
    br_sha256_update(&hash, rtc->server_random, 32);
    br_sha256_update(&hash, exchange, e);
    std::uint8_t digest[32];
    br_sha256_out(&hash, digest);
    const auto signature_size = sign(rtc->identity, digest, exchange + e + 4);
    if (signature_size == 0)
        return false;
    put16(exchange + e, kEcdsaP256Sha256);
    put16(exchange + e + 2, static_cast<std::uint32_t>(signature_size));
    e += 4 + signature_size;

    // One certificate type, ecdsa_sign, one signature scheme and no names of authorities.
    constexpr std::uint8_t kRequest[] = {
        1, 64, 0, 2, kEcdsaP256Sha256 >> 8, kEcdsaP256Sha256 & 0xFF, 0, 0};
    if (!append_message(kServerKeyExchange, exchange, e) ||
        !append_message(kCertificateRequest, kRequest, sizeof(kRequest)) ||
        !append_message(kServerHelloDone, nullptr, 0))
        return false;
    send_raw(rtc->last_flight, rtc->last_flight_size);
    return true;
}

/** @brief Extended master secret (RFC 7627) and the GCM keys. */
void derive_keys(const std::uint8_t* premaster, const std::size_t size) {
    std::uint8_t session_hash[32];
    transcript_hash(session_hash);
    br_tls_prf_seed_chunk chunk{session_hash, sizeof(session_hash)};
    br_tls12_sha256_prf(
        rtc->master_secret, 48, premaster, size, "extended master secret", 1, &chunk);
    std::uint8_t seed[64];
    std::memcpy(seed, rtc->server_random, 32);
    std::memcpy(seed + 32, rtc->client_random, 32);
    chunk = {seed, sizeof(seed)};
    std::uint8_t block[40];
    br_tls12_sha256_prf(block, sizeof(block), rtc->master_secret, 48, "key expansion", 1, &chunk);
    std::memcpy(rtc->client_write_key, block, 16);
    std::memcpy(rtc->server_write_key, block + 16, 16);
    std::memcpy(rtc->client_write_iv, block + 32, 4);
    std::memcpy(rtc->server_write_iv, block + 36, 4);
    br_aes_big_ctr_init(&rtc->encrypt_aes, rtc->server_write_key, 16);
    br_gcm_init(&rtc->encrypt, &rtc->encrypt_aes.vtable, br_ghash_ctmul32);
    br_aes_big_ctr_init(&rtc->decrypt_aes, rtc->client_write_key, 16);
    br_gcm_init(&rtc->decrypt, &rtc->decrypt_aes.vtable, br_ghash_ctmul32);
}

void finished_data(const char* label, std::uint8_t* out) {
    std::uint8_t digest[32];
    transcript_hash(digest);
    br_tls_prf_seed_chunk chunk{digest, sizeof(digest)};
    br_tls12_sha256_prf(out, 12, rtc->master_secret, 48, label, 1, &chunk);
}

void send_server_finished() {
    std::uint8_t flight[128];
    std::size_t position = record_header(flight, kChangeCipherSpec, 0, rtc->seq_out++, 1);
    flight[position++] = 1;
    rtc->epoch_out = 1;
    rtc->seq_out = 0;
    std::uint8_t finished[kHandshakeHeader + 12];
    handshake_header(finished, kFinished, 12, rtc->server_message_seq++);
    finished_data("server finished", finished + kHandshakeHeader);
    position += encrypt_record(flight + position, kHandshake, finished, sizeof(finished));
    remember_flight(flight, position);
    send_raw(flight, position);
}

/** @brief SRTP session keys (RFC 3711 §4.3, AES-CM PRF). */
void srtp_kdf(Srtp& srtp, const std::uint8_t label) {
    std::uint8_t iv[16]{};
    std::memcpy(iv, srtp.master_salt, kMasterSalt);
    iv[7] ^= label;
    std::uint8_t out[32]{};
    br_aes_big_ctr_keys kdf;
    br_aes_big_ctr_init(&kdf, srtp.master_key, kMasterKey);
    // BearSSL's counter covers bytes 12..15; SRTP's 16-bit block counter is 14..15.
    const std::uint32_t counter = (std::uint32_t(iv[12]) << 24) | (std::uint32_t(iv[13]) << 16);
    const std::uint8_t kind = label % kRtcpLabels;
    const std::size_t size = kind == kLabelAuthentication ? 20 : 16;
    br_aes_big_ctr_run(&kdf, iv, counter, out, size);
    if (kind == kLabelEncryption)
        std::memcpy(srtp.encryption_key, out, 16);
    else if (kind == kLabelSalt)
        std::memcpy(srtp.salt_key, out, 14);
    else
        std::memcpy(srtp.auth_key, out, 20);
}

/** @brief Session keys of SRTP (label base 0) or SRTCP (base 3) from a master key and salt. */
void derive(
    Srtp& srtp, const std::uint8_t* key, const std::uint8_t* salt, const std::uint8_t base) {
    std::memcpy(srtp.master_key, key, kMasterKey);
    std::memcpy(srtp.master_salt, salt, kMasterSalt);
    srtp_kdf(srtp, static_cast<std::uint8_t>(base + kLabelEncryption));
    srtp_kdf(srtp, static_cast<std::uint8_t>(base + kLabelSalt));
    srtp_kdf(srtp, static_cast<std::uint8_t>(base + kLabelAuthentication));
    br_aes_big_ctr_init(&srtp.aes, srtp.encryption_key, 16);
    br_hmac_key_init(&srtp.hmac, &br_sha1_vtable, srtp.auth_key, 20);
}

/** @brief Both sides' keys from the exporter "EXTRACTOR-dtls_srtp" (RFC 5764). */
void export_srtp_keys() {
    std::uint8_t seed[64];
    std::memcpy(seed, rtc->client_random, 32);
    std::memcpy(seed + 32, rtc->server_random, 32);
    br_tls_prf_seed_chunk chunk{seed, sizeof(seed)};
    std::uint8_t material[60];
    br_tls12_sha256_prf(
        material, sizeof(material), rtc->master_secret, 48, "EXTRACTOR-dtls_srtp", 1, &chunk);
    // Client key, server key, client salt, server salt.
    for (Track* track : {&rtc->video, &rtc->audio}) {
        derive(track->srtp, material + 16, material + 46, 0);
        derive(track->srtcp, material + 16, material + 46, kRtcpLabels);
        track->roc = 0;
    }
    derive(rtc->peer_srtcp, material, material + 32, kRtcpLabels);
}

/** @brief Reads the client random, the cookie and whether the client offers our profile. */
bool parse_client_hello(const std::uint8_t* body, const std::size_t size, const bool retry) {
    if (size < 38)
        return false;
    std::size_t p = 2;
    std::memcpy(rtc->client_random, body + p, 32);
    p += 32;
    p += 1U + body[p];
    if (p >= size)
        return false;
    const std::uint8_t cookie = body[p++];
    if (p + cookie > size)
        return false;
    if (!retry) // the first hello only provides the random for the cookie
        return true;
    if (cookie != kCookie || std::memcmp(body + p, rtc->expected_cookie, kCookie) != 0)
        return false;
    p += cookie;
    rtc->use_srtp = false;
    if (p + 2 > size)
        return true;
    p += 2U + get16(body + p); // cipher suites
    if (p + 1 > size)
        return true;
    p += 1U + body[p]; // compression methods
    if (p + 2 > size)
        return true;
    const std::size_t end = std::min(size, p + 2U + get16(body + p));
    p += 2;
    while (p + 4 <= end) {
        const std::uint16_t type = get16(body + p), length = get16(body + p + 2);
        p += 4;
        if (p + length > end)
            break;
        if (type == kExtUseSrtp && length >= 4) {
            const std::uint16_t profiles = get16(body + p);
            for (std::size_t i = 0; i + 1 < profiles && 2 + i + 1 < length; i += 2)
                if (get16(body + p + 2 + i) == kSrtpAes128Sha1_80)
                    rtc->use_srtp = true;
        }
        p += length;
    }
    return true;
}

void handshake_complete() {
    rtc->hs = Handshake::done;
    state.store(State::connected);
    if (!rtc->use_srtp) {
        AddLog(LogLevel::error, "WebRTC: DTLS done, but no SRTP profile agreed");
        return;
    }
    export_srtp_keys();
    rtc->waiting_for_idr = true;
    state.store(State::streaming);
    AddLog(LogLevel::info, "WebRTC: DTLS-SRTP established");
}

/** @brief Ends the handshake with a fatal alert; only a new offer starts another. */
void fail_handshake(const std::uint8_t alert, const char* reason) {
    AddLog(LogLevel::error, "WebRTC: %s", reason);
    std::uint8_t packet[kRecordHeader + 2];
    record_header(packet, kAlert, 0, rtc->seq_out++, 2);
    packet[kRecordHeader] = 2; // fatal
    packet[kRecordHeader + 1] = alert;
    send_raw(packet, sizeof(packet));
    rtc->hs = Handshake::idle;
}

/**
 * @brief Adds a fragment of a message; a ClientHello with a post-quantum key share, for one, is
 * too long for one datagram. Fragments must come in order; after a loss the client sends all of
 * them again.
 * @return The whole message with the header of an unfragmented one, or null while parts miss.
 */
const std::uint8_t* join_message(const std::uint8_t* fragment, const std::uint32_t length,
    const std::uint32_t offset, const std::uint32_t part) {
    auto& s = *rtc;
    if (kHandshakeHeader + length > sizeof(s.message))
        return nullptr;
    if (offset == 0) {
        std::memcpy(s.message, fragment, 6); // type, length and sequence
        put24(s.message + 6, 0);
        put24(s.message + 9, length);
    } else if (offset != s.message_size || std::memcmp(s.message, fragment, 6) != 0) {
        return nullptr;
    }
    std::memcpy(s.message + kHandshakeHeader + offset, fragment + kHandshakeHeader, part);
    s.message_size = offset + part;
    return s.message_size == length ? s.message : nullptr;
}

/** @brief Compares the viewer's certificate with the SDP's fingerprint and takes its key. */
bool take_certificate(const std::uint8_t* body, const std::size_t size) {
    // The size of the list, then of the viewer's own certificate. An empty list has none.
    const std::uint8_t* const certificate = body + std::min<std::size_t>(size, 6);
    const std::size_t length = size < 6 ? 0U : std::min<std::size_t>(get24(body + 3), size - 6);
    std::uint8_t digest[32];
    sha256(certificate, length, digest);
    if (std::memcmp(digest, rtc->client_fingerprint, sizeof(digest)) != 0) {
        fail_handshake(
            kBadCertificate, "the viewer's certificate does not match the SDP's fingerprint");
        return false;
    }
    // The fingerprint vouches for every byte, so the key is found without an X.509 parser.
    const std::uint8_t* const end = certificate + length;
    const auto* const key =
        std::search(certificate, end, std::begin(kP256KeyInfo), std::end(kP256KeyInfo));
    if (static_cast<std::size_t>(end - key) < sizeof(kP256KeyInfo) + kP256Point) {
        fail_handshake(kUnsupportedCertificate, "the viewer's certificate has no P-256 key");
        return false;
    }
    std::memcpy(rtc->client_point, key + sizeof(kP256KeyInfo), kP256Point);
    return true;
}

/** @brief Checks the signature of a CertificateVerify over the messages before it. */
bool verify_client(const std::uint8_t* body, const std::size_t size) {
    if (size < 4 || get16(body) != kEcdsaP256Sha256 || 4U + get16(body + 2) != size)
        return false;
    std::uint8_t digest[32];
    transcript_hash(digest);
    const br_ec_public_key key{BR_EC_secp256r1, rtc->client_point, kP256Point};
    return br_ecdsa_vrfy_asn1_get_default()(
               br_ec_get_default(), digest, sizeof(digest), &key, body + 4, size - 4) == 1;
}

/** @brief Agrees on the keys with the point of a ClientKeyExchange. */
bool agree_keys(const std::uint8_t* body, const std::size_t size) {
    std::uint8_t point[kP256Point];
    if (size != 1 + kP256Point || body[0] != kP256Point)
        return false;
    std::memcpy(point, body + 1, kP256Point);
    const br_ec_impl* ec = br_ec_get_default();
    if (!ec->mul(point, kP256Point, rtc->ecdhe_key.x, rtc->ecdhe_key.xlen, BR_EC_secp256r1))
        return false;
    std::size_t x_size{};
    const std::size_t x_at = ec->xoff(BR_EC_secp256r1, &x_size);
    derive_keys(point + x_at, x_size);
    return true;
}

/**
 * @brief Takes the next message of the client's flight: Certificate, ClientKeyExchange, then
 * CertificateVerify. Its Finished follows encrypted.
 */
void handle_client_message(const std::uint8_t* message, const std::size_t length) {
    auto& s = *rtc;
    const std::uint8_t* body = message + kHandshakeHeader;
    if (message[0] != s.awaited || s.awaited == kFinished) // which only counts encrypted
        return;
    if (s.awaited == kCertificateVerify && !verify_client(body, length)) {
        fail_handshake(kDecryptError, "the viewer does not hold its certificate's key");
        return;
    }
    br_sha256_update(&s.transcript, message, kHandshakeHeader + length);
    if (s.awaited == kCertificate) {
        if (!take_certificate(body, length))
            return;
        s.awaited = kClientKeyExchange;
    } else if (s.awaited == kClientKeyExchange) {
        if (!agree_keys(body, length)) { // from the hash that has this message
            fail_handshake(kIllegalParameter, "ECDH failed");
            return;
        }
        s.awaited = kCertificateVerify;
    } else {
        s.awaited = kFinished;
    }
    ++s.client_sequence;
}

/** @brief Handles an unencrypted handshake message, or adds a part of one. */
void handle_fragment(const std::uint8_t* fragment) {
    auto& s = *rtc;
    const std::uint8_t type = fragment[0];
    const std::uint32_t length = get24(fragment + 1), offset = get24(fragment + 6);
    const std::uint32_t part = get24(fragment + 9);
    if (offset + part > length)
        return;
    if (s.hs == Handshake::wait_client) {
        if (type == kClientHello) { // the server's flight was lost
            if (offset + part == length)
                send_raw(s.last_flight, s.last_flight_size);
            return;
        }
        // One that came before, or that comes too early. The client sends its flight again until
        // it has the answer, so every message gets its turn.
        if (get16(fragment + 4) != s.client_sequence)
            return;
    }
    const std::uint8_t* const message =
        part == length ? fragment : join_message(fragment, length, offset, part);
    if (!message)
        return;
    const std::uint8_t* const body = message + kHandshakeHeader;
    switch (s.hs) {
    case Handshake::wait_hello:
        if (type == kClientHello && parse_client_hello(body, length, false)) {
            send_hello_verify();
            s.hs = Handshake::wait_cookie;
            state.store(State::handshaking);
        }
        break;
    case Handshake::wait_cookie: {
        if (type != kClientHello || length < 38)
            break;
        const std::size_t cookie_at = 35U + body[34];
        if (cookie_at >= length)
            break;
        if (body[cookie_at] == 0) { // retransmitted first hello: repeat the same HVR
            send_raw(s.last_flight, s.last_flight_size);
            break;
        }
        if (!parse_client_hello(body, length, true)) {
            send_hello_verify();
            break;
        }
        br_sha256_init(&s.transcript);
        br_sha256_update(&s.transcript, message, kHandshakeHeader + length);
        s.awaited = kCertificate;
        s.client_sequence = static_cast<std::uint16_t>(get16(message + 4) + 1U);
        if (send_server_flight())
            s.hs = Handshake::wait_client;
        else
            AddLog(LogLevel::error, "WebRTC: server flight failed");
        break;
    }
    case Handshake::wait_client:
        handle_client_message(message, length);
        break;
    default:
        break;
    }
}

/** @brief Checks the client's Finished, the one message under the new keys, and answers it. */
void handle_finished(const std::uint8_t* record, const std::size_t size) {
    std::uint8_t plain[kHandshakeHeader + 12], expected[12];
    std::size_t plain_size{};
    if (!decrypt_record(record, size, plain, sizeof(plain), plain_size) ||
        plain_size != sizeof(plain))
        return;
    handshake_header(expected, kFinished, 12, rtc->client_sequence);
    if (std::memcmp(plain, expected, kHandshakeHeader) != 0)
        return;
    finished_data("client finished", expected);
    if (std::memcmp(plain + kHandshakeHeader, expected, 12) != 0) {
        AddLog(LogLevel::error, "WebRTC: client Finished mismatch");
        return;
    }
    br_sha256_update(&rtc->transcript, plain, sizeof(plain));
    send_server_finished();
    handshake_complete();
}

/** @brief Handles a handshake record; an unencrypted one can hold several messages. */
void handle_handshake_record(const std::uint8_t* record, const std::size_t size) {
    const std::uint16_t epoch = get16(record + 3);
    // Only the messages up to CertificateVerify give the keys, and prove the viewer.
    if (epoch == 1 && rtc->hs == Handshake::wait_client && rtc->awaited == kFinished)
        handle_finished(record, size);
    if (epoch != 0)
        return;
    for (std::size_t at = kRecordHeader; at + kHandshakeHeader <= size;) {
        const std::size_t part = kHandshakeHeader + get24(record + at + 9);
        if (part > size - at)
            return;
        handle_fragment(record + at);
        at += part;
    }
}

/** @brief The AES-CM IV of RFC 3711 for an SSRC and packet index. */
void srtp_iv(const Srtp& srtp, const std::uint32_t ssrc, const std::uint64_t index,
    std::uint8_t (&iv)[16], std::uint32_t& counter) {
    std::memset(iv, 0, sizeof(iv));
    std::memcpy(iv, srtp.salt_key, 14);
    for (int i = 0; i < 4; ++i)
        iv[4 + i] ^= static_cast<std::uint8_t>(ssrc >> (24 - 8 * i));
    for (int i = 0; i < 6; ++i)
        iv[8 + i] ^= static_cast<std::uint8_t>(index >> (40 - 8 * i));
    counter = (std::uint32_t(iv[12]) << 24) | (std::uint32_t(iv[13]) << 16);
}

void srtp_tag(const Srtp& srtp, const std::uint8_t* data, const std::size_t size,
    const std::uint8_t* extra, const std::size_t extra_size, std::uint8_t* tag) {
    br_hmac_context hmac;
    br_hmac_init(&hmac, &srtp.hmac, 0);
    br_hmac_update(&hmac, data, size);
    if (extra_size)
        br_hmac_update(&hmac, extra, extra_size);
    std::uint8_t full[20];
    br_hmac_out(&hmac, full);
    std::memcpy(tag, full, kAuthTag);
}

/**
 * @brief Takes the index of an authentic SRTCP packet; each SSRC counts its own (RFC 3711 §3.2.1).
 *
 * A browser has one SSRC per track. A further one replaces the one heard longest ago, so no sender
 * is ever shut out; a replay from a replaced one costs no more than a keyframe.
 * @return false for a replay.
 */
bool take_srtcp_index(const std::uint32_t ssrc, const std::uint32_t index) {
    auto& [latest, other] = rtc->peer_reports;
    if (!latest.known || latest.ssrc != ssrc)
        std::swap(latest, other);
    if (latest.known && latest.ssrc == ssrc && static_cast<std::int32_t>(index - latest.index) <= 0)
        return false;
    latest = {ssrc, index, true};
    return true;
}

/** @brief Checks and decrypts the viewer's SRTCP; asks for an IDR on PLI or FIR. */
void handle_rtcp(std::uint8_t* data, std::size_t size) {
    if (state.load() != State::streaming || size < 8 + kSrtcpTrailer + kAuthTag)
        return;
    const std::size_t body = size - kAuthTag;
    std::uint8_t tag[kAuthTag];
    srtp_tag(rtc->peer_srtcp, data, body, nullptr, 0, tag);
    if (std::memcmp(tag, data + body, kAuthTag) != 0)
        return;
    const std::size_t end = body - kSrtcpTrailer;
    const std::uint32_t trailer = get32(data + end);
    const std::uint32_t index = trailer & 0x7FFFFFFFU;
    const std::uint32_t ssrc = get32(data + 4);
    // A replayed report must not trigger another IDR.
    if (!take_srtcp_index(ssrc, index))
        return;
    if ((trailer & 0x80000000U) != 0U) {
        std::uint8_t iv[16];
        std::uint32_t counter{};
        srtp_iv(rtc->peer_srtcp, ssrc, index, iv, counter);
        br_aes_big_ctr_run(&rtc->peer_srtcp.aes, iv, counter, data + 8, end - 8);
    }
    for (std::size_t offset = 0; offset + 4 <= end;) {
        const std::size_t length = (std::size_t(get16(data + offset + 2)) + 1U) * 4U;
        if (offset + length > end)
            break;
        const std::uint8_t type = data[offset + 1];
        const std::uint8_t format = data[offset] & 0x1FU;
        if (type == 206 && (format == 1 || format == 4)) // PLI or FIR
            camera_h264::request_keyframe();
        offset += length;
    }
}

/** @brief The clock of the sender reports, which only has to be the same for both tracks. */
timeval report_clock() {
    timeval time{};
    if (gettimeofday(&time, nullptr) != 0) { // The BK7258 has none; RFC 3550 allows the uptime.
        const auto now = monotonic_milliseconds();
        time.tv_sec = static_cast<time_t>(now / 1000U);
        time.tv_usec = static_cast<suseconds_t>(now % 1000U * 1000U);
    }
    return time;
}

/** @brief Sends a sender report for a track every few seconds (RFC 3550 §6.4.1, SRTCP). */
void send_report(Track& track) {
    const Lock lock;
    const std::uint32_t now = monotonic_milliseconds();
    if (state.load() != State::streaming || static_cast<std::int32_t>(now - track.next_report) < 0)
        return;
    track.next_report = now + kReportMilliseconds;
    const auto time = report_clock();
    std::uint8_t packet[28 + kSrtcpTrailer + kAuthTag];
    packet[0] = 0x80;
    packet[1] = 200;
    put16(packet + 2, 6);
    put32(packet + 4, track.ssrc);
    put32(packet + 8, static_cast<std::uint32_t>(time.tv_sec) + 2208988800U);
    put32(packet + 12, static_cast<std::uint32_t>((std::uint64_t(time.tv_usec) << 32) / 1000000U));
    put32(packet + 16, track.timestamp);
    put32(packet + 20, track.packets);
    put32(packet + 24, track.octets);
    track.report_index = (track.report_index + 1U) & 0x7FFFFFFFU;
    std::uint8_t iv[16];
    std::uint32_t counter{};
    srtp_iv(track.srtcp, track.ssrc, track.report_index, iv, counter);
    br_aes_big_ctr_run(&track.srtcp.aes, iv, counter, packet + 8, 20);
    put32(packet + 28, 0x80000000U | track.report_index);
    srtp_tag(track.srtcp, packet, 28 + kSrtcpTrailer, nullptr, 0, packet + 28 + kSrtcpTrailer);
    send_raw(packet, sizeof(packet));
}

/** @brief Dispatches one datagram: STUN, RTCP feedback, ignored RTP, or DTLS records. */
void handle_datagram(const std::uint8_t* data, const std::size_t size, const sockaddr_in& from) {
    if (size >= 20 && data[0] < 2) {
        handle_stun(data, size, from);
        return;
    }
    if (!is_checked(from))
        return;
    if (data[0] >= 128 && data[0] < 192) {
        // RTCP shares the socket (rtcp-mux); its packet types are 192 to 223.
        if (size >= 2 && data[1] >= 192 && data[1] <= 223)
            handle_rtcp(const_cast<std::uint8_t*>(data), size);
        return;
    }
    if (data[0] < 20 || data[0] > 63)
        return;
    rtc->peer = from; // the address the viewer selected, also before it nominates that
    for (std::size_t offset = 0; offset + kRecordHeader <= size;) {
        const std::uint8_t type = data[offset];
        const std::uint16_t epoch = get16(data + offset + 3);
        const std::uint16_t length = get16(data + offset + 11);
        if (length == 0 || length > 2048 || offset + kRecordHeader + length > size)
            break;
        const std::uint8_t* record = data + offset;
        // ChangeCipherSpec tells no more than the epoch of the records after it.
        if (type == kHandshake) {
            if (rtc->hs != Handshake::done)
                handle_handshake_record(record, kRecordHeader + length);
            else if (epoch == 1) // a lost final flight: repeat it
                send_raw(rtc->last_flight, rtc->last_flight_size);
        } else if (type == kAlert && length >= 2) {
            AddLog(LogLevel::error, "WebRTC: DTLS alert %u/%u", unsigned(record[kRecordHeader]),
                unsigned(record[kRecordHeader + 1]));
        }
        offset += kRecordHeader + length;
    }
}

/** @brief The receiving task; ends within a socket timeout after stop(). */
void receive() {
    constexpr std::size_t kCapacity = 1500;
    const auto buffer = std::unique_ptr<std::uint8_t[]>(new (std::nothrow) std::uint8_t[kCapacity]);
    if (!buffer)
        AddLog(LogLevel::error, "WebRTC: no memory");
    while (buffer && running.load()) {
        sockaddr_in from{};
        socklen_t from_size = sizeof(from);
        const auto received = lwip_recvfrom(
            udp, buffer.get(), kCapacity, 0, reinterpret_cast<sockaddr*>(&from), &from_size);
        if (received <= 0)
            continue;
        const Lock lock;
        if (state.load() >= State::answered)
            handle_datagram(buffer.get(), static_cast<std::size_t>(received), from);
    }
}

/** @brief Builds the next RTP packet of @p track (AES-CM and HMAC-SHA1-80). @return Its size. */
std::size_t encrypt_packet(Track& track, const std::uint8_t* head, const std::size_t head_size,
    const std::uint8_t* payload, const std::size_t payload_size, const bool marker,
    std::uint8_t* packet) {
    const std::size_t size = head_size + payload_size;
    packet[0] = 0x80;
    packet[1] = static_cast<std::uint8_t>(track.payload_type | (marker ? 0x80U : 0U));
    put16(packet + 2, track.sequence);
    put32(packet + 4, track.timestamp);
    put32(packet + 8, track.ssrc);
    std::memcpy(packet + 12, head, head_size);
    std::memcpy(packet + 12 + head_size, payload, payload_size);
    const std::uint64_t index = (std::uint64_t(track.roc) << 16) | track.sequence;
    std::uint8_t iv[16];
    std::uint32_t counter{};
    srtp_iv(track.srtp, track.ssrc, index, iv, counter);
    br_aes_big_ctr_run(&track.srtp.aes, iv, counter, packet + 12, size);
    std::uint8_t roc[4];
    put32(roc, track.roc);
    srtp_tag(track.srtp, packet, 12 + size, roc, 4, packet + 12 + size);
    ++track.packets;
    track.octets += static_cast<std::uint32_t>(size);
    if (++track.sequence == 0)
        ++track.roc;
    return 12 + size + kAuthTag;
}

/**
 * @brief Encrypts and sends one RTP packet whose payload is @p head and @p payload.
 * @param room_ms How long to wait while lwIP has no memory for it; stop() ends the wait.
 * @return false when it was not sent.
 */
bool send_srtp(Track& track, const std::uint8_t* head, const std::size_t head_size,
    const std::uint8_t* payload, const std::size_t payload_size, const bool marker,
    const std::uint32_t room_ms) {
    if (head_size + payload_size > kMaxPayload)
        return false;
    std::uint8_t packet[12 + kMaxPayload + kAuthTag];
    std::size_t size{};
    sockaddr_in peer{};
    const auto started = monotonic_milliseconds();
    for (;;) {
        {
            const Lock lock;
            if (!running.load() || state.load() != State::streaming || !track.active)
                return false;
            if (size == 0U) {
                size =
                    encrypt_packet(track, head, head_size, payload, payload_size, marker, packet);
                peer = rtc->peer;
            }
            const int error = send_to(peer, packet, size);
            if (error != ENOMEM)
                return error == 0;
        }
        if (monotonic_milliseconds() - started >= room_ms)
            return false;
        sleep_for_milliseconds(2);
    }
}

/** @brief Sends one NAL unit whole or as FU-A fragments. @param last It ends the access unit. */
bool send_nal(const std::uint8_t* nal, const std::size_t size, const bool last) {
    if (size <= kMaxPayload)
        return send_srtp(rtc->video, nullptr, 0, nal, size, last, kRoomMilliseconds);
    const std::uint8_t indicator = static_cast<std::uint8_t>((nal[0] & 0xE0U) | 28U);
    const std::uint8_t type = nal[0] & 0x1FU;
    for (std::size_t offset = 1; offset < size;) {
        const std::size_t chunk = std::min(size - offset, kMaxPayload - 2U);
        const bool end = offset + chunk >= size;
        const std::uint8_t head[2] = {indicator,
            static_cast<std::uint8_t>(type | (offset == 1 ? 0x80U : 0U) | (end ? 0x40U : 0U))};
        if (!send_srtp(rtc->video, head, sizeof(head), nal + offset, chunk, last && end,
                kRoomMilliseconds))
            return false;
        offset += chunk;
    }
    return true;
}

void base64(
    const std::uint8_t* data, const std::size_t size, char* out, const std::size_t capacity) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::size_t o{};
    for (std::size_t i = 0; i < size && o + 4 < capacity; i += 3) {
        std::uint32_t n = std::uint32_t(data[i]) << 16;
        if (i + 1 < size)
            n |= std::uint32_t(data[i + 1]) << 8;
        if (i + 2 < size)
            n |= data[i + 2];
        out[o++] = kTable[(n >> 18) & 63U];
        out[o++] = kTable[(n >> 12) & 63U];
        out[o++] = i + 1 < size ? kTable[(n >> 6) & 63U] : '=';
        out[o++] = i + 2 < size ? kTable[n & 63U] : '=';
    }
    out[o] = '\0';
}

void start_track(Track& track, const std::uint8_t payload_type, const std::uint32_t* random) {
    track.payload_type = payload_type;
    track.ssrc = random[0];
    track.sequence = static_cast<std::uint16_t>(random[1]);
    track.start = track.timestamp = random[2];
    track.next_report = monotonic_milliseconds();
}

/**
 * @brief Ends the session. The next one has fresh ICE credentials, tracks and handshake.
 * @return Whether the secrets were drawn.
 */
bool reset_session() {
    auto& s = *rtc;
    current.store(0);
    state.store(State::idle);
    consent.store(false);
    with_audio.store(false);
    std::memset(&s, 0, offsetof(Session, identity));
    std::uint32_t ice[5], tracks[6];
    if (crypto_random(ice, sizeof(ice)) != CryptoRandomResult::success ||
        crypto_random(tracks, sizeof(tracks)) != CryptoRandomResult::success ||
        crypto_random(s.cookie_secret, sizeof(s.cookie_secret)) != CryptoRandomResult::success)
        return false;
    std::snprintf(s.ice_ufrag, sizeof(s.ice_ufrag), "%08X", unsigned(ice[0]));
    std::snprintf(s.ice_pwd, sizeof(s.ice_pwd), "%08X%08X%08X%08X", unsigned(ice[1]),
        unsigned(ice[2]), unsigned(ice[3]), unsigned(ice[4]));
    start_track(s.video, 96, tracks);
    start_track(s.audio, audio_codec().payload_type, tracks + 3);
    s.hs = Handshake::wait_hello;
    return true;
}

/** @brief A track's section in the viewer's SDP, empty when the viewer does not take the track. */
struct Media final {
    std::string_view section;
    std::uint8_t payload_type;
};

/** @brief What the viewer's SDP says; the views point into its text. */
struct Remote final {
    Media video, audio;
    std::string_view bundle; // the mids of its BUNDLE group
    std::uint8_t fingerprint[32];
};

/** @brief Cuts the part before the next media section off an SDP. */
std::string_view cut_section(std::string_view& sdp) {
    const auto end = sdp.find("\nm=");
    const auto section = sdp.substr(0, end == std::string_view::npos ? end : end + 1);
    sdp.remove_prefix(section.size());
    return section;
}

/** @brief Returns what follows @p name, which starts with a line feed, in its first line. */
std::string_view value_of(const std::string_view part, const std::string_view name) {
    const auto at = part.find(name);
    if (at == std::string_view::npos)
        return {};
    const auto rest = part.substr(at + name.size());
    return rest.substr(0, rest.find_first_of("\r\n"));
}

bool has(const std::string_view part, const std::string_view text) {
    return part.find(text) != std::string_view::npos;
}

std::string_view mid_of(const std::string_view section) {
    return value_of(section, "\na=mid:");
}

/** @brief Splits "m=<media> <port> <protocol and formats>". */
bool media_line(const std::string_view section, std::string_view& media, std::string_view& port,
    std::string_view& rest) {
    const auto line = section.substr(0, section.find_first_of("\r\n"));
    const auto first = line.find(' ');
    const auto second = line.find(' ', first + 1U);
    if (first == std::string_view::npos || second == std::string_view::npos)
        return false;
    media = line.substr(0, first);
    port = line.substr(first + 1U, second - first - 1U);
    rest = line.substr(second + 1U);
    return true;
}

/** @brief Calls @p use with each mid of a BUNDLE group. */
template <typename Use> void for_each_mid(std::string_view group, Use use) {
    while (!group.empty()) {
        const auto end = std::min(group.find(' '), group.size());
        if (end != 0U)
            use(group.substr(0, end));
        group.remove_prefix(std::min(end + 1U, group.size()));
    }
}

bool in_group(const std::string_view group, const std::string_view section) {
    bool found{};
    for_each_mid(group, [&](const std::string_view mid) { found |= mid == mid_of(section); });
    return found;
}

/**
 * @brief Finds the payload type a viewer gave a codec in a media section.
 * @return For H.264 the first type with packetization-mode=1 and a Baseline profile, which the
 * encoders make, else the first with that mode, else the first; 0 without any.
 */
std::uint8_t payload_type(const std::string_view section, const std::string_view codec) {
    constexpr std::string_view kMap{"\na=rtpmap:"};
    std::uint8_t found{};
    bool found_mode{};
    for (auto at = section.find(kMap); at != std::string_view::npos;
        at = section.find(kMap, at + 1U)) {
        const auto map = value_of(section.substr(at), kMap);
        const auto space = std::min(map.find(' '), map.size());
        std::uint32_t type{};
        if (!support::parse_unsigned_decimal(map.substr(0, space), 127, type) ||
            map.substr(std::min(space + 1U, map.size())).substr(0, codec.size()) != codec)
            continue;
        char parameters[20];
        std::snprintf(parameters, sizeof(parameters), "\na=fmtp:%u ", unsigned(type));
        const auto format = value_of(section, parameters);
        const bool mode = has(format, "packetization-mode=1");
        if (codec != kH264 || (mode && has(format, "profile-level-id=42")))
            return static_cast<std::uint8_t>(type);
        if (found == 0U || (mode && !found_mode)) {
            found = static_cast<std::uint8_t>(type);
            found_mode = mode;
        }
    }
    return found;
}

/** @brief Reads the SHA-256 fingerprint of an SDP or of one section; false without one. */
bool read_fingerprint(const std::string_view part, std::uint8_t (&fingerprint)[32]) {
    const auto text = value_of(part, "\na=fingerprint:sha-256 ");
    if (text.size() != 32U * 3U - 1U)
        return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (i % 3U == 2U) {
            if (c != ':')
                return false;
            continue;
        }
        const int digit = c >= '0' && c <= '9'   ? c - '0'
                          : c >= 'A' && c <= 'F' ? c - 'A' + 10
                          : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                                 : -1;
        if (digit < 0)
            return false;
        fingerprint[i / 3U] = static_cast<std::uint8_t>(fingerprint[i / 3U] << 4 | digit);
    }
    return true;
}

/**
 * @brief Reads the viewer's offer or answer. Of each kind this side takes the first section that
 * wants to receive its codec.
 * @return false when it takes no track, or has no fingerprint, which WebRTC demands (RFC 8827).
 */
bool read_sdp(const std::string_view sdp, Remote& remote) {
    if (sdp.substr(0, 3) != "v=0")
        return false;
    auto rest = sdp;
    remote.bundle = value_of(cut_section(rest), "\na=group:BUNDLE ");
    while (!rest.empty()) {
        const auto section = cut_section(rest);
        std::string_view media, port, formats;
        if (!media_line(section, media, port, formats))
            return false;
        const bool video = media == "m=video";
        auto& taken = video ? remote.video : remote.audio;
        // Port 0 is a rejected section, unless it only waits for its group.
        if ((!video && media != "m=audio") || !taken.section.empty() ||
            (port == "0" && !has(section, "\na=bundle-only")) || has(section, "\na=sendonly") ||
            has(section, "\na=inactive"))
            continue;
        taken.payload_type = payload_type(section, video ? kH264 : kAudioCodec);
        if (taken.payload_type != 0U)
            taken.section = section;
    }
    // Both tracks share one transport, so without a common group there is only one.
    if (!remote.video.section.empty() && !(in_group(remote.bundle, remote.video.section) &&
                                             in_group(remote.bundle, remote.audio.section)))
        remote.audio = {};
    const auto section = remote.video.section.empty() ? remote.audio.section : remote.video.section;
    // A section may leave it to the session part, or to the first section of its group.
    return !section.empty() && (read_fingerprint(section, remote.fingerprint) ||
                                   read_fingerprint(sdp, remote.fingerprint));
}

/** @brief Takes over what the viewer's SDP says; the caller holds the mutex. */
void apply(const Remote& remote) {
    const auto take = [](Track& track, const Media& media) {
        track.active = !media.section.empty();
        if (track.active)
            track.payload_type = media.payload_type;
    };
    take(rtc->video, remote.video);
    take(rtc->audio, remote.audio);
    with_audio.store(rtc->audio.active);
    std::memcpy(rtc->client_fingerprint, remote.fingerprint, sizeof(remote.fingerprint));
}

/** @brief Text in a buffer; its size reaches the capacity when it does not fit. */
struct Text final {
    char* out;
    std::size_t capacity, size;

    __attribute__((format(printf, 2, 3))) void add(const char* format, ...) {
        std::va_list arguments;
        va_start(arguments, format);
        const int written = std::vsnprintf(out + size, capacity - size, format, arguments);
        va_end(arguments);
        size =
            written < 0 ? capacity : std::min(capacity, size + static_cast<std::size_t>(written));
    }
};

void add_mid(Text& sdp, const std::string_view mid) {
    if (!mid.empty())
        sdp.add("a=mid:%.*s\r\n", int(mid.size()), mid.data());
}

/** @brief Writes the H.264 format with the profile and the parameter sets of the encoder. */
void add_h264(Text& sdp, const unsigned type) {
    const std::uint8_t* sps{};
    const std::uint8_t* pps{};
    std::size_t sps_size{}, pps_size{};
    const bool known = camera_h264::parameter_sets(sps, sps_size, pps, pps_size);
    char profile[7] = "42001E";
    if (known && sps_size >= 4) // profile-level-id from the SPS itself
        std::snprintf(profile, sizeof(profile), "%02X%02X%02X", sps[1], sps[2], sps[3]);
    sdp.add("a=rtpmap:%u H264/90000\r\na=fmtp:%u packetization-mode=1;profile-level-id=%s", type,
        type, profile);
    if (known) {
        char sps_text[512], pps_text[256];
        base64(sps, sps_size, sps_text, sizeof(sps_text));
        base64(pps, pps_size, pps_text, sizeof(pps_text));
        sdp.add(";sprop-parameter-sets=%s,%s", sps_text, pps_text);
    }
    sdp.add("\r\na=rtcp-fb:%u nack pli\r\na=rtcp-fb:%u ccm fir\r\n", type, type);
}

/** @brief Writes the section of a track this side sends. */
void add_track(
    Text& sdp, const Track& track, const std::string_view mid, const char* setup, const char* ip) {
    const bool video = &track == &rtc->video;
    const char* const kind = video ? "video" : "audio";
    const unsigned type = track.payload_type, ssrc = unsigned(track.ssrc);
    sdp.add("m=%s %u UDP/TLS/RTP/SAVPF %u\r\nc=IN IP4 %s\r\na=rtcp-mux\r\n"
            "a=ice-ufrag:%s\r\na=ice-pwd:%s\r\na=setup:%s\r\n",
        kind, unsigned(kPort), type, ip, rtc->ice_ufrag, rtc->ice_pwd, setup);
    add_mid(sdp, mid);
    sdp.add("a=sendonly\r\n");
    if (video)
        add_h264(sdp, type);
    else if (kAudioCodec == kOpus)
        sdp.add("a=rtpmap:%u opus/48000/2\r\n"
                "a=fmtp:%u minptime=20;useinbandfec=0;stereo=0;sprop-stereo=0\r\n",
            type, type);
    else
        sdp.add("a=rtpmap:%u PCMA/8000\r\n", type);
    sdp.add("a=msid:newmota %s\r\na=candidate:1 1 udp 2130706431 %s %u typ host\r\n"
            "a=end-of-candidates\r\na=ssrc:%u cname:newmota-%s\r\na=ssrc:%u msid:newmota %s\r\n",
        kind, ip, unsigned(kPort), ssrc, kind, ssrc, kind);
}

/** @brief Answers a section this side does not take (RFC 8829 §5.3.1). */
void reject_section(Text& sdp, const std::string_view section) {
    std::string_view media, port, rest;
    (void)media_line(section, media, port, rest);
    sdp.add("%.*s 0 %.*s\r\nc=IN IP4 0.0.0.0\r\na=inactive\r\n", int(media.size()), media.data(),
        int(rest.size()), rest.data());
    add_mid(sdp, mid_of(section));
}

/**
 * @brief This device's SDP: the answer to @p offer, with its sections in their order, or an offer
 * of both tracks when that is empty.
 * @return Its length, or 0 when it does not fit.
 */
std::size_t describe(const std::string_view offer, const Remote& remote,
    const std::uint32_t local_ip, char* out, const std::size_t capacity) {
    in_addr address{};
    address.s_addr = local_ip;
    if (local_ip == 0U && netif_default != nullptr)
        address.s_addr = ip4_addr_get_u32(netif_ip4_addr(netif_default));
    char ip[16];
    (void)inet_ntoa_r(address, ip, sizeof(ip));
    Text sdp{out, capacity, 0};
    sdp.add(
        "v=0\r\no=- %u 2 IN IP4 %s\r\ns=-\r\nt=0 0\r\na=ice-lite\r\na=fingerprint:sha-256 %s\r\n"
        "a=msid-semantic: WMS newmota\r\n",
        unsigned(current.load()), ip, rtc->identity.fingerprint);
    if (offer.empty()) {
        sdp.add("a=group:BUNDLE 0 1\r\n");
        add_track(sdp, rtc->video, "0", "actpass", ip);
        add_track(sdp, rtc->audio, "1", "actpass", ip);
        return sdp.size < capacity ? sdp.size : 0U;
    }
    // Those of the offered group that this side takes, in the offer's order (RFC 9143 §7.3).
    const auto video = remote.video.section, audio = remote.audio.section;
    bool grouped{};
    for_each_mid(remote.bundle, [&](const std::string_view mid) {
        if (mid != mid_of(video) && mid != mid_of(audio))
            return;
        sdp.add("%s%.*s", grouped ? " " : "a=group:BUNDLE ", int(mid.size()), mid.data());
        grouped = true;
    });
    if (grouped)
        sdp.add("\r\n");
    auto rest = offer;
    (void)cut_section(rest);
    while (!rest.empty()) {
        const auto section = cut_section(rest);
        if (section.data() == video.data())
            add_track(sdp, rtc->video, mid_of(section), "passive", ip);
        else if (section.data() == audio.data())
            add_track(sdp, rtc->audio, mid_of(section), "passive", ip);
        else
            reject_section(sdp, section);
    }
    return sdp.size < capacity ? sdp.size : 0U;
}

/** @brief Starts a session with its number. @return false when the secrets were not drawn. */
bool new_session() {
    std::uint32_t id{};
    if (!reset_session() || crypto_random(&id, sizeof(id)) != CryptoRandomResult::success)
        return false;
    current.store((id >> 1) | 1U); // not 0, and positive in Berry
    return true;
}
} // namespace

bool start() {
    if (running.load())
        return true;
    rtc = static_cast<Session*>(port::allocate(sizeof(Session)));
    mutex_ready = sys_mutex_new(&mutex) == ERR_OK;
    udp = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(kPort);
    const timeval timeout{0, 200000};
    if (!rtc || !mutex_ready || udp < 0 ||
        lwip_setsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        lwip_bind(udp, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        !create_identity(rtc->identity) || !reset_session()) {
        stop();
        return false;
    }
    running.store(true);
    if (!port::start_tasks(receive)) {
        stop();
        return false;
    }
    AddLog(LogLevel::info, "WebRTC: DTLS on UDP %u, fingerprint %s", unsigned(kPort),
        rtc->identity.fingerprint);
    return true;
}

void stop() {
    running.store(false);
    port::join_tasks();
    current.store(0);
    state.store(State::idle);
    consent.store(false);
    if (udp >= 0)
        (void)lwip_close(udp);
    udp = -1;
    if (rtc) {
        std::memset(rtc, 0, sizeof(*rtc)); // drop the key material
        port::release(rtc);
        rtc = nullptr;
    }
    if (mutex_ready)
        sys_mutex_free(&mutex);
    mutex_ready = false;
}

bool active() {
    return running.load();
}

std::size_t answer(const char* offer, const std::size_t offer_size, const std::uint32_t local_ip,
    char* answer, const std::size_t capacity, std::uint32_t* id) {
    const std::string_view sdp{offer, offer_size};
    Remote remote{};
    if (!running.load() || !read_sdp(sdp, remote))
        return 0;
    const Lock lock;
    if (!new_session())
        return 0;
    apply(remote);
    const std::size_t size = describe(sdp, remote, local_ip, answer, capacity);
    if (size == 0U) {
        current.store(0);
        return 0;
    }
    if (id)
        *id = current.load();
    state.store(State::answered);
    return size;
}

std::size_t offer(
    const std::uint32_t local_ip, char* offer, const std::size_t capacity, std::uint32_t& id) {
    if (!running.load())
        return 0;
    const Lock lock;
    if (!new_session())
        return 0;
    const std::size_t size = describe({}, {}, local_ip, offer, capacity);
    if (size == 0U) {
        current.store(0);
        return 0;
    }
    id = current.load();
    state.store(State::offer);
    return size;
}

bool accept_answer(const char* answer, const std::size_t answer_size) {
    const std::string_view sdp{answer, answer_size};
    Remote remote{};
    if (!running.load() || !read_sdp(sdp, remote))
        return false;
    // This side only runs the DTLS server, so the viewer must take the client role.
    const auto setup = value_of(sdp, "\na=setup:");
    if (!setup.empty() && setup != "active")
        return false;
    const Lock lock;
    if (state.load() != State::offer)
        return false;
    apply(remote);
    state.store(State::answered);
    return true;
}

std::uint32_t session() {
    return current.load();
}

void end_session(const std::uint32_t id) {
    if (!running.load() || id == 0U)
        return;
    const Lock lock;
    if (current.load() == id)
        (void)reset_session();
}

bool streaming() {
    if (state.load() != State::streaming || !consent.load())
        return false;
    const auto last = last_stun.load(); // before the clock, so the age is never negative
    if (monotonic_milliseconds() - last < kConsentMilliseconds) // also right when the time wraps
        return true;
    consent.store(false); // else the age would be small again one wrap later
    return false;
}

bool streaming_audio() {
    return with_audio.load() && streaming();
}

void send_video(const camera_h264::Encoded& frame, const std::uint32_t rtp_time) {
    if (!streaming())
        return;
    {
        const Lock lock;
        // A fresh peer can decode from an IDR only.
        if (state.load() != State::streaming || !rtc->video.active ||
            (rtc->waiting_for_idr && !frame.key))
            return;
        rtc->waiting_for_idr = false;
        rtc->video.timestamp = rtc->video.start + rtp_time;
    }
    bool sent = true;
    const auto* const end = frame.data + frame.size;
    // Keyframes start with their SPS and PPS. A lost packet costs the whole picture, so its rest
    // stays here; the viewer sees the gap in the sequence and asks for a keyframe.
    camera_h264::for_each_nal(
        frame.data, frame.size, [&](const std::uint8_t* nal, const std::size_t size) {
            const auto trimmed = camera_h264::trimmed_size(nal, size);
            sent = sent && trimmed != 0U && send_nal(nal, trimmed, nal + size == end);
        });
    send_report(rtc->video);
}

AudioCodec audio_codec() {
#if USE_AUDIO_OPUS
    return {kOpusType, 960}; // 48 kHz RTP clock
#else
    return {8, 160}; // G.711 A-law at 8 kHz
#endif
}

bool send_audio(const std::uint8_t* payload, const std::size_t size) {
    if (!streaming_audio())
        return false;
    auto& track = rtc->audio;
    (void)send_srtp(track, nullptr, 0, payload, size, false, 0U);
    {
        const Lock lock;
        track.timestamp += audio_codec().samples_per_packet;
    }
    send_report(track);
    return true;
}

} // namespace newmota::platform::camera_webrtc
