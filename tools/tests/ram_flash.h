/*
  ram_flash.h - a flash in memory for host tests of the real file system

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file ram_flash.h
 * @brief A formatted flash image behind the real LittleFS code, with a power cut at any access.
 */
#pragma once

#include "lfs.h"
#include "newmota/platform/block_device.h"

#include <array>
#include <cstdint>
#include <cstring>

namespace {

constexpr std::uint32_t kBlockSize = 4096U;
constexpr std::uint32_t kBlockCount = 64U;
constexpr std::uint32_t kPageSize = 128U;

std::array<std::uint8_t, kBlockSize * kBlockCount> flash{};
/** @brief How many flash accesses that change it still work, or -1 without a power cut. */
int power_budget = -1;

/** @brief Counts one flash change; false after the power cut. */
bool powered() {
    if (power_budget == 0)
        return false;
    if (power_budget > 0)
        --power_budget;
    return true;
}

bool flash_read(
    const void*, const std::uint32_t offset, void* const buffer, const std::size_t size) {
    std::memcpy(buffer, flash.data() + offset, size);
    return true;
}

bool flash_program(
    const void*, const std::uint32_t offset, const void* const buffer, const std::size_t size) {
    if (!powered())
        return false;
    std::memcpy(flash.data() + offset, buffer, size);
    return true;
}

bool flash_erase(const void*, const std::uint32_t offset, const std::size_t size) {
    if (!powered())
        return false;
    std::memset(flash.data() + offset, 0xFF, size);
    return true;
}

bool flash_sync(const void*) {
    return true;
}

/** @brief Formats the flash image as the factory image tool does before the first mount. */
bool format_flash() {
    static std::array<std::uint8_t, 512U> read_buffer{}, program_buffer{};
    static std::array<std::uint8_t, 128U> lookahead_buffer{};
    lfs_config config{};
    config.read = [](const lfs_config*, const lfs_block_t block, const lfs_off_t offset,
                      void* const buffer, const lfs_size_t size) {
        return flash_read(nullptr, block * kBlockSize + offset, buffer, size) ? 0 : LFS_ERR_IO;
    };
    config.prog = [](const lfs_config*, const lfs_block_t block, const lfs_off_t offset,
                      const void* const buffer, const lfs_size_t size) {
        return flash_program(nullptr, block * kBlockSize + offset, buffer, size) ? 0 : LFS_ERR_IO;
    };
    config.erase = [](const lfs_config*, const lfs_block_t block) {
        return flash_erase(nullptr, block * kBlockSize, kBlockSize) ? 0 : LFS_ERR_IO;
    };
    config.sync = [](const lfs_config*) { return 0; };
    config.read_size = kPageSize;
    config.prog_size = kPageSize;
    config.block_size = kBlockSize;
    config.block_count = kBlockCount;
    config.block_cycles = 512;
    config.cache_size = 512U;
    config.lookahead_size = 128U;
    config.read_buffer = read_buffer.data();
    config.prog_buffer = program_buffer.data();
    config.lookahead_buffer = lookahead_buffer.data();
    config.disk_version = 0x00020000U;
    flash.fill(0xFF);
    lfs_t native{};
    return lfs_format(&native, &config) == LFS_ERR_OK;
}

} // namespace

namespace newmota::platform {
bool open_filesystem_block_device(BlockDevice& device) {
    device = BlockDevice{flash.data(), static_cast<std::uint32_t>(flash.size()), kPageSize,
        kPageSize, kBlockSize, flash_read, flash_program, flash_erase, flash_sync};
    return true;
}
} // namespace newmota::platform
