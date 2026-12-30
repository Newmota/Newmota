/*
  web_backup.cpp - host tests for the backup archive

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file web_backup.cpp
 * @brief Streams backups from the real LittleFS and settings code and unpacks them with tar.
 *
 * A wrong archive shows only when the user needs it. The restore tests give the settings record of
 * such an archive back, with damage and with a power cut at every flash access. The argument is an
 * empty folder.
 */
#include "core/storage/filesystem.h"
#include "core/storage/record_slots.h"
#include "lfs.h"
#include "newmota/log.h"
#include "newmota/platform/block_device.h"
#include "newmota/platform/network.h"
#include "newmota/platform/platform.h"
#include "newmota/platform/web.h"
#include "services/settings/settings.h"
#include "services/web/backup.h"
#include "support/crc32.h"

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>

namespace {

using newmota::platform::WebOutcome;
namespace filesystem = newmota::filesystem;

constexpr std::uint32_t kBlockSize = 4096U;
constexpr std::uint32_t kBlockCount = 64U;
constexpr std::uint32_t kPageSize = 128U;
constexpr const char* kPassword = "a-stored-password";

std::array<std::uint8_t, kBlockSize * kBlockCount> flash{};
/** @brief How many flash accesses that change it still work, or -1 without a power cut. */
int power_budget = -1;
std::string log_text;
std::string folder;
int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::fprintf(stderr, "web backup: %s\n", what.c_str());
        ++failures;
    }
}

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

std::string pattern(const std::size_t size, const unsigned seed) {
    std::string text(size, '\0');
    for (std::size_t index = 0U; index < size; ++index)
        text[index] = static_cast<char>((index * 31U + index / 251U + seed) & 0xFFU);
    return text;
}

void write_test_file(const std::string& path, const std::string& content) {
    check(filesystem::write_file(path, content.data(), content.size()) ==
              filesystem::MutationResult::succeeded,
        "write " + path);
}

struct Archive final {
    std::string bytes;
    WebOutcome outcome{};
    std::string disposition;
    std::string type;
};

using Between = std::function<void(std::uint32_t piece)>;

/** @brief Collects a stream as the web adapter does; @p between runs before each next piece. */
Archive stream(
    const newmota::Settings& settings, const bool files = true, const Between& between = {}) {
    static newmota::BackupStream backup;
    const auto response = std::make_unique<newmota::platform::WebResponse>();
    Archive archive;
    backup.begin(files, *response);
    backup.next(settings, *response);
    check(response->disposition != nullptr, "a file name");
    archive.disposition = response->disposition;
    archive.type = response->content_type;
    for (std::uint32_t piece = 1U; response->outcome == WebOutcome::more; ++piece) {
        check(response->size != 0U && response->size % 512U == 0U, "whole blocks in a piece");
        archive.bytes.append(response->body.data(), response->size);
        if (piece > 1000U) {
            check(false, "the stream does not end");
            break;
        }
        if (between)
            between(piece);
        response->reset();
        backup.next(settings, *response);
    }
    archive.outcome = response->outcome;
    if (archive.outcome == WebOutcome::last)
        archive.bytes.append(response->body.data(), response->size);
    response->reset();
    backup.next(settings, *response);
    check(response->outcome == WebOutcome::broken && response->size == 0U, "nothing after the end");
    return archive;
}

std::string read_host_file(const std::string& path) {
    std::ifstream input{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{input}, {}};
}

/** @brief Unpacks an archive with the system's tar and returns the content of every file. */
std::map<std::string, std::string> unpack(const Archive& archive, const std::string& name) {
    const auto target = folder + "/" + name;
    std::ofstream{target + ".tar", std::ios::binary} << archive.bytes;
    check(std::system(("mkdir '" + target + "' && tar -xf '" + target + ".tar' -C '" + target +
                       "' && tar -tf '" + target + ".tar' > '" + target + ".list'")
                  .c_str()) == 0,
        "tar unpacks " + name);
    std::map<std::string, std::string> files;
    std::ifstream list{target + ".list"};
    for (std::string path; std::getline(list, path);) {
        check(files.count(path) == 0U, "no double entry " + path);
        files[path] = read_host_file(target + "/" + path);
    }
    return files;
}

void test_content(newmota::Settings& settings) {
    std::map<std::string, std::string> expected;
    unsigned seed = 0U;
    for (const std::size_t size : {std::size_t{0U}, std::size_t{1U}, std::size_t{511U},
             std::size_t{512U}, std::size_t{513U}, std::size_t{3584U}, std::size_t{3585U},
             std::size_t{4096U}, std::size_t{4097U}, std::size_t{20000U}})
        expected["/size-" + std::to_string(size)] = pattern(size, ++seed);
    const std::string part(100U, 'n');
    for (const char* const path : {"/a", "/a.b", "/ab", "/zz"})
        expected[path] = pattern(30U, ++seed);
    for (const char* const path : {"/dir", "/dir/deep", "/empty", "/empty/er", "/_matter"})
        check(filesystem::ensure_directory(path) == filesystem::MutationResult::succeeded, path);
    expected["/dir/deep/x"] = pattern(600U, ++seed);
    expected["/dir/deep.txt"] = pattern(5U, ++seed);
    expected["/dir/.hidden"] = pattern(5U, ++seed); // Only names in the root are internal.
    expected["/dir/tlskey"] = pattern(5U, ++seed);
    expected["/_matter/x"] = pattern(5U, ++seed);
    expected["/_persist.json"] = "{\"key\":1}";
    expected["/" + part] = pattern(40U, ++seed);
    expected["/dir/" + part] = pattern(5000U, ++seed);
    expected["/dir/r\xC3\xA4um lich"] = pattern(9U, ++seed);
    for (const auto& [path, content] : expected)
        write_test_file(path, content);
    write_test_file("/.settings", "secret of Tasmota");
    write_test_file("/tlskey", "secret key");
    write_test_file("/_matter_fabrics.json", "secret fabric");

    const auto archive = stream(settings);
    check(archive.outcome == WebOutcome::last, "the archive is complete");
    check(archive.type == "application/x-tar", "content type");
    check(archive.disposition == "attachment; filename=\"Config_host_1_x_0.1.2.tar\"",
        "file name " + archive.disposition);
    auto files = unpack(archive, "content");
    for (const auto& [path, content] : expected) {
        const auto found = files.find("files" + path);
        check(found != files.end() && found->second == content, "same bytes in " + path);
        files.erase("files" + path);
    }
    const auto text = files["newmota-backup.txt"];
    check(text.find("Settings: included\n") != std::string::npos &&
              text.find("Files: included\n") != std::string::npos &&
              text.find("MAC: AA:BB:CC:00:11:22\n") != std::string::npos,
        "the text file");
    files.erase("newmota-backup.txt");
    check(files.erase("records/settings") == 1U, "the settings record");
    check(files.empty(), files.empty() ? "" : "left out: " + files.begin()->first);

    files = unpack(stream(settings, false), "no-files");
    check(files.size() == 2U && files.count("records/settings") == 1U &&
              files["newmota-backup.txt"].find("Files: left out\n") != std::string::npos,
        "a backup without files");
}

/** @brief The exported record loads as the settings, without the state. */
void test_record(newmota::Settings& settings) {
    auto light = settings.light_settings();
    const newmota::LightSettings defaults{};
    light.raw[0] = 77U;
    light.channels = {{1U, 2U, 3U, 4U, 5U}};
    light.color_temperature = 200U;
    light.dimmer = 7U;
    light.white_dimmer = 8U;
    light.desired_power = 1U;
    light.scheme = 2U;
    light.palette = {};
    light.palette_count = 2U;
    light.palette_index = 1U;
    light.fixed_color_index = 5U;
    light.speed = 9U; // A setting, not state.
    check(settings.set_light_settings(light, true) == newmota::SettingsUpdateResult::saved,
        "light settings");
    check(settings.set_ota_update_pending(true) == newmota::SettingsUpdateResult::saved,
        "a pending update");
    check(settings.set_power_on_state(1U) == newmota::SettingsUpdateResult::saved &&
              settings.flush_power_state(5U) == newmota::SettingsUpdateResult::saved &&
              settings.power_settings().saved_state == 5U,
        "relay state");
    const auto generation = settings.generation();
    const auto record = unpack(stream(settings, false), "record")["records/settings"];
    check(settings.generation() == generation && settings.ota_update_pending() &&
              settings.light_settings().dimmer == 7U,
        "the export changes no settings");

    // The record is the newest slot of another device.
    check(filesystem::remove("/.newmota/settings.a") == filesystem::MutationResult::succeeded &&
              filesystem::remove("/.newmota/settings.b") == filesystem::MutationResult::succeeded,
        "remove the records");
    write_test_file("/.newmota/settings.a", record);
    const auto loaded = std::make_unique<newmota::Settings>();
    (void)loaded->load();
    check(loaded->generation() == generation, "the record decodes");
    check(loaded->web_password() == kPassword && loaded->ssid(0U) == "home" &&
              loaded->password(0U) == "wifi-password",
        "the connection is in the record");
    const auto& restored = loaded->light_settings();
    check(!loaded->ota_update_pending() && loaded->power_settings().saved_state == 0U &&
              restored.raw == defaults.raw && restored.channels == defaults.channels &&
              restored.color_temperature == defaults.color_temperature &&
              restored.dimmer == defaults.dimmer &&
              restored.white_dimmer == defaults.white_dimmer &&
              restored.desired_power == defaults.desired_power &&
              restored.scheme == defaults.scheme && restored.palette_index == 0U &&
              restored.fixed_color_index == defaults.fixed_color_index,
        "no state in the record");
    check(loaded->power_settings().power_on_state == 1U && restored.speed == 9U &&
              restored.palette_count == 2U,
        "the settings beside the state are kept");
}

/** @brief Streams with one long file and runs @p change after some of its pieces are sent. */
Archive stream_with(const newmota::Settings& settings, const std::function<void()>& change) {
    write_test_file("/m", pattern(30000U, 1U));
    log_text.clear();
    return stream(settings, true, [&](const std::uint32_t piece) {
        if (piece == 4U)
            change();
    });
}

void test_changes(newmota::Settings& settings) {
    filesystem::unmount();
    check(format_flash() && filesystem::mount() == filesystem::MountResult::mounted, "remount");
    const auto broken = [&](const char* const what, const std::function<void()>& change) {
        const auto archive = stream_with(settings, change);
        check(
            archive.outcome == WebOutcome::broken, std::string{"broken after a file was "} + what);
        check(log_text.find("/m ") != std::string::npos, std::string{"the log names it: "} + what);
        check(archive.bytes.size() < 30000U, "nothing more is sent");
    };
    check(stream_with(settings, [] {}).outcome == WebOutcome::last, "an unchanged file");
    broken("replaced by the same size", [] { write_test_file("/m", pattern(30000U, 2U)); });
    broken("replaced by the same bytes", [] { write_test_file("/m", pattern(30000U, 1U)); });
    broken("made shorter", [] { write_test_file("/m", "short"); });
    broken("removed",
        [] { check(filesystem::remove("/m") == filesystem::MutationResult::succeeded, "remove"); });
    const auto edit = [](const filesystem::WriteMode mode, const std::uint32_t offset) {
        filesystem::FileWriter writer;
        check(filesystem::open_file("/m", mode, false, writer) ==
                  filesystem::MutationResult::succeeded,
            "open for a change");
        if (mode == filesystem::WriteMode::update) {
            filesystem::FileReader reader{writer.native};
            check(filesystem::seek(reader, offset) == filesystem::ReadResult::succeeded, "seek");
        }
        check(filesystem::write(writer, "!", 1U) == filesystem::MutationResult::succeeded &&
                  filesystem::close(writer),
            "change");
    };
    broken("grown", [&] { edit(filesystem::WriteMode::append, 0U); });
    // The blocks before a change stay, so only the last one tells of it.
    broken("changed at its start", [&] { edit(filesystem::WriteMode::update, 0U); });
    broken("changed near its end", [&] { edit(filesystem::WriteMode::update, 29000U); });

    // A changed attribute or another file does not disturb the stream.
    const auto other = stream_with(settings, [] {
        write_test_file("/a", "passed already");
        write_test_file("/n", "still to come");
    });
    check(other.outcome == WebOutcome::last, "changes beside the file");
    auto files = unpack(other, "beside");
    check(files.count("files/a") == 0U && files["files/n"] == "still to come", "the next by name");

    // A file or folder that goes before its turn is left out.
    check(filesystem::ensure_directory("/x") == filesystem::MutationResult::succeeded, "folder");
    write_test_file("/x/1", "one");
    write_test_file("/z", "last");
    const auto gone = stream_with(settings, [] {
        for (const char* const path : {"/n", "/x/1", "/x"})
            check(filesystem::remove(path) == filesystem::MutationResult::succeeded, path);
    });
    files = unpack(gone, "gone");
    check(gone.outcome == WebOutcome::last && files.count("files/n") == 0U &&
              files.count("files/x/1") == 0U && files["files/z"] == "last",
        "removed before its turn");

    // The folder of the current file goes; the stream continues behind it.
    check(filesystem::ensure_directory("/x") == filesystem::MutationResult::succeeded, "folder");
    write_test_file("/x/1", pattern(3000U, 1U));
    write_test_file("/x/2", pattern(3000U, 2U));
    bool removed = false;
    const auto climbed = stream(settings, true, [&](const std::uint32_t piece) {
        if (!removed && piece > 11U) {
            removed = true;
            (void)filesystem::remove("/x/2");
            (void)filesystem::remove("/x/1");
            (void)filesystem::remove("/x");
        }
    });
    files = unpack(climbed, "climbed");
    check(climbed.outcome == WebOutcome::last && files.count("files/x/1") == 1U &&
              files.count("files/x/2") == 0U && files.count("files/z") == 1U,
        "a folder removed in the stream");
}

/** @brief How often a file must be replaced until its last block is the old one again. */
void test_reused_block() {
    constexpr std::size_t size = 30000U;
    write_test_file("/m", pattern(size, 1U));
    const auto last_block = [] {
        filesystem::FileReader reader;
        std::uint32_t block = 0U;
        check(filesystem::open_reader("/m", reader) == filesystem::ReadResult::succeeded &&
                  filesystem::last_block(reader, block) == filesystem::ReadResult::succeeded &&
                  filesystem::close(reader),
            "last block");
        return block;
    };
    const auto start = last_block();
    unsigned replaced = 0U;
    do {
        write_test_file("/m", pattern(size, ++replaced));
    } while (last_block() != start && replaced < 1000U);
    std::printf("web backup: a file of %zu bytes gets its old last block after %u replacements\n",
        size, replaced);
    check(replaced > 1U, "a replaced file has another last block");
}

void test_refused(newmota::Settings& settings) {
    write_test_file("/m", pattern(100U, 1U));
    // The longest path that the filesystem takes, as a file and as a folder.
    const std::string longest = "/" + std::string(100U, 'q') + "/" + std::string(89U, 'r');
    check(filesystem::ensure_directory(longest.substr(0U, 101U)) ==
              filesystem::MutationResult::succeeded,
        "folder");
    write_test_file(longest, "at the limit");
    check(unpack(stream(settings), "longest")["files" + longest] == "at the limit",
        "the longest path");
    const std::string part(101U, 'p');
    write_test_file("/" + part, "x");
    log_text.clear();
    check(stream(settings).outcome == WebOutcome::broken, "a name of 101 characters");
    check(log_text.find("/" + part) != std::string::npos, "the log names the long name");
    check(filesystem::remove("/" + part) == filesystem::MutationResult::succeeded, "remove");

    newmota::BackupStream ended;
    const auto response = std::make_unique<newmota::platform::WebResponse>();
    ended.begin(true, *response);
    ended.next(settings, *response);
    ended.end();
    response->reset();
    log_text.clear();
    ended.next(settings, *response);
    check(response->outcome == WebOutcome::broken && log_text.find("stopped") != std::string::npos,
        "a stream that was ended says why");

    const auto empty = std::make_unique<newmota::Settings>();
    const auto files = unpack(stream(*empty), "defaults");
    check(files.count("records/settings") == 0U && files.count("files/m") == 1U &&
              files.at("newmota-backup.txt").find("Settings: missing") != std::string::npos,
        "defaults do not pass for settings");
}

constexpr const char* kStaging = "/.newmota/web-upload.tmp";
constexpr std::size_t kRecordHeader = 20U;
using Restored = newmota::SettingsRestoreResult;

/** @brief Gives an edited record the length and checksum of an intact one. */
void seal(std::string& record) {
    const auto put = [&record](const std::size_t offset, const std::uint32_t value,
                         const unsigned bytes) {
        for (unsigned byte = 0U; byte < bytes; ++byte)
            record[offset + byte] = static_cast<char>(value >> (8U * byte));
    };
    put(12U, static_cast<std::uint32_t>(record.size() - kRecordHeader), 2U);
    auto crc =
        newmota::support::crc32_update(newmota::support::kCrc32InitialState, record.data(), 16U);
    crc = newmota::support::crc32_update(
        crc, record.data() + kRecordHeader, record.size() - kRecordHeader);
    put(16U, newmota::support::crc32_finalize(crc), 4U);
}

/** @brief Removes the item with @p tag from a record. */
std::string without_item(std::string record, const unsigned tag) {
    const auto number = [&record](const std::size_t offset) {
        return static_cast<std::uint8_t>(record[offset]) +
               256U * static_cast<std::uint8_t>(record[offset + 1U]);
    };
    for (std::size_t offset = kRecordHeader; offset < record.size();) {
        const std::size_t size = 4U + number(offset + 2U);
        if (number(offset) == tag) {
            record.erase(offset, size);
            seal(record);
            return record;
        }
        offset += size;
    }
    check(false, "the record has item " + std::to_string(tag));
    return record;
}

/** @brief Gives @p record to @p settings as the web service does after an upload. */
Restored give(newmota::Settings& settings, const std::string& record, const bool write,
    std::uint64_t& defaults) {
    write_test_file(kStaging, record);
    newmota::RecordSlots::lock(write);
    const auto result = settings.restore_record(kStaging, write, defaults);
    check(newmota::RecordSlots::locked() == write, "the lock stays until the restart");
    return result;
}

/** @brief Starts again from the flash, as after a restart. */
std::unique_ptr<newmota::Settings> restart() {
    newmota::RecordSlots::lock(false);
    power_budget = -1;
    filesystem::unmount();
    check(filesystem::mount() == filesystem::MountResult::mounted, "mount after a restart");
    auto settings = std::make_unique<newmota::Settings>();
    (void)settings->load();
    return settings;
}

/** @brief A restore keeps the state and the password of the device and all of a bad record out. */
void test_restore() {
    using newmota::SettingsUpdateResult;
    filesystem::unmount();
    check(format_flash() && filesystem::mount() == filesystem::MountResult::mounted, "remount");
    auto settings = std::make_unique<newmota::Settings>();
    check(settings->set_wifi_configuration(0U, "old-net", "wifi-password", kPassword, true) ==
                  SettingsUpdateResult::saved &&
              settings->set_time_format(2U) == SettingsUpdateResult::saved,
        "settings for the backup");
    const auto record = unpack(stream(*settings, false), "restore")["records/settings"];

    // The device has changed since the backup.
    check(settings->set_wifi_configuration(0U, "new-net", "wifi-password", kPassword, true) ==
                  SettingsUpdateResult::saved &&
              settings->set_time_format(1U) == SettingsUpdateResult::saved &&
              settings->flush_power_state(5U) == SettingsUpdateResult::saved,
        "newer settings");
    const auto generation = settings->generation();
    std::uint64_t defaults = 0U;
    check(give(*settings, record, false, defaults) == Restored::accepted && defaults == 0U,
        "a complete record passes the check");

    const auto unchanged = [&](const std::string& bad, const Restored expected,
                               const std::string& what) {
        for (const bool write : {false, true})
            check(give(*settings, bad, write, defaults) == expected, what);
        const auto loaded = restart();
        check(loaded->generation() == generation && loaded->ssid(0U) == "new-net" &&
                  loaded->web_password() == kPassword,
            what + " changes nothing");
    };
    for (std::size_t size = 0U; size < record.size(); size += 7U)
        unchanged(record.substr(0U, size), Restored::invalid, "a short record");
    unchanged(record + "x", Restored::invalid, "a record with a tail");
    unchanged(record + std::string(4096U, 'x'), Restored::invalid, "a long record");
    for (std::size_t offset = 0U; offset < record.size(); offset += 5U) {
        auto damaged = record;
        damaged[offset] = static_cast<char>(damaged[offset] ^ 0x10);
        unchanged(damaged, Restored::invalid, "a damaged record");
    }
    auto other = record;
    const auto chip = other.find("test-arch");
    check(chip != std::string::npos, "the record names its chip");
    if (chip != std::string::npos)
        other.replace(chip, 9U, "best-arch");
    seal(other);
    unchanged(other, Restored::other_chip, "another chip");

    // A missing item is reported and gets its default; a missing password stays the live one.
    constexpr unsigned time_tag = 3U;
    constexpr unsigned password_tag = 7U;
    check(give(*settings, without_item(without_item(record, time_tag), password_tag), false,
              defaults) == Restored::accepted &&
              defaults == std::uint64_t{1U} << time_tag,
        "the missing item is named");
    check(give(*settings, without_item(record, password_tag), true, defaults) == Restored::accepted,
        "a record without a password");
    check(settings->ssid(0U) == "new-net" && settings->generation() == generation + 1U,
        "the live settings stay until the restart");
    check(settings->set_time_format(3U) == SettingsUpdateResult::failed &&
              settings->flush_power_state(9U) == SettingsUpdateResult::unchanged &&
              settings->reset_to_defaults(true, false) == SettingsUpdateResult::failed,
        "no other save while a restore is active");
    settings = restart();
    check(settings->generation() == generation + 1U && settings->ssid(0U) == "old-net" &&
              settings->time_format() == 2U && settings->web_password() == kPassword &&
              settings->power_settings().saved_state == 5U && !settings->read_only(),
        "the settings of the backup with the state and password of the device");

    // Other wiring: the relay bits would switch other pins.
    {
        newmota::Settings::Transaction transaction;
        auto* const hardware = settings->begin_hardware_configuration(transaction);
        check(hardware != nullptr, "a transaction for the wiring");
        if (hardware != nullptr)
            hardware->overrides[hardware->override_count++] = {newmota::PinId{4U}, 224U}; // Relay
        check(settings->commit_hardware_configuration(transaction) == SettingsUpdateResult::saved,
            "other wiring");
    }
    check(give(*settings, record, true, defaults) == Restored::accepted, "restore the wiring");
    settings = restart();
    check(settings->power_settings().saved_state == 0U && settings->ssid(0U) == "old-net",
        "no relay state for other wiring");

    // The backup has the stored wiring, but the relays still run with the one before.
    settings->mark_runtime_applied();
    check(settings->flush_power_state(5U) == SettingsUpdateResult::saved, "a new state");
    settings->require_pwm_restart();
    check(give(*settings, record, true, defaults) == Restored::accepted, "restore while waiting");
    settings = restart();
    check(settings->power_settings().saved_state == 0U, "no relay state while wiring waits");

    // One damaged slot refuses saves, so the state only gets into the memory.
    check(settings->flush_power_state(5U) == SettingsUpdateResult::saved, "a state to replace");
    const auto kept = settings->generation();
    write_test_file(kept % 2U == 0U ? "/.newmota/settings.a" : "/.newmota/settings.b", "damaged");
    settings = restart();
    check(settings->read_only() && settings->generation() == kept, "one damaged slot");
    check(settings->flush_power_state(9U) == SettingsUpdateResult::failed, "no save");
    newmota::RecordSlots::lock(true);
    (void)settings->flush_power_state(9U);
    check(give(*settings, record, true, defaults) == Restored::accepted, "restore a damaged slot");
    settings = restart();
    check(!settings->read_only() && settings->power_settings().saved_state == 9U,
        "the live state although it could not be saved");

    // A restore without settings: what changed under the lock is saved after it.
    check(settings->flush_power_state(1U) == SettingsUpdateResult::saved, "a relay is on");
    const auto before = settings->generation();
    newmota::RecordSlots::lock(true);
    (void)settings->flush_power_state(0U);
    (void)settings->flush_power_state(0U);
    check(settings->generation() == before, "nothing is saved under the lock");
    newmota::RecordSlots::lock(false);
    check(settings->flush_power_state(0U) == SettingsUpdateResult::saved, "the save after it");
    settings = restart();
    check(settings->power_settings().saved_state == 0U, "the relay stays off");

    // Two damaged slots lock the settings; a restore opens them again.
    write_test_file("/.newmota/settings.a", "damaged");
    write_test_file("/.newmota/settings.b", "damaged");
    settings = restart();
    check(settings->read_only() && settings->generation() == 0U, "damaged settings");
    check(give(*settings, record, true, defaults) == Restored::accepted, "restore after damage");
    settings = restart();
    check(!settings->read_only() && settings->ssid(0U) == "old-net", "the damage is gone");
}

/** @brief A power cut at any flash access leaves the old or the restored content. */
void test_restore_power_cut() {
    using newmota::SettingsUpdateResult;
    const auto staged_file = [](const std::string& content) {
        return filesystem::write_file(kStaging, content.data(), content.size()) ==
                   filesystem::MutationResult::succeeded &&
               filesystem::rename(kStaging, "/script") == filesystem::MutationResult::succeeded;
    };
    auto settings = restart();
    const auto old_file = pattern(9000U, 1U);
    const auto new_file = pattern(7000U, 2U);
    const auto record = unpack(stream(*settings, false), "cut")["records/settings"];
    check(settings->set_wifi_configuration(0U, "new-net", "wifi-password", kPassword, true) ==
                  SettingsUpdateResult::saved &&
              staged_file(old_file),
        "content before the power cut");
    filesystem::unmount();
    const auto before = std::make_unique<decltype(flash)>(flash);
    unsigned kept = 0U, restored = 0U;
    for (int budget = 0; budget < 2000 && restored < 3U; ++budget) {
        flash = *before;
        settings = restart();
        power_budget = budget;
        std::uint64_t defaults = 0U;
        newmota::RecordSlots::lock(true);
        (void)(staged_file(new_file) &&
               filesystem::write_file(kStaging, record.data(), record.size()) ==
                   filesystem::MutationResult::succeeded &&
               settings->restore_record(kStaging, true, defaults) == Restored::accepted);
        settings = restart();
        std::string content(old_file.size(), '\0');
        std::size_t size = 0U;
        check(filesystem::read_file("/script", content.data(), content.size(), size) ==
                  filesystem::ReadResult::succeeded,
            "the file is there after a power cut");
        content.resize(size);
        const bool new_settings = settings->ssid(0U) == "old-net";
        check(content == new_file || (content == old_file && !new_settings),
            "old or new content, and the settings after the files");
        check(!settings->read_only() && settings->web_password() == kPassword &&
                  (new_settings || settings->ssid(0U) == "new-net"),
            "old or restored settings after a power cut");
        ++(new_settings ? restored : kept);
    }
    std::printf("web backup: %u power cuts kept the old settings\n", kept);
    check(kept > 10U && restored == 3U, "power cuts before and after the settings");
}

} // namespace

namespace newmota {
void AddLog(const LogLevel, const char* const format, ...) {
    char text[512];
    std::va_list arguments;
    va_start(arguments, format);
    (void)std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    log_text.append(text).append("\n");
    check(log_text.find(kPassword) == std::string::npos, "no password in the log");
}
} // namespace newmota

namespace newmota::platform {
bool open_filesystem_block_device(BlockDevice& device) {
    device = BlockDevice{flash.data(), static_cast<std::uint32_t>(flash.size()), kPageSize,
        kPageSize, kBlockSize, flash_read, flash_program, flash_erase, flash_sync};
    return true;
}

NetworkInfo network_info() {
    NetworkInfo info{};
    std::strcpy(info.hostname, "host-1.x");
    std::strcpy(info.mac, "AA:BB:CC:00:11:22");
    return info;
}

const PlatformInfo& info() {
    static constexpr PlatformInfo value{
        "host-target", "host", "sdk", "1", "0.1.2", "2026.12.30 00:00:00"};
    return value;
}
} // namespace newmota::platform

int main(const int count, const char* const* const arguments) {
    if (count != 2)
        return 2;
    folder = arguments[1];
    check(format_flash(), "format");
    check(filesystem::mount() == filesystem::MountResult::mounted, "mount");
    const auto settings = std::make_unique<newmota::Settings>();
    check(settings->set_wifi_configuration(0U, "home", "wifi-password", kPassword, true) ==
              newmota::SettingsUpdateResult::saved,
        "store settings");
    test_content(*settings);
    test_record(*settings);
    test_changes(*settings);
    test_reused_block();
    test_refused(*settings);
    test_restore();
    test_restore_power_cut();
    if (failures != 0)
        return 1;
    std::puts("web backup: ok");
    return 0;
}
