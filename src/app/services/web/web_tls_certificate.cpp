/*
  web_tls_certificate.cpp - P-256 key and self-signed server certificate on BearSSL

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "services/web/web_tls_certificate.h"

#include "bearssl.h"
#include "support/der_writer.h"

#include <array>
#include <cstring>

namespace newmota {
namespace {

using support::DerWriter;

constexpr std::size_t kScalarSize = 32;
constexpr std::size_t kPointSize = 65;
constexpr std::size_t kSerialSize = 8;
constexpr std::size_t kMaxSignature = 72;
constexpr std::size_t kMaxTbs = 512;
constexpr std::size_t kMaxHostname = 63;
constexpr std::string_view kLocalSuffix{".local"};

constexpr std::uint8_t kBoolean = 0x01;
constexpr std::uint8_t kInteger = 0x02;
constexpr std::uint8_t kBitString = 0x03;
constexpr std::uint8_t kOctetString = 0x04;
constexpr std::uint8_t kOid = 0x06;
constexpr std::uint8_t kUtf8String = 0x0C;
constexpr std::uint8_t kUtcTime = 0x17;
constexpr std::uint8_t kSequence = 0x30;
constexpr std::uint8_t kSet = 0x31;
constexpr std::uint8_t kDnsName = 0x82;
constexpr std::uint8_t kIpAddress = 0x87;
constexpr std::uint8_t kContext0 = 0xA0;
constexpr std::uint8_t kContext1 = 0xA1;
constexpr std::uint8_t kContext3 = 0xA3;

constexpr std::uint8_t kOidEcdsaSha256[] = {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x02};
constexpr std::uint8_t kOidEcPublicKey[] = {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01};
constexpr std::uint8_t kOidPrime256v1[] = {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07};
constexpr std::uint8_t kOidCommonName[] = {0x55, 0x04, 0x03};
constexpr std::uint8_t kOidOrganization[] = {0x55, 0x04, 0x0A};
constexpr std::uint8_t kOidKeyUsage[] = {0x55, 0x1D, 0x0F};
constexpr std::uint8_t kOidSubjectAltName[] = {0x55, 0x1D, 0x11};
constexpr std::uint8_t kOidBasicConstraints[] = {0x55, 0x1D, 0x13};

void text(DerWriter& der, const std::uint8_t tag, const std::string_view value) {
    der.element(tag, reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
}

template <std::size_t Size> void oid(DerWriter& der, const std::uint8_t (&value)[Size]) {
    der.element(kOid, value, Size);
}

/** @brief Writes a BIT STRING without unused bits. */
void bit_string(DerWriter& der, const std::uint8_t* const data, const std::size_t size) {
    const auto end = der.mark();
    der.bytes(data, size);
    der.byte(0);
    der.wrap(kBitString, end);
}

void signature_algorithm(DerWriter& der) {
    const auto end = der.mark();
    oid(der, kOidEcdsaSha256);
    der.wrap(kSequence, end);
}

template <std::size_t Size>
void name_attribute(
    DerWriter& der, const std::uint8_t (&type)[Size], const std::string_view value) {
    const auto end = der.mark();
    text(der, kUtf8String, value);
    oid(der, type);
    der.wrap(kSequence, end);
    der.wrap(kSet, end);
}

/** @brief The fixed name of issuer and subject. */
void distinguished_name(DerWriter& der) {
    const auto end = der.mark();
    name_attribute(der, kOidOrganization, "Newmota");
    name_attribute(der, kOidCommonName, "Newmota device");
    der.wrap(kSequence, end);
}

/** @brief Closes an extension whose value was written since end. */
template <std::size_t Size>
void extension(
    DerWriter& der, const std::uint8_t (&type)[Size], const bool critical, const std::size_t end) {
    der.wrap(kOctetString, end);
    if (critical) {
        constexpr std::uint8_t kTrue = 0xFF;
        der.element(kBoolean, &kTrue, 1);
    }
    oid(der, type);
    der.wrap(kSequence, end);
}

bool valid_hostname(const std::string_view name) {
    if (name.empty() || name.size() > kMaxHostname)
        return false;
    for (const char value : name) {
        if (!((value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                (value >= '0' && value <= '9') || value == '-' || value == '.'))
            return false;
    }
    return true;
}

/** @brief Reads a dotted IPv4 address; false for anything else and for 0.0.0.0. */
bool parse_ipv4(const std::string_view address, std::array<std::uint8_t, 4>& octets) {
    std::size_t octet = 0;
    unsigned int value = 0;
    unsigned int digits = 0;
    unsigned int any = 0;
    for (std::size_t index = 0; index <= address.size(); ++index) {
        const char character = index == address.size() ? '.' : address[index];
        if (character == '.') {
            if (digits == 0U || octet >= octets.size() || value > 255U)
                return false;
            octets[octet++] = static_cast<std::uint8_t>(value);
            any |= value;
            value = 0;
            digits = 0;
        } else {
            if (character < '0' || character > '9' || digits == 3U)
                return false;
            value = value * 10U + static_cast<unsigned int>(character - '0');
            ++digits;
        }
    }
    return octet == octets.size() && any != 0U;
}

void ip_address(DerWriter& der, const std::string_view address) {
    std::array<std::uint8_t, 4> octets{};
    if (parse_ipv4(address, octets))
        der.element(kIpAddress, octets.data(), octets.size());
}

/** @brief The hostname, the hostname with .local, and the IPv4 addresses. */
void subject_alt_name(DerWriter& der, const WebTlsNames& names) {
    const auto end = der.mark();
    ip_address(der, names.access_point_address);
    ip_address(der, names.station_address);
    const auto host = names.hostname;
    const bool has_suffix = host.size() >= kLocalSuffix.size() &&
                            host.substr(host.size() - kLocalSuffix.size()) == kLocalSuffix;
    if (!has_suffix) {
        const auto local_end = der.mark();
        der.bytes(reinterpret_cast<const std::uint8_t*>(kLocalSuffix.data()), kLocalSuffix.size());
        der.bytes(reinterpret_cast<const std::uint8_t*>(host.data()), host.size());
        der.wrap(kDnsName, local_end);
    }
    text(der, kDnsName, host);
    der.wrap(kSequence, end);
    extension(der, kOidSubjectAltName, false, end);
}

void extensions(DerWriter& der, const WebTlsNames& names) {
    const auto end = der.mark();
    subject_alt_name(der, names);

    const auto usage_end = der.mark();
    constexpr std::uint8_t kDigitalSignature[] = {7, 0x80}; // Seven unused bits, then bit 0.
    der.element(kBitString, kDigitalSignature, sizeof(kDigitalSignature));
    extension(der, kOidKeyUsage, true, usage_end);

    const auto constraints_end = der.mark();
    der.wrap(kSequence, constraints_end); // An empty sequence: not a CA.
    extension(der, kOidBasicConstraints, true, constraints_end);

    der.wrap(kSequence, end);
    der.wrap(kContext3, end);
}

void public_key_info(DerWriter& der, const std::uint8_t* const point) {
    const auto end = der.mark();
    bit_string(der, point, kPointSize);
    const auto algorithm_end = der.mark();
    oid(der, kOidPrime256v1);
    oid(der, kOidEcPublicKey);
    der.wrap(kSequence, algorithm_end);
    der.wrap(kSequence, end);
}

/** @brief The part of the certificate that its signature covers. */
void to_be_signed(DerWriter& der, const std::uint8_t* const serial, const std::uint8_t* const point,
    const WebTlsNames& names) {
    const auto end = der.mark();
    extensions(der, names);
    public_key_info(der, point);
    distinguished_name(der);
    const auto validity_end = der.mark();
    text(der, kUtcTime, "491231235959Z");
    text(der, kUtcTime, "200101000000Z");
    der.wrap(kSequence, validity_end);
    distinguished_name(der);
    signature_algorithm(der);
    der.element(kInteger, serial, kSerialSize);
    const auto version_end = der.mark();
    constexpr std::uint8_t kVersion3 = 2;
    der.element(kInteger, &kVersion3, 1);
    der.wrap(kContext0, version_end);
    der.wrap(kSequence, end);
}

/** @brief Writes the SEC1 ECPrivateKey, which has a fixed size for P-256. */
bool write_private_key(const std::uint8_t* const scalar, const std::uint8_t* const point,
    platform::WebTlsIdentity& identity) {
    DerWriter der{identity.private_key.data(), identity.private_key.size()};
    const auto end = der.mark();
    bit_string(der, point, kPointSize);
    der.wrap(kContext1, end);
    const auto curve_end = der.mark();
    oid(der, kOidPrime256v1);
    der.wrap(kContext0, curve_end);
    der.element(kOctetString, scalar, kScalarSize);
    constexpr std::uint8_t kVersion1 = 1;
    der.element(kInteger, &kVersion1, 1);
    der.wrap(kSequence, end);
    return der.ok() && der.mark() == 0U;
}

/** @brief Signs the certificate and leaves it at the start of the identity's buffer. */
bool write_certificate(const br_ec_private_key& key, const std::uint8_t* const serial,
    const std::uint8_t* const point, const WebTlsNames& names, platform::WebTlsIdentity& identity) {
    std::array<std::uint8_t, kMaxTbs> buffer;
    DerWriter tbs{buffer.data(), buffer.size()};
    to_be_signed(tbs, serial, point, names);
    if (!tbs.ok())
        return false;
    const auto tbs_size = buffer.size() - tbs.mark();

    std::array<std::uint8_t, 32> digest;
    br_sha256_context hash;
    br_sha256_init(&hash);
    br_sha256_update(&hash, tbs.data(), tbs_size);
    br_sha256_out(&hash, digest.data());
    std::array<std::uint8_t, kMaxSignature> signature;
    const auto signature_size = br_ecdsa_i15_sign_asn1(
        &br_ec_p256_m15, &br_sha256_vtable, digest.data(), &key, signature.data());
    if (signature_size == 0U)
        return false;

    auto& output = identity.certificate;
    DerWriter der{output.data(), output.size()};
    const auto end = der.mark();
    bit_string(der, signature.data(), signature_size);
    signature_algorithm(der);
    der.bytes(tbs.data(), tbs_size);
    der.wrap(kSequence, end);
    if (!der.ok())
        return false;
    identity.certificate_size = output.size() - der.mark();
    std::memmove(output.data(), der.data(), identity.certificate_size);
    return true;
}

void clear(void* const data, const std::size_t size) {
    auto* const bytes = static_cast<volatile std::uint8_t*>(data);
    for (std::size_t index = 0; index < size; ++index)
        bytes[index] = 0;
}

} // namespace

bool create_web_tls_identity(
    const std::uint8_t* const seed, const WebTlsNames& names, platform::WebTlsIdentity& identity) {
    if (!valid_hostname(names.hostname))
        return false;
    br_hmac_drbg_context random;
    br_hmac_drbg_init(&random, &br_sha256_vtable, seed, kWebTlsSeedSize);
    // Browsers reject two certificates with the same issuer and serial, so every one gets its own.
    std::array<std::uint8_t, kSerialSize> serial;
    br_hmac_drbg_generate(&random, serial.data(), serial.size());
    serial[0] = static_cast<std::uint8_t>((serial[0] & 0x3FU) | 0x40U); // Positive, minimal DER.

    std::array<std::uint8_t, kScalarSize> scalar;
    std::array<std::uint8_t, kPointSize> point;
    br_ec_private_key key;
    const bool created = br_ec_keygen(&random.vtable, &br_ec_p256_m15, &key, scalar.data(),
                             BR_EC_secp256r1) == scalar.size() &&
                         br_ec_p256_m15.mulgen(point.data(), scalar.data(), scalar.size(),
                             BR_EC_secp256r1) == point.size() &&
                         write_private_key(scalar.data(), point.data(), identity) &&
                         write_certificate(key, serial.data(), point.data(), names, identity);
    clear(&random, sizeof(random));
    clear(scalar.data(), scalar.size());
    return created;
}

} // namespace newmota
