/*
  restore.cpp - records of a backup that wait for the next start

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file restore.cpp
 * @brief Moves the records of an uploaded backup into place before the settings load.
 */

#include "core/storage/restore.h"

#include "core/storage/filesystem.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace newmota {

RestoreState move_restored_records() {
    filesystem::EntryType type{};
    std::uint32_t size{};
    const auto waiting = filesystem::stat(kRestorePath, type, size);
    if (waiting != filesystem::ReadResult::succeeded)
        return waiting == filesystem::ReadResult::failed ? RestoreState::failed
                                                         : RestoreState::none;
    // LittleFS completes a rename that a power cut interrupted before its next change; until then
    // it can hide the next file of the folder. Any change will do, also one without effect.
    (void)filesystem::remove_if_exists("/.restore.tmp");
    if (filesystem::ensure_directory("/.newmota") != filesystem::MutationResult::succeeded)
        return RestoreState::failed;
    for (;;) {
        // Two folder names of the same length; a file name that does not fit is not found.
        std::array<char, 64> from{"/.restore/"}, to{"/.newmota/"};
        const auto first = [](void* const context, const filesystem::DirectoryEntry& entry) {
            auto& path = *static_cast<std::array<char, 64>*>(context);
            (void)entry.name.copy(path.data() + sizeof(kRestorePath), 48U);
            return false;
        };
        const auto listed = filesystem::list(kRestorePath, first, &from);
        if (listed == filesystem::DirectoryResult::listed)
            return RestoreState::moved;
        std::copy(
            from.begin() + sizeof(kRestorePath), from.end(), to.begin() + sizeof(kRestorePath));
        // Berry's _persist.json is the only one that belongs in the root.
        const auto* const target =
            from[sizeof(kRestorePath)] == '_' ? to.data() + sizeof(kRestorePath) : to.data();
        if (listed != filesystem::DirectoryResult::output_stopped ||
            filesystem::rename(from.data(), target) != filesystem::MutationResult::succeeded)
            return RestoreState::failed;
    }
}

} // namespace newmota
