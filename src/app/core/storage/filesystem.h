/*
  filesystem.h - portable filesystem interface for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace newmota::platform {
struct SdCardConfig;
} // namespace newmota::platform

namespace newmota::filesystem {

enum class MountResult : std::uint8_t {
    mounted,
    already_mounted,
    unavailable,
    invalid_device,
    mount_failed,
    grow_failed,
    invalid_pins,  /**< SD card pins cannot be routed or are owned elsewhere. */
    no_card,       /**< No SD card answered. */
    no_filesystem, /**< The SD card holds no FAT volume. */
};

/**
 * @brief A mounted volume. With `USE_SDCARD`, `/sd` and every path below it belong to the
 * SD card; all other paths belong to the LittleFS flash volume.
 */
enum class Volume : std::uint8_t {
    flash,
    sd,
};

struct SpaceInfo final {
    std::uint64_t total_bytes;
    std::uint64_t used_bytes;
};

enum class EntryType : std::uint8_t {
    file,
    directory,
};

struct DirectoryEntry final {
    std::string_view name;
    std::uint32_t size_bytes;
    EntryType type;
};

enum class DirectoryResult : std::uint8_t {
    listed,
    unavailable,
    invalid_path,
    open_failed,
    read_failed,
    output_stopped,
};

enum class MutationResult : std::uint8_t {
    succeeded,
    unavailable,
    invalid_path,
    failed, /**< Native or allocation failure; last_error() tells which (LFS_ERR_NOMEM). */
};

enum class ReadResult : std::uint8_t {
    succeeded,
    unavailable,
    invalid_path,
    not_found,
    too_large,
    failed, /**< Native or allocation failure; last_error() tells which (LFS_ERR_NOMEM). */
};

/** @brief Opaque state for one sequential filesystem reader. */
struct FileReader final {
    void* native{};
};

/** @brief Opaque state for a bounded sequential writer. */
struct FileWriter final {
    void* native{};
};

/** @brief How open_file() opens a file, as C's `fopen` modes "w", "a", "r+", "w+" and "a+". */
enum class WriteMode : std::uint8_t {
    truncate,        /**< "w": created or emptied; write only. */
    append,          /**< "a": created when missing; every write goes to the end; write only. */
    update,          /**< "r+": must exist; read and write from the start. */
    truncate_update, /**< "w+": as truncate, also readable. */
    append_update,   /**< "a+": as append, also readable. */
};

/** @brief Opens a file for replacement with bounded sequential writes; open_file() with
 * WriteMode::truncate. */
[[nodiscard]] MutationResult open_writer(std::string_view path, FileWriter& writer);
/**
 * @brief Opens a file for writing in @p mode. The readable modes also take read(), and every
 * mode seek(), tell() and file_size(), through `FileReader{writer.native}`; close() of either
 * kind closes the handle. @p exclusive is C's "x", as ESP-IDF's file layers apply it: the open
 * fails on an existing file; on the SD card it is ignored with WriteMode::update.
 * @return The open outcome; failed also when WriteMode::update finds no file.
 */
[[nodiscard]] MutationResult open_file(
    std::string_view path, WriteMode mode, bool exclusive, FileWriter& writer);
/** @brief Commits what a writer has written so far without closing it; unavailable after the
 * volume unmounted, failed on flash after a failed write. */
[[nodiscard]] MutationResult flush(FileWriter& writer);
/** @brief Writes all supplied bytes or reports the native write failure. */
[[nodiscard]] MutationResult write(FileWriter& writer, const void* data, std::size_t size);
/**
 * @brief Synchronizes, closes, and releases a writer even after failure.
 *
 * After a failed write, a flash file keeps its last committed content and this returns false.
 * FAT writes in place: a file on the card keeps what was written.
 */
[[nodiscard]] bool close(FileWriter& writer);
/** @brief Positions a live reader at the supplied absolute byte offset. */
[[nodiscard]] ReadResult seek(FileReader& reader, std::uint32_t offset);
/** @brief Reports the absolute byte offset of a live reader. */
[[nodiscard]] ReadResult tell(FileReader& reader, std::uint32_t& offset);
/** @brief Reports the size in bytes of the file behind a live reader. */
[[nodiscard]] ReadResult file_size(FileReader& reader, std::uint32_t& size);
/** @brief Reports entry type and file size without reading contents. */
[[nodiscard]] ReadResult stat(std::string_view path, EntryType& type, std::uint32_t& size);
/**
 * @brief Reports when a file was last written, as Unix seconds of local time.
 *
 * @p seconds is 0 for a folder and for a file written while the time was unknown.
 */
[[nodiscard]] ReadResult last_modified(std::string_view path, std::uint32_t& seconds);

/**
 * @brief Reports the flash block that holds the end of the file behind a live reader.
 *
 * LittleFS writes changed content into new blocks and links them from the end, so a file with the
 * same size and the same block has not changed. All files that LittleFS keeps in their folder's
 * block report the same number. Unavailable for a file on the SD card.
 */
[[nodiscard]] ReadResult last_block(FileReader& reader, std::uint32_t& block);

using DirectoryVisitor = bool (*)(void* context, const DirectoryEntry& entry);

/** @brief Returns the volume that owns @p path. */
[[nodiscard]] Volume volume(std::string_view path);

/**
 * @brief Mounts the configured filesystem without formatting it.
 * @return The mount outcome.
 */
[[nodiscard]] MountResult mount();
/**
 * @brief Commits open writers, then unmounts the filesystem when it is mounted.
 */
void unmount();
/**
 * @brief Commits every open flash writer without closing it, as before a restart; unmount_sd()
 * does so for the card.
 */
void sync_flash_writers();
/**
 * @brief Reports whether @p target is mounted.
 */
[[nodiscard]] bool is_mounted(Volume target = Volume::flash);
/**
 * @brief Opens the SD card and mounts its FAT volume at `/sd` without formatting it.
 * @return The mount outcome; unavailable in builds without `USE_SDCARD`.
 */
[[nodiscard]] MountResult mount_sd(const platform::SdCardConfig& config);
/**
 * @brief Synchronizes open writers, unmounts the SD card volume, then releases the card.
 */
void unmount_sd();
/** @brief Returns local wall-clock Unix seconds, or 0 while the time is unknown. */
using LocalClock = std::uint32_t (*)(void* context);
/** @brief Supplies the time stamped on written files; without it they carry no date. */
void set_clock(LocalClock clock, void* context);
/** @brief Returns the time for a file written now; 0 while it is unknown. */
[[nodiscard]] std::uint32_t local_time();
/**
 * @brief Reads the flash volume's total capacity from its mounted block geometry.
 * @return true when mounted and @p total_bytes is populated; false when
 * unmounted, leaving @p total_bytes unchanged.
 */
[[nodiscard]] bool total_capacity(std::uint32_t& total_bytes);
/**
 * @brief Reads total and used capacity of @p target.
 * @return true when @p info was populated.
 */
[[nodiscard]] bool space(SpaceInfo& info, Volume target = Volume::flash);
/**
 * @brief Visits each direct child of @p path.
 *
 * Listing `/` also visits the `sd` directory while the SD card is mounted.
 * @return The directory traversal outcome.
 */
[[nodiscard]] DirectoryResult list(std::string_view path, DirectoryVisitor visitor, void* context);
/**
 * @brief Reads a complete file into caller-owned bounded storage.
 *
 * Of a file that is too large, the buffer gets the first bytes; not from the SD card.
 * @return The read outcome and sets @p size on success.
 */
[[nodiscard]] ReadResult read_file(
    std::string_view path, void* data, std::size_t capacity, std::size_t& size);
/**
 * @brief Opens one file for bounded sequential reads.
 * @return The open outcome; @p reader owns a native handle on success.
 */
[[nodiscard]] ReadResult open_reader(std::string_view path, FileReader& reader);
/**
 * @brief Reads up to @p capacity bytes and reports zero bytes at end of file.
 * @return succeeded for data or end-of-file, otherwise the read failure.
 */
[[nodiscard]] ReadResult read(
    FileReader& reader, void* data, std::size_t capacity, std::size_t& size);
/**
 * @brief Closes a sequential reader and clears its opaque handle.
 * @return true when the handle was valid and closed successfully.
 */
[[nodiscard]] bool close(FileReader& reader);
/**
 * @brief Replaces a file with the supplied bytes.
 * @return The mutation outcome.
 */
[[nodiscard]] MutationResult write_file(std::string_view path, const void* data, std::size_t size);
/**
 * @brief Creates a directory or accepts an existing directory.
 * @return The mutation outcome.
 */
[[nodiscard]] MutationResult ensure_directory(std::string_view path);
/**
 * @brief Removes the file or empty directory at @p path.
 * @return The mutation outcome.
 */
[[nodiscard]] MutationResult remove(std::string_view path);
/**
 * @brief Removes @p path while treating a missing path as success.
 * @return The mutation outcome.
 */
[[nodiscard]] MutationResult remove_if_exists(std::string_view path);
/**
 * @brief Renames or moves one entry within one volume, replacing a destination file.
 *
 * LittleFS replaces atomically; FAT removes the destination file first.
 * @return The mutation outcome; invalid_path when the paths are on different volumes or
 * @p destination lies below the directory @p source.
 */
[[nodiscard]] MutationResult rename(std::string_view source, std::string_view destination);
/**
 * @brief Returns the most recent native error code of the volume used last.
 *
 * LittleFS errors are negative `LFS_ERR_*`; FAT errors are positive `FRESULT` values.
 */
[[nodiscard]] int last_error();

} // namespace newmota::filesystem
