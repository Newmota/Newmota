/*
  record_file.cpp - host tests for Newmota's stored records

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file record_file.cpp
 * @brief Runs the record layer on the real LittleFS code in memory.
 *
 * Every owner stores through this layer: a mistake in the choice or the replacement of a file loses
 * the settings of a device.
 */
#include "core/storage/filesystem.h"
#include "core/storage/record_file.h"
#include "core/storage/restore.h"
#include "ram_flash.h"
#include "support/crc32.h"

#include <cstdio>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace {
namespace filesystem = newmota::filesystem;
using newmota::kRecordHeaderSize;
using newmota::RecordClass;
using newmota::RecordFile;
using newmota::RecordHeader;
using newmota::RecordSpec;
using newmota::RecordState;

int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::fprintf(stderr, "record file: %s\n", what.c_str());
        ++failures;
    }
}

/** @brief Refuses a payload that starts with '!'. */
bool acceptable(const std::uint8_t* const payload, const std::size_t size, void* const context) {
    if (context != nullptr)
        ++*static_cast<unsigned*>(context);
    return size == 0U || payload[0] != '!';
}

constexpr RecordSpec kOne{
    "/.newmota/one", {'T', 'O', 'N', 'E'}, 2, RecordClass::board, 0, acceptable};
constexpr RecordSpec kPair{
    "/.newmota/pair.a", {'T', 'P', 'A', 'R'}, 2, RecordClass::config, 0, acceptable};
constexpr const char* kSecond = "/.newmota/pair.b";
constexpr std::size_t kCapacity = 1500U;

std::string read(const std::string& path) {
    std::string content(4096U, '\0');
    std::size_t size = 0U;
    (void)filesystem::read_file(path, content.data(), content.size(), size);
    content.resize(size);
    return content;
}

void put(const std::string& path, const std::string& content) {
    check(filesystem::ensure_directory("/.newmota") == filesystem::MutationResult::succeeded &&
              filesystem::write_file(path, content.data(), content.size()) ==
                  filesystem::MutationResult::succeeded,
        "write " + path);
}

/** @brief A complete file of @p spec. */
std::string sealed(const RecordSpec& spec, const std::uint8_t version,
    const std::uint32_t generation, const std::string& payload) {
    std::string file(kRecordHeaderSize, '\0');
    file += payload;
    auto* const bytes = reinterpret_cast<std::uint8_t*>(file.data());
    RecordHeader header{spec.magic, version, spec.record_class,
        static_cast<std::uint16_t>(payload.size()), generation, 0U};
    std::memcpy(bytes, &header, sizeof(header));
    auto crc = newmota::support::crc32_update(newmota::support::kCrc32InitialState, bytes, 12U);
    crc = newmota::support::crc32_update(crc, bytes + kRecordHeaderSize, payload.size());
    newmota::put_le(bytes + 12U, newmota::support::crc32_finalize(crc), 4U);
    return file;
}

struct Loaded final {
    RecordState state;
    std::string payload;
};

Loaded load(RecordFile& file, const std::size_t capacity = kCapacity) {
    std::vector<std::uint8_t> record(capacity);
    std::size_t size = 0U;
    const auto state = file.load(record.data(), record.size(), nullptr, &size);
    if (state < RecordState::recovered)
        return {state, {}};
    return {state, {reinterpret_cast<const char*>(record.data()) + kRecordHeaderSize, size}};
}

bool save(RecordFile& file, const std::string& payload, const bool replace = false) {
    std::vector<std::uint8_t> record(kRecordHeaderSize + payload.size());
    std::memcpy(record.data() + kRecordHeaderSize, payload.data(), payload.size());
    return replace ? file.replace(record.data(), payload.size())
                   : file.save(record.data(), payload.size());
}

void fresh() {
    power_budget = -1;
    filesystem::unmount();
    check(format_flash() && filesystem::mount() == filesystem::MountResult::mounted, "format");
}

/** @brief The rules that one file and two files share. */
void test_common(const RecordSpec& spec) {
    const std::string name = spec.path;
    fresh();
    RecordFile file{spec};
    check(!save(file, "early"), name + ": no save before a load");
    check(load(file).state == RecordState::absent && file.writable() && file.generation() == 0U,
        name + ": nothing stored");
    check(read(name).empty(), name + ": a load does not write");

    for (const std::size_t size : {std::size_t{0U}, std::size_t{1U}, std::size_t{496U},
             std::size_t{497U}, kCapacity - kRecordHeaderSize, std::size_t{3U}}) {
        const std::string payload(size, static_cast<char>('a' + size % 7U));
        check(save(file, payload), name + ": save");
        RecordFile again{spec};
        const auto loaded = load(again);
        check(loaded.state == RecordState::loaded && loaded.payload == payload &&
                  again.generation() == file.generation(),
            name + ": " + std::to_string(size) + " bytes come back");
    }
    const auto own = file.load();
    check(own.state == RecordState::loaded && own.size == 3U && own.payload() != nullptr &&
              own.payload()[2] == static_cast<std::uint8_t>('a' + 3U),
        name + ": memory of the right size");
    const auto generation = file.generation();
    check(save(file, "aaa") == true && file.generation() == generation + 1U, name + ": a change");
    check(save(file, "aaa") && file.generation() == generation + 1U, name + ": no equal write");

    filesystem::unmount();
    check(load(file).state == RecordState::unavailable && !file.writable() && !save(file, "x"),
        name + ": no file system");
    check(filesystem::mount() == filesystem::MountResult::mounted, "mount");
    check(load(file).payload == "aaa" && file.remove() && file.generation() == 0U &&
              load(file).state == RecordState::absent && file.load().payload() == nullptr &&
              save(file, "new"),
        name + ": removed");
}

void test_one_file() {
    fresh();
    RecordFile file{kOne};
    unsigned checks = 0U;
    std::array<std::uint8_t, 64> record{};

    const auto intact = sealed(kOne, 2U, 7U, "content");
    for (std::size_t offset = 0U; offset < intact.size(); ++offset) {
        auto damaged = intact;
        damaged[offset] = static_cast<char>(damaged[offset] ^ 4);
        put(kOne.path, damaged);
        check(file.load(record.data(), record.size(), &checks) == RecordState::damaged &&
                  checks == 0U && file.writable(),
            "damage at " + std::to_string(offset));
    }
    for (std::size_t size = 1U; size < intact.size(); ++size) {
        put(kOne.path, intact.substr(0U, size));
        check(load(file).state == RecordState::damaged, "a short file");
    }
    check(save(file, "repaired") && load(file).payload == "repaired", "damage gets replaced");

    put(kOne.path, "");
    check(load(file).state == RecordState::absent, "an empty file counts as missing");
    put(kOne.path, sealed(kPair, 2U, 7U, "content"));
    check(load(file).state == RecordState::damaged && file.writable(), "another owner's record");
    put(kOne.path, sealed(kOne, 1U, 7U, "content"));
    check(load(file).state == RecordState::damaged && file.writable(), "an older version");
    put(kOne.path, sealed(kOne, 2U, 7U, "!content"));
    check(load(file).state == RecordState::damaged && file.writable(), "refused content");

    const auto newer = sealed(kOne, 3U, 7U, "content");
    put(kOne.path, newer);
    check(load(file).state == RecordState::newer && !file.writable() && !save(file, "x") &&
              read(kOne.path) == newer,
        "a record of newer firmware stays");
    check(save(file, "x", true) && file.generation() == 8U && load(file).payload == "x",
        "until it is replaced on purpose");

    put(kOne.path, sealed(kOne, 2U, UINT32_MAX, "last"));
    check(load(file).payload == "last" && save(file, "first") && file.generation() == 1U,
        "the generation wraps to 1");

    constexpr RecordSpec fixed{"/.newmota/one", {'T', 'O', 'N', 'E'}, 2, RecordClass::board, 5};
    RecordFile sized{fixed};
    newmota::RecordBuffer<5> buffer;
    check(
        sized.load(buffer) && std::memcmp(buffer.payload(), "first", 5U) == 0 && sized.save(buffer),
        "a payload of fixed size");
    put(kOne.path, sealed(kOne, 2U, 1U, "longer"));
    check(!sized.load(buffer) && !sized.writable(), "a payload that does not fit the buffer");
    put(kOne.path, sealed(kOne, 2U, 1U, "less"));
    check(!sized.load(buffer) && sized.writable(), "a payload of another size");

    put(kOne.path, std::string(100U, 'x'));
    check(!sized.load(buffer) && sized.writable() && sized.save(buffer), "a large damaged file");

    check(filesystem::remove(kOne.path) == filesystem::MutationResult::succeeded &&
              filesystem::ensure_directory(kOne.path) == filesystem::MutationResult::succeeded,
        "a folder with the name");
    check(load(file).state == RecordState::unavailable && !file.writable(), "a read error");
}

void test_pair() {
    fresh();
    RecordFile file{kPair};
    (void)load(file);
    check(save(file, "1") && read(kSecond).empty() && save(file, "2") && !read(kSecond).empty(),
        "the first save writes A, the next B");
    const auto older = read(kPair.path);
    check(save(file, "3") && read(kPair.path) != older && load(file).payload == "3",
        "a save replaces the older file");

    const auto a = [](const std::uint32_t generation, const char* const payload) {
        put(kPair.path, sealed(kPair, 2U, generation, payload));
    };
    const auto b = [](const std::uint32_t generation, const char* const payload) {
        put(kSecond, sealed(kPair, 2U, generation, payload));
    };
    a(9U, "a");
    b(8U, "b");
    check(load(file).payload == "a" && file.generation() == 9U, "the newer one is A");
    b(10U, "b");
    check(load(file).payload == "b" && file.generation() == 10U, "the newer one is B");
    b(9U, "b");
    check(load(file).payload == "a", "equal generations take A");
    a(UINT32_MAX, "a");
    b(1U, "b");
    check(load(file).payload == "b" && save(file, "c") && file.generation() == 2U &&
              load(file).payload == "c",
        "1 follows the largest generation");
    a(0x80000001U, "a");
    for (const char* const other : {"", "damaged"}) {
        put(kSecond, other);
        check(load(file).payload == "a" && file.generation() == 0x80000001U,
            "a missing file has no generation");
    }

    a(4U, "a");
    b(5U, "!b");
    auto loaded = load(file);
    check(loaded.state == RecordState::recovered && loaded.payload == "a" && file.writable(),
        "refused content falls back to the older record");
    check(save(file, "a") && file.generation() == 6U &&
              read(kPair.path) == sealed(kPair, 2U, 4U, "a"),
        "the same content gets written over the refused one");
    put(kSecond, "damaged");
    loaded = load(file);
    check(loaded.state == RecordState::recovered && loaded.payload == "a" && file.writable() &&
              save(file, "n") && load(file).state == RecordState::loaded,
        "a damaged file gets replaced");
    put(kPair.path, "damaged");
    put(kSecond, "damaged");
    check(load(file).state == RecordState::damaged && file.writable() && save(file, "n"),
        "two damaged files stop nothing");
    loaded = load(file);
    check(loaded.state == RecordState::loaded && loaded.payload == "n",
        "the first save removes both");

    a(4U, "a");
    put(kSecond, sealed(kPair, 3U, 5U, "new"));
    loaded = load(file);
    check(loaded.state == RecordState::recovered && loaded.payload == "a" && !file.writable() &&
              !save(file, "x"),
        "an older record next to one of newer firmware is only read");
    check(save(file, "x", true) && file.generation() == 6U &&
              read(kPair.path).empty() != read(kSecond).empty(),
        "a replacement removes what closed the saves");
    check(load(file).payload == "x" && file.writable(), "and opens the saves");
    check(save(file, "y") && save(file, "z", true) && !read(kPair.path).empty() &&
              !read(kSecond).empty(),
        "otherwise the older record stays");
    check(file.remove_other() && read(kPair.path).empty() != read(kSecond).empty() &&
              load(file).payload == "z",
        "until the owner removes it");

    constexpr RecordSpec tagged{
        "/.newmota/pair.a", {'T', 'P', 'A', 'R'}, 2, RecordClass::config, 0, acceptable, true};
    RecordFile keeping{tagged};
    a(4U, "a");
    b(5U, "!b");
    loaded = load(keeping);
    check(loaded.state == RecordState::recovered && loaded.payload == "a" && !keeping.writable(),
        "a refused payload can count as newer");
    check(keeping.remove() && read(kPair.path).empty() && read(kSecond).empty(), "both removed");
}

/** @brief A power cut at any flash access leaves the old or the new record, and saves go on. */
void test_power_cut(const RecordSpec& spec, const std::size_t size, const bool replace) {
    fresh();
    RecordFile file{spec};
    (void)load(file);
    const std::string older(size, 'o'), newer(size, 'n');
    check(save(file, std::string(size, 'x')) && save(file, older), "content before the cut");
    filesystem::unmount();
    const auto before = std::make_unique<decltype(flash)>(flash);
    unsigned kept = 0U, replaced = 0U;
    for (int budget = 0; budget < 1000 && replaced < 5U; ++budget) {
        flash = *before;
        power_budget = -1;
        check(filesystem::mount() == filesystem::MountResult::mounted, "mount");
        (void)load(file);
        power_budget = budget;
        (void)save(file, newer, replace);
        power_budget = -1;
        filesystem::unmount();
        check(filesystem::mount() == filesystem::MountResult::mounted, "mount after a power cut");
        const auto loaded = load(file);
        check(loaded.payload == older || loaded.payload == newer, "a record after a power cut");
        check(save(file, "next") && load(file).payload == "next", "a save after a power cut");
        ++(loaded.payload == newer ? replaced : kept);
        filesystem::unmount();
    }
    check(kept != 0U && replaced == 5U, "power cuts before and after the commit");
}

/** @brief A power cut at any flash access of a restore only delays it, and it ends complete. */
void test_restore() {
    using newmota::RestoreState;
    const auto restore = [] {
        const auto state = newmota::move_restored_records();
        return state == RestoreState::moved &&
                       filesystem::remove_if_exists(newmota::kRestorePath) !=
                           filesystem::MutationResult::succeeded
                   ? RestoreState::failed
                   : state;
    };
    fresh();
    check(restore() == RestoreState::none, "no restore waits");
    // The device has the newer record in the file that the backup does not have.
    put("/.newmota/one", sealed(kOne, 2, 9U, "device"));
    put("/.newmota/pair.a", sealed(kPair, 2, 8U, "device"));
    put(kSecond, sealed(kPair, 2, 9U, "device"));
    put("/_persist.json", "device");
    check(filesystem::ensure_directory(newmota::kRestorePath) ==
              filesystem::MutationResult::succeeded,
        "folder");
    put("/.restore/one", sealed(kOne, 2, 3U, "backup"));
    put("/.restore/pair.a", sealed(kPair, 2, 3U, "backup"));
    put("/.restore/pair.b", "");
    put("/.restore/_persist.json", "backup");
    filesystem::unmount();
    const auto before = std::make_unique<decltype(flash)>(flash);
    unsigned cut = 0U;
    for (int budget = 0;; ++budget) {
        flash = *before;
        check(filesystem::mount() == filesystem::MountResult::mounted, "mount");
        power_budget = budget;
        const bool done = restore() == RestoreState::moved;
        power_budget = -1;
        filesystem::unmount();
        check(filesystem::mount() == filesystem::MountResult::mounted, "mount after a power cut");
        const auto again = restore();
        check(again == RestoreState::moved || again == RestoreState::none, "restore goes on");
        check(!done || again == RestoreState::none, "a finished restore does not repeat");
        RecordFile one{kOne}, pair{kPair};
        check(load(one).payload == "backup" && load(pair).payload == "backup" &&
                  read("/_persist.json") == "backup" && restore() == RestoreState::none,
            "all files of the backup after a power cut");
        filesystem::unmount();
        if (done)
            break;
        ++cut;
    }
    check(cut > 5U, "power cuts during a restore");
}

/** @brief The empty file of a pending update survives a restart until it is removed. */
void test_update_marker() {
    constexpr const char* path = "/.newmota/update";
    filesystem::EntryType type{};
    std::uint32_t size{};
    fresh();
    check(filesystem::ensure_directory("/.newmota") == filesystem::MutationResult::succeeded &&
              filesystem::write_file(path, nullptr, 0U) == filesystem::MutationResult::succeeded,
        "a marker is written");
    filesystem::unmount();
    check(filesystem::mount() == filesystem::MountResult::mounted &&
              filesystem::stat(path, type, size) == filesystem::ReadResult::succeeded && size == 0U,
        "a marker survives a restart");
    check(filesystem::remove_if_exists(path) == filesystem::MutationResult::succeeded &&
              filesystem::remove_if_exists(path) == filesystem::MutationResult::succeeded &&
              filesystem::stat(path, type, size) == filesystem::ReadResult::not_found,
        "a marker is removed");
}

} // namespace

int main() {
    using newmota::newer_generation;
    check(newer_generation(2U, 1U) && !newer_generation(1U, 2U) && !newer_generation(5U, 5U) &&
              newer_generation(1U, UINT32_MAX) && !newer_generation(UINT32_MAX, 1U) &&
              newer_generation(0x80000000U, 1U) && !newer_generation(0x80000001U, 1U),
        "generations compare in serial order");
    test_common(kOne);
    test_common(kPair);
    test_one_file();
    test_pair();
    test_restore();
    test_update_marker();
    for (const auto* const spec : {&kOne, &kPair})
        for (const std::size_t size : {std::size_t{4U}, std::size_t{496U}})
            test_power_cut(*spec, size, false);
    test_power_cut(kPair, 1400U, false);
    test_power_cut(kPair, 1400U, true);
    if (failures != 0)
        return 1;
    std::puts("record file: ok");
    return 0;
}
