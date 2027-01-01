/*
  fake_filesystem.h - shared two-slot in-memory filesystem stub for host tests

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file fake_filesystem.h
 * @brief Minimal two-slot in-memory implementation of newmota::filesystem for persistence tests.
 */
#pragma once

#include "core/storage/filesystem.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace newmota::test_support {

inline constexpr std::size_t kFakeSlotCapacity = 4096U;

/** @brief In-memory file slot with injectable read, write, and remove failures. */
struct FakeSlot final {
    std::array<std::uint8_t, kFakeSlotCapacity> bytes{};
    std::size_t size{};
    bool present{};
    filesystem::ReadResult read_failure{filesystem::ReadResult::succeeded};
    bool write_failure{};
    bool remove_failure{};
    unsigned writes{};
};

/** @brief Shared two-slot filesystem state backing host persistence tests. */
struct FakeFilesystem final {
    std::string_view path_a{};
    std::string_view path_b{};
    std::string_view directory{"/.newmota"};
    std::array<FakeSlot, 2> slots{};
    bool available{true};
    std::array<std::string_view, 4> removal_order{};
    std::size_t removals{};

    /** @brief Resets both slots and configures the two tracked slot paths. */
    void reset(const std::string_view a, const std::string_view b,
        const std::string_view dir = "/.newmota") {
        path_a = a;
        path_b = b;
        directory = dir;
        slots = {};
        available = true;
        removal_order = {};
        removals = 0U;
    }

    /** @brief Returns the slot matching @p path, or nullptr for any other path. */
    [[nodiscard]] FakeSlot* slot_for(const std::string_view path) {
        if (path == path_a)
            return &slots[0];
        if (path == path_b)
            return &slots[1];
        return nullptr;
    }
};

/** @brief Returns the singleton fake filesystem used by the linked host test. */
[[nodiscard]] inline FakeFilesystem& fake_filesystem() {
    static FakeFilesystem instance{};
    return instance;
}

} // namespace newmota::test_support

namespace newmota::filesystem {

bool is_mounted(Volume) {
    return test_support::fake_filesystem().available;
}

MutationResult ensure_directory(const std::string_view path) {
    auto& fs = test_support::fake_filesystem();
    if (!fs.available)
        return MutationResult::unavailable;
    return path == fs.directory ? MutationResult::succeeded : MutationResult::invalid_path;
}

ReadResult stat(const std::string_view path, EntryType& type, std::uint32_t& size) {
    auto& fs = test_support::fake_filesystem();
    const auto* const file = fs.available ? fs.slot_for(path) : nullptr;
    if (file == nullptr || !file->present)
        return ReadResult::not_found;
    type = EntryType::file;
    size = static_cast<std::uint32_t>(file->size);
    return ReadResult::succeeded;
}

ReadResult read_file(
    const std::string_view path, void* const data, const std::size_t capacity, std::size_t& size) {
    size = 0U;
    auto& fs = test_support::fake_filesystem();
    if (!fs.available)
        return ReadResult::unavailable;
    const auto* const file = fs.slot_for(path);
    if (file == nullptr)
        return ReadResult::invalid_path;
    if (file->read_failure != ReadResult::succeeded)
        return file->read_failure;
    if (!file->present)
        return ReadResult::not_found;
    std::memcpy(data, file->bytes.data(), file->size < capacity ? file->size : capacity);
    if (file->size > capacity)
        return ReadResult::too_large;
    size = file->size;
    return ReadResult::succeeded;
}

MutationResult write_file(
    const std::string_view path, const void* const data, const std::size_t size) {
    auto& fs = test_support::fake_filesystem();
    if (!fs.available)
        return MutationResult::unavailable;
    auto* const file = fs.slot_for(path);
    if (file == nullptr || size > file->bytes.size())
        return MutationResult::invalid_path;
    if (file->write_failure)
        return MutationResult::failed;
    std::memcpy(file->bytes.data(), data, size);
    file->size = size;
    file->present = true;
    ++file->writes;
    return MutationResult::succeeded;
}

MutationResult remove_if_exists(const std::string_view path) {
    auto& fs = test_support::fake_filesystem();
    if (!fs.available)
        return MutationResult::unavailable;
    auto* const file = fs.slot_for(path);
    if (file == nullptr)
        return MutationResult::succeeded; // Any other path is missing.
    if (file->remove_failure)
        return MutationResult::failed;
    if (fs.removals < fs.removal_order.size())
        fs.removal_order[fs.removals++] = path;
    *file = {};
    return MutationResult::succeeded;
}

} // namespace newmota::filesystem
