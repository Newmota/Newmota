/*
  web_filesystem_path.h - path checks and rename of the web file browser

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file web_filesystem_path.h
 * @brief The browser's filesystem path rules, inline so that the host tests check the same code
 * the web service runs.
 */
#pragma once

#include "core/storage/filesystem.h"
#include "support/text.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace newmota::web {

inline constexpr std::size_t kFilesystemPathCapacity = 192U;

/** @brief Accepts only canonical absolute paths within the shared FS bound. */
[[nodiscard]] inline bool canonical_filesystem_path(const std::string_view path) {
    if (path.empty() || path.size() >= kFilesystemPathCapacity || path.front() != '/' ||
        path.find('\0') != std::string_view::npos || (path.size() > 1U && path.back() == '/')) {
        return false;
    }
    if (path == "/")
        return true;

    std::size_t component_start = 1U;
    for (std::size_t index = 1U; index <= path.size(); ++index) {
        if (index != path.size() && path[index] != '/') {
            const auto character = static_cast<unsigned char>(path[index]);
            if (character < 0x20U || character == 0x7fU)
                return false;
            continue;
        }
        const auto component = path.substr(component_start, index - component_start);
        if (component.empty() || component == "." || component == "..") {
            return false;
        }
        component_start = index + 1U;
    }
    return true;
}

/** @brief Accepts a canonical path the browser may read or change: not a volume root and
 * nothing in a volume's `/.newmota`.
 */
[[nodiscard]] inline bool mutable_filesystem_path(std::string_view path) {
    if (filesystem::volume(path) == filesystem::Volume::sd)
        path = path.substr(3); // The card root and its staging area are protected too.
    return canonical_filesystem_path(path) && path != "/" && path != "/.newmota" &&
           path.substr(0, 10) != "/.newmota/";
}

/** @brief Whether @p path is a stored record that a backup includes. Keys and temporary files lie
 * deeper or have an extension; the boot counts and a pending update only belong to the device.
 */
[[nodiscard]] inline bool record_path(const std::string_view path) {
    const auto end = path.find_first_of("/.", 10U);
    return path.substr(0U, 10U) == "/.newmota/" && path != "/.newmota/boot" &&
           path != "/.newmota/quick" && path != "/.newmota/update" &&
           (end == std::string_view::npos || (path[end] == '.' && end + 2U == path.size()));
}

/** @brief Reports whether @p destination lies below the directory @p source; with
 * @p ignore_case, as on the FAT card, the prefix is compared without regard to ASCII case.
 */
[[nodiscard]] inline bool inside_directory(
    const std::string_view source, const std::string_view destination, const bool ignore_case) {
    if (destination.size() <= source.size() || destination[source.size()] != '/')
        return false;
    const auto prefix = destination.substr(0, source.size());
    return ignore_case ? support::ascii_iequals(prefix, source) : prefix == source;
}

enum class FilesystemRenameResult : std::uint8_t {
    renamed,
    invalid_path, ///< Not mutable, the same path, another volume, or a directory into itself.
    not_found,    ///< The source does not exist.
    exists,       ///< The destination exists; the browser never replaces by renaming.
    unavailable,  ///< The volume is not mounted.
    failed,       ///< The filesystem refused, for example a missing destination directory.
};

/**
 * @brief Renames or moves one file or directory within one volume for the file browser.
 *
 * Unlike `filesystem::rename()`, an existing destination is refused rather than replaced. A
 * case-only rename on the FAT card is allowed, because FAT finds the source under the new name.
 */
[[nodiscard]] inline FilesystemRenameResult rename_filesystem_entry(
    const std::string_view source, const std::string_view destination) {
    const bool on_card = filesystem::volume(source) == filesystem::Volume::sd;
    if (!mutable_filesystem_path(source) || !mutable_filesystem_path(destination) ||
        source == destination || inside_directory(source, destination, on_card) ||
        filesystem::volume(source) != filesystem::volume(destination)) {
        return FilesystemRenameResult::invalid_path;
    }
    filesystem::EntryType type{};
    std::uint32_t size{};
    switch (filesystem::stat(source, type, size)) {
    case filesystem::ReadResult::succeeded:
        break;
    case filesystem::ReadResult::unavailable:
        return FilesystemRenameResult::unavailable;
    case filesystem::ReadResult::not_found:
        return FilesystemRenameResult::not_found;
    case filesystem::ReadResult::invalid_path:
    case filesystem::ReadResult::too_large:
    case filesystem::ReadResult::failed:
        return FilesystemRenameResult::failed;
    }
    const bool case_only = on_card && support::ascii_iequals(source, destination);
    if (!case_only) {
        const auto target = filesystem::stat(destination, type, size);
        if (target == filesystem::ReadResult::succeeded)
            return FilesystemRenameResult::exists;
        if (target != filesystem::ReadResult::not_found) {
            return target == filesystem::ReadResult::unavailable
                       ? FilesystemRenameResult::unavailable
                       : FilesystemRenameResult::failed;
        }
    }
    return filesystem::rename(source, destination) == filesystem::MutationResult::succeeded
               ? FilesystemRenameResult::renamed
               : FilesystemRenameResult::failed;
}

} // namespace newmota::web
