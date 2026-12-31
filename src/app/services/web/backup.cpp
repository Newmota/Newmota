/*
  backup.cpp - records of the device as a tar archive

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file backup.cpp
 * @brief Packs the settings and driver records for `/dl`; the page restores the archive.
 */

#include "services/web/backup.h"

#include "core/storage/filesystem.h"
#include "newmota/platform/platform.h"
#include "services/web/web_filesystem_path.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <new>

namespace newmota::web {
namespace {

constexpr std::size_t kBlock = 512U;

/** @brief Without `data` only the size is counted. */
struct Archive final {
    char* data;
    std::size_t size;
    bool complete;
};

/** @brief Adds one file, whose name in the archive is @p path without its first slash. */
void add_file(Archive& archive, const char* const path, const std::size_t file_size) {
    if (archive.data != nullptr) {
        char* const block = archive.data + archive.size;
        std::snprintf(block, 100U, "%s", path + 1);
        std::snprintf(block + 100, 8U, "0000600");
        std::snprintf(block + 124, 12U, "%011lo", static_cast<unsigned long>(file_size));
        std::snprintf(block + 136, 12U, "%011o", 0U);
        std::memset(block + 148, ' ', 8U);
        block[156] = '0';
        std::memcpy(block + 257, "ustar\00000", 8U);
        unsigned checksum = 0U;
        for (std::size_t index = 0U; index < kBlock; ++index)
            checksum += static_cast<unsigned char>(block[index]);
        std::snprintf(block + 148, 8U, "%06o", checksum);
        std::size_t read = 0U;
        if (file_size != 0U && (filesystem::read_file(path, block + kBlock, file_size, read) !=
                                       filesystem::ReadResult::succeeded ||
                                   read != file_size))
            archive.complete = false;
    }
    archive.size += kBlock + (file_size + kBlock - 1U) / kBlock * kBlock;
}

bool add_record(void* const context, const filesystem::DirectoryEntry& entry) {
    std::array<char, 64> path{"/.newmota/"};
    (void)entry.name.copy(path.data() + 10, path.size() - 11U);
    if (entry.type == filesystem::EntryType::file && record_path(path.data()))
        add_file(*static_cast<Archive*>(context), path.data(), entry.size_bytes);
    return true;
}

/** @brief Adds the file that names the chip, then all records. */
void add_all(Archive& archive) {
    std::array<char, 64> mark{};
    std::snprintf(mark.data(), mark.size(), "/newmota-%s", platform::info().chip());
    add_file(archive, mark.data(), 0U);
    if (filesystem::list("/.newmota", add_record, &archive) != filesystem::DirectoryResult::listed)
        archive.complete = false;
}

} // namespace

std::unique_ptr<char[]> pack_records(std::size_t& size) {
    Archive archive{nullptr, 0U, true};
    add_all(archive);
    size = archive.size + 2U * kBlock; // The end of a tar.
    std::unique_ptr<char[]> data;
    if (archive.complete)
        data.reset(new (std::nothrow) char[size]{});
    archive = {data.get(), 0U, true};
    if (data) {
        add_all(archive);
        if (!archive.complete)
            data.reset();
    }
    return data;
}

} // namespace newmota::web
