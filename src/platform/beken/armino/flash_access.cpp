/*
  flash_access.cpp - Flash operations of the Armino AP image

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file flash_access.cpp
 * @brief Flash operations for the shared Beken LittleFS adapter, carried out by the CP image.
 *
 * The AP's flash client (ap/middleware/driver/flash/flash_client.c) sends each request to the CP,
 * whose driver serializes both images, lifts the write protection and refuses addresses outside a
 * writable partition. Every call blocks and needs a task context.
 */

#include "flash_access.h"

#include "newmota/platform/beken/update_config.h"

#include <algorithm>
#include <array>
#include <cstring>

extern "C" {
#include <driver/flash.h>
#include <driver/flash_partition.h>
}

namespace newmota::platform::beken {
namespace {

using update_config::kOta;

/** @brief Set and cleared by the update writer in the application task. */
bool ota_staging_reserved{};

/** @brief Compares flash with data in pieces; the SDK does not check what it wrote. */
[[nodiscard]] bool flash_equals(
    const std::uint32_t address, const std::uint8_t* const expected, const std::size_t size) {
    // FLASH_IPC_READ_SIZE of the SDK, one exchange with the CP.
    std::array<std::uint8_t, 512> chunk;
    for (std::size_t position = 0U; position < size;) {
        const auto count = std::min(size - position, chunk.size());
        if (!read_flash(address + static_cast<std::uint32_t>(position), chunk.data(), count)) {
            return false;
        }
        const bool equal =
            expected != nullptr
                ? std::memcmp(chunk.data(), expected + position, count) == 0
                : std::all_of(chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(count),
                      [](const std::uint8_t byte) { return byte == 0xffU; });
        if (!equal) {
            return false;
        }
        position += count;
    }
    return true;
}

[[nodiscard]] bool program(
    const std::uint32_t address, const void* const data, const std::size_t size) {
    const auto* const bytes = static_cast<const std::uint8_t*>(data);
    return bk_flash_write_bytes(address, bytes, static_cast<std::uint32_t>(size)) == BK_OK &&
           flash_equals(address, bytes, size);
}

[[nodiscard]] bool erase(const std::uint32_t address) {
    return bk_flash_erase_sector(address) == BK_OK &&
           flash_equals(address, nullptr, kFlashSectorSize);
}

/** @brief Whether the range lies in the OTA region, which only its lease holder may touch. */
[[nodiscard]] bool in_reserved_ota(const std::uint32_t address, const std::size_t size) {
    return ota_staging_reserved && size != 0U && size <= kOta.size && address >= kOta.offset &&
           address - kOta.offset <= kOta.size - size;
}

[[nodiscard]] bool general_write_allowed(const std::uint32_t address, const std::size_t size) {
    return !ota_staging_reserved || address >= kOta.offset + kOta.size ||
           (address < kOta.offset && size <= kOta.offset - address);
}

} // namespace

bool read_flash(const std::uint32_t address, void* const data, const std::size_t size) {
    return bk_flash_read_bytes(address, static_cast<std::uint8_t*>(data),
               static_cast<std::uint32_t>(size)) == BK_OK;
}

bool program_flash(const std::uint32_t address, const void* const data, const std::size_t size) {
    return general_write_allowed(address, size) && program(address, data, size);
}

bool erase_flash_sector(const std::uint32_t address) {
    return general_write_allowed(address, kFlashSectorSize) && erase(address);
}

bool ota_layout_matches() {
    const auto* const actual = bk_flash_partition_get_info(BK_PARTITION_OTA);
    return actual != nullptr && actual->partition_start_addr == kOta.offset &&
           actual->partition_length == kOta.size;
}

bool begin_ota_staging() {
    if (ota_staging_reserved)
        return false;
    ota_staging_reserved = true;
    return true;
}

bool release_ota_staging() {
    if (!ota_staging_reserved)
        return false;
    ota_staging_reserved = false;
    return true;
}

bool ota_staging_available() {
    return !ota_staging_reserved;
}

bool read_ota_staging(const std::uint32_t address, void* const data, const std::size_t size) {
    return in_reserved_ota(address, size) && read_flash(address, data, size);
}

bool program_ota_staging(
    const std::uint32_t address, const void* const data, const std::size_t size) {
    return in_reserved_ota(address, size) && program(address, data, size);
}

bool erase_ota_staging_sector(const std::uint32_t address) {
    return address % kFlashSectorSize == 0U && in_reserved_ota(address, kFlashSectorSize) &&
           erase(address);
}

} // namespace newmota::platform::beken
