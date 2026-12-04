/*
  web_tls_identity.cpp - HTTPS identity created with BearSSL (ESP, Beken, Bouffalo)

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "newmota_features.h"
#include "services/web/web_tls_identity.h"

#include "core/storage/filesystem.h"
#include "newmota/platform/network.h"
#include "newmota/platform/web.h"
#include "newmota/platform/web_tls_identity_der.h"
#include "services/web/web_tls_certificate.h"
#include "support/crc32.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace newmota {
namespace {

constexpr std::string_view kIdentityPath{"/.newmota/web-identity.bin"};
constexpr std::string_view kTemporaryPath{"/.newmota/web-identity.tmp"};
constexpr std::string_view kDirectory{"/.newmota"};
constexpr std::size_t kHeaderSize = 8U;
constexpr std::size_t kChecksumSize = 4U;
constexpr std::uint8_t kIdentityVersion = 2U;

platform::WebTlsIdentity identity{};
bool identity_ready{};

enum class IdentityReadResult : std::uint8_t { succeeded, not_found, corrupt, io_error };

/** @brief Reads a complete chunk, distinguishing truncation from an I/O failure. */
IdentityReadResult read_exact(
    filesystem::FileReader& reader, void* destination, const std::size_t size) {
    auto* output = static_cast<std::uint8_t*>(destination);
    std::size_t offset = 0U;
    while (offset < size) {
        std::size_t count = 0U;
        if (filesystem::read(reader, output + offset, size - offset, count) !=
            filesystem::ReadResult::succeeded)
            return IdentityReadResult::io_error;
        if (count == 0U)
            return IdentityReadResult::corrupt;
        offset += count;
    }
    return IdentityReadResult::succeeded;
}

/** @brief Encodes a 16-bit integer in the identity record's stable byte order. */
void write_u16(std::uint8_t* output, const std::uint16_t value) {
    output[0] = static_cast<std::uint8_t>(value);
    output[1] = static_cast<std::uint8_t>(value >> 8U);
}

/** @brief Decodes a 16-bit integer from the identity record. */
std::uint16_t read_u16(const std::uint8_t* input) {
    return static_cast<std::uint16_t>(input[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(input[1]) << 8U);
}

/** @brief Encodes a 32-bit integer in the identity record's stable byte order. */
void write_u32(std::uint8_t* output, const std::uint32_t value) {
    for (std::size_t index = 0U; index < 4U; ++index)
        output[index] = static_cast<std::uint8_t>(value >> (index * 8U));
}

/** @brief Decodes a 32-bit integer from the identity record. */
std::uint32_t read_u32(const std::uint8_t* input) {
    std::uint32_t value = 0U;
    for (std::size_t index = 0U; index < 4U; ++index)
        value |= static_cast<std::uint32_t>(input[index]) << (index * 8U);
    return value;
}

/** @brief Overwrites secrets in a way the compiler keeps. */
void clear(void* const data, const std::size_t size) {
    auto* const bytes = static_cast<volatile std::uint8_t*>(data);
    for (std::size_t index = 0U; index < size; ++index)
        bytes[index] = 0U;
}

/** @brief Checksum of a record's header, certificate and private key. */
std::uint32_t record_checksum(
    const std::array<std::uint8_t, kHeaderSize>& header, const platform::WebTlsIdentity& source) {
    auto crc = support::crc32_update(support::kCrc32InitialState, header.data(), header.size());
    crc = support::crc32_update(crc, source.certificate.data(), source.certificate_size);
    crc = support::crc32_update(crc, source.private_key.data(), source.private_key.size());
    return support::crc32_finalize(crc);
}

/** @brief Reads the record's fields; the caller owns the file. */
IdentityReadResult read_record(
    filesystem::FileReader& reader, platform::WebTlsIdentity& destination) {
    std::array<std::uint8_t, kHeaderSize> header{};
    auto result = read_exact(reader, header.data(), header.size());
    if (result != IdentityReadResult::succeeded)
        return result;
    destination.certificate_size = read_u16(header.data() + 6U);
    if (std::memcmp(header.data(), "NMTH", 4U) != 0 || header[4] != kIdentityVersion ||
        header[5] != 0U || destination.certificate_size == 0U ||
        destination.certificate_size > destination.certificate.size())
        return IdentityReadResult::corrupt;
    std::array<std::uint8_t, kChecksumSize> checksum{};
    result = read_exact(reader, destination.certificate.data(), destination.certificate_size);
    if (result == IdentityReadResult::succeeded)
        result = read_exact(reader, destination.private_key.data(), destination.private_key.size());
    if (result == IdentityReadResult::succeeded)
        result = read_exact(reader, checksum.data(), checksum.size());
    if (result != IdentityReadResult::succeeded)
        return result;
    std::uint8_t trailing = 0U;
    std::size_t trailing_size = 0U;
    if (filesystem::read(reader, &trailing, sizeof(trailing), trailing_size) !=
        filesystem::ReadResult::succeeded)
        return IdentityReadResult::io_error;
    return trailing_size == 0U && record_checksum(header, destination) == read_u32(checksum.data())
               ? IdentityReadResult::succeeded
               : IdentityReadResult::corrupt;
}

/** @brief Loads and verifies the atomic persistent identity record. */
IdentityReadResult load_identity(platform::WebTlsIdentity& destination) {
    filesystem::FileReader reader{};
    const auto open = filesystem::open_reader(kIdentityPath, reader);
    if (open != filesystem::ReadResult::succeeded)
        return open == filesystem::ReadResult::not_found ? IdentityReadResult::not_found
                                                         : IdentityReadResult::io_error;
    const auto result = read_record(reader, destination);
    return filesystem::close(reader) ? result : IdentityReadResult::io_error;
}

/** @brief Writes the identity into a staged record and atomically renames it. */
bool persist_identity(const platform::WebTlsIdentity& source) {
    if (filesystem::ensure_directory(kDirectory) != filesystem::MutationResult::succeeded)
        return false;
    std::array<std::uint8_t, kHeaderSize> header{'N', 'M', 'T', 'H', kIdentityVersion, 0U, 0U, 0U};
    write_u16(header.data() + 6U, static_cast<std::uint16_t>(source.certificate_size));
    std::array<std::uint8_t, kChecksumSize> checksum{};
    write_u32(checksum.data(), record_checksum(header, source));

    filesystem::FileWriter writer{};
    if (filesystem::open_writer(kTemporaryPath, writer) != filesystem::MutationResult::succeeded)
        return false;
    const auto put = [&writer](const std::uint8_t* const data, const std::size_t size) {
        return filesystem::write(writer, data, size) == filesystem::MutationResult::succeeded;
    };
    bool written = put(header.data(), header.size()) &&
                   put(source.certificate.data(), source.certificate_size) &&
                   put(source.private_key.data(), source.private_key.size()) &&
                   put(checksum.data(), checksum.size());
    written = filesystem::close(writer) && written;
    return written && filesystem::rename(kTemporaryPath, kIdentityPath) ==
                          filesystem::MutationResult::succeeded;
}

/** @brief Creates an identity for the device's current names. */
bool generate_identity(platform::WebTlsIdentity& destination) {
    const auto station = platform::network_info();
    const auto access_point = platform::access_point_info();
    WebTlsNames names{station.hostname, station.address, access_point.address};
    if (names.hostname.empty())
        names.hostname = access_point.hostname;
    if (names.hostname.empty())
        names.hostname = "newmota";
    std::array<std::uint8_t, kWebTlsSeedSize> seed{};
    const bool created = platform::web_random(seed.data(), seed.size()) &&
                         create_web_tls_identity(seed.data(), names, destination);
    clear(seed.data(), seed.size());
    return created;
}

} // namespace

/** @brief Loads or atomically creates the persistent HTTPS identity. */
bool prepare_web_tls_identity() {
    if (identity_ready)
        return true;
    const auto loaded = load_identity(identity);
    identity_ready = loaded == IdentityReadResult::succeeded;
    if (loaded == IdentityReadResult::not_found || loaded == IdentityReadResult::corrupt)
        identity_ready = generate_identity(identity) && persist_identity(identity);
    if (!identity_ready)
        clear(&identity, sizeof(identity));
    return identity_ready;
}

/** @brief Returns the device identity after successful preparation. */
const platform::WebTlsIdentity& web_tls_identity() {
    return identity;
}

} // namespace newmota
