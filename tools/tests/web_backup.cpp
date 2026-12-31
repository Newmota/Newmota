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
 * A wrong archive shows only when the user needs it. The restore tests give the records of such an
 * archive back, with damage and with a power cut at every flash access. The argument is an
 * empty folder.
 */
#include "core/storage/filesystem.h"
#include "core/storage/record_file.h"
#include "newmota/log.h"
#include "newmota/platform/network.h"
#include "newmota/platform/platform.h"
#include "newmota/platform/web.h"
#include "ram_flash.h"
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

constexpr const char* kPassword = "a-stored-password";

std::string log_text;
std::string folder;
int failures = 0;

void check(const bool condition, const std::string& what) {
    if (!condition) {
        std::fprintf(stderr, "web backup: %s\n", what.c_str());
        ++failures;
    }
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
    backup.begin(files, files, *response);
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
              text.find("Totals and counts: current\n") != std::string::npos &&
              text.find("MAC: AA:BB:CC:00:11:22\n") != std::string::npos,
        "the text file");
    files.erase("newmota-backup.txt");
    check(files.erase("records/settings") == 1U, "the settings record");
    check(files.empty(), files.empty() ? "" : "left out: " + files.begin()->first);

    files = unpack(stream(settings, false), "no-files");
    check(files.size() == 2U && files.count("records/settings") == 1U &&
              files["newmota-backup.txt"].find("Files: left out\nTotals and counts: older") !=
                  std::string::npos,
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
    ended.begin(true, true, *response);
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
constexpr std::size_t kRecordHeader = newmota::kRecordHeaderSize;
using Restored = newmota::RestoreResult;

/** @brief Gives an edited record the length and checksum of an intact one. */
void seal(std::string& record) {
    constexpr newmota::RecordSpec spec{"", {'N', 'M', 'S', 'T'}, 1, newmota::RecordClass::config};
    auto* const bytes = reinterpret_cast<std::uint8_t*>(record.data());
    newmota::seal_record(
        spec, newmota::get_le(bytes + 8U, 4U), bytes, record.size() - kRecordHeader);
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
    newmota::lock_records(write);
    const auto result = settings.restore_record(kStaging, write, defaults);
    check(newmota::records_locked() == write, "the lock stays until the restart");
    return result;
}

/** @brief Starts again from the flash, as after a restart. */
std::unique_ptr<newmota::Settings> restart() {
    newmota::lock_records(false);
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
    check(settings->load() == newmota::SettingsLoadResult::defaults, "nothing stored");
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

    // One damaged file loses nothing, and the next save replaces it.
    check(settings->flush_power_state(5U) == SettingsUpdateResult::saved, "a state to replace");
    const auto kept = settings->generation();
    const std::string older = kept % 2U == 0U ? "/.newmota/settings.a" : "/.newmota/settings.b";
    write_test_file(older, "damaged");
    settings = restart();
    check(!settings->read_only() && !settings->lost() && settings->generation() == kept,
        "one damaged file");
    check(settings->flush_power_state(6U) == SettingsUpdateResult::saved, "a save over it");
    settings = restart();
    check(settings->power_settings().saved_state == 6U && settings->generation() == kept + 1U,
        "the settings after the damage");
    check(settings->flush_power_state(5U) == SettingsUpdateResult::saved, "a state to replace");

    // A record of newer firmware refuses saves, so the state only gets into the memory.
    auto newer = record;
    newer.append("\xFF\x7F\x01\x00\x00", 5U);
    newmota::put_le(reinterpret_cast<std::uint8_t*>(newer.data()) + 8U, kept + 3U, 4U);
    seal(newer);
    write_test_file(older, newer);
    settings = restart();
    check(
        settings->read_only() && !settings->lost() && settings->power_settings().saved_state == 5U,
        "a record of newer firmware");
    check(settings->flush_power_state(9U) == SettingsUpdateResult::failed, "no save");
    newmota::lock_records(true);
    (void)settings->flush_power_state(9U);
    check(give(*settings, record, true, defaults) == Restored::accepted, "restore over it");
    settings = restart();
    check(!settings->read_only() && settings->power_settings().saved_state == 9U,
        "the live state although it could not be saved");

    // A restore without settings: what changed under the lock is saved after it.
    check(settings->flush_power_state(1U) == SettingsUpdateResult::saved, "a relay is on");
    const auto before = settings->generation();
    newmota::lock_records(true);
    (void)settings->flush_power_state(0U);
    (void)settings->flush_power_state(0U);
    check(settings->generation() == before, "nothing is saved under the lock");
    newmota::lock_records(false);
    check(settings->flush_power_state(0U) == SettingsUpdateResult::saved, "the save after it");
    settings = restart();
    check(settings->power_settings().saved_state == 0U, "the relay stays off");

    // Two damaged files lose the settings, but stop no save and no restore.
    // Those of the second round are larger than any record, with the header of older images.
    for (const bool restore : {false, true}) {
        const auto damaged = restore ? std::string("NMST\x01\x00\x14\x00", 8U) + pattern(4000U, 1U)
                                     : std::string("damaged");
        write_test_file("/.newmota/settings.a", damaged);
        write_test_file("/.newmota/settings.b", damaged);
        settings = restart();
        check(!settings->read_only() && settings->lost() && settings->generation() == 0U &&
                  settings->ssid(0U).empty(),
            "damaged settings");
        if (restore)
            check(give(*settings, record, true, defaults) == Restored::accepted,
                "restore after damage");
        else
            check(settings->set_time_format(1U) == SettingsUpdateResult::saved && !settings->lost(),
                "save after damage");
        settings = restart();
        check(!settings->read_only() && !settings->lost() &&
                  settings->time_format() == (restore ? 2U : 1U) &&
                  settings->ssid(0U) == (restore ? "old-net" : ""),
            "the damage is gone");
    }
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
        newmota::lock_records(true);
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

/** @brief Accepts payloads that do not start with "!". */
bool acceptable(const std::uint8_t* const payload, const std::size_t size, void*) {
    return size == 0U || payload[0] != '!';
}

using newmota::OwnedRecord, newmota::RecordClass, newmota::RecordSpec;
constexpr RecordSpec kConfigSpec{
    "/.newmota/a-config", {'N', 'M', 'T', 'A'}, 2, RecordClass::config, 0, acceptable};
constexpr RecordSpec kBoardSpec{"/.newmota/b-board", {'N', 'M', 'T', 'B'}, 1, RecordClass::board};
constexpr RecordSpec kValuesSpec{"/.newmota/c-values.a", {'N', 'M', 'T', 'C'}, 1,
    RecordClass::values, 0, acceptable, false,
    [](std::uint8_t* const payload) { payload[0] = '-'; }};
constexpr RecordSpec kLocalSpec{"/.newmota/d-local", {'N', 'M', 'T', 'D'}, 1, RecordClass::local};
constexpr const char* kValuesSecond = "/.newmota/c-values.b";
OwnedRecord config_file{kConfigSpec};
OwnedRecord board_file{kBoardSpec};
OwnedRecord values_file{kValuesSpec};

/** @brief A record as its owner writes it. */
std::string sealed(
    const RecordSpec& spec, const std::uint32_t generation, const std::string& payload) {
    std::string record = std::string(kRecordHeader, '\0') + payload;
    newmota::seal_record(
        spec, generation, reinterpret_cast<std::uint8_t*>(record.data()), payload.size());
    return record;
}

bool save(newmota::RecordFile& file, const std::string& payload) {
    auto record = std::string(kRecordHeader, '\0') + payload;
    return file.save(reinterpret_cast<std::uint8_t*>(record.data()), payload.size());
}

std::string load(newmota::RecordFile& file) {
    const auto loaded = file.load();
    return loaded.payload() == nullptr
               ? std::string{}
               : std::string(reinterpret_cast<const char*>(loaded.payload()), loaded.size);
}

std::string stored(const std::string& path) {
    std::string content(70000U, '\0');
    std::size_t size = 0U;
    if (filesystem::read_file(path, content.data(), content.size(), size) !=
        filesystem::ReadResult::succeeded)
        return {};
    content.resize(size);
    return content;
}

/** @brief Starts with an empty file system and settings, and loads the test records. */
std::unique_ptr<newmota::Settings> fresh_records() {
    newmota::lock_records(false);
    filesystem::unmount();
    check(format_flash() && filesystem::mount() == filesystem::MountResult::mounted, "remount");
    auto settings = std::make_unique<newmota::Settings>();
    (void)settings->load();
    for (auto* const file : {&config_file, &board_file, &values_file})
        check(load(*file).empty(), "nothing stored");
    return settings;
}

/** @brief The archive has the newest intact record of each owner and names the unusable ones. */
void test_records_in_archive() {
    auto settings = fresh_records();
    const auto entries = [&settings](const std::string& name) {
        auto files = unpack(stream(*settings, false), "records-" + name);
        check(files.erase("newmota-backup.txt") == 1U, "the text file");
        return files;
    };
    const auto text = [&settings](const std::string& name) {
        return unpack(stream(*settings, false), "text-" + name)["newmota-backup.txt"];
    };
    check(entries("none").empty() &&
              text("none").find("Unusable records: none\n") != std::string::npos,
        "no record");

    const std::string large(11000U, 'v');
    check(save(config_file, "config") && save(board_file, "board") && save(values_file, "old") &&
              save(values_file, large),
        "records of three classes");
    write_test_file(kLocalSpec.path, sealed(kLocalSpec, 1U, "local"));
    constexpr RecordSpec foreign{"", {'N', 'M', 'F', 'F'}, 7, RecordClass::config};
    write_test_file("/.newmota/foreign", sealed(foreign, 1U, "no owner"));
    write_test_file(kStaging, sealed(kConfigSpec, 9U, "left by a power cut"));
    write_test_file("/.newmota/ha_discovery.txt", "x");
    check(filesystem::ensure_directory("/.newmota/matter") == filesystem::MutationResult::succeeded,
        "folder");
    write_test_file("/.newmota/matter/secret", sealed(kConfigSpec, 9U, "secret"));
    auto files = entries("all");
    check(files.size() == 4U && files["records/a-config"] == stored(kConfigSpec.path) &&
              files["records/b-board"] == stored(kBoardSpec.path) &&
              files["records/c-values"] == stored(kValuesSecond) &&
              files["records/c-values"].size() == kRecordHeader + large.size() &&
              files["records/foreign"] == stored("/.newmota/foreign"),
        "the records as they are stored");
    check(text("all").find("Unusable records: none\n") != std::string::npos, "all are usable");
    write_test_file("/a", "a file");
    files = unpack(stream(*settings), "records-files");
    check(files.size() == 6U && files["files/a"] == "a file", "records and files");

    // Of a pair the newest intact file of this firmware.
    const auto pair = [&](const std::string& a, const std::string& b, const std::string& expected,
                          const std::string& what) {
        write_test_file(kValuesSpec.path, a);
        write_test_file(kValuesSecond, b);
        const auto found = entries(what);
        const auto record = found.find("records/c-values");
        check(record == found.end() ? expected.empty() : record->second == expected, what);
        check((text(what).find("Unusable records: c-values\n") != std::string::npos) ==
                  expected.empty(),
            what + " in the text");
    };
    auto newer_version = kValuesSpec;
    newer_version.version = 2U;
    const auto one = sealed(kValuesSpec, 1U, "one");
    const auto two = sealed(kValuesSpec, 2U, "two");
    pair(one, two, two, "b");
    pair(two, one, two, "a");
    pair(two, sealed(kValuesSpec, 2U, "twin"), two, "equal");
    pair(one, "damaged", one, "damaged-b");
    pair("damaged", one, one, "damaged-a");
    pair("damaged", "damaged", "", "damaged-both");
    pair(one, sealed(newer_version, 2U, "newer"), one, "newer-b");
    pair(sealed(newer_version, 2U, "newer"), "", "", "newer-a");
    pair(one, sealed(kValuesSpec, 2U, "!"), one, "refused-b");
    pair("", sealed(kValuesSpec, 2U, "!"), "", "refused-alone");
    // Older firmware had other files for these names; two entries would spoil the backup.
    const auto old_pair = sealed(kConfigSpec, 7U, "old");
    write_test_file("/.newmota/a-config.a", old_pair);
    write_test_file("/.newmota/a-config.b", old_pair);
    write_test_file("/.newmota/c-values", one);
    write_test_file(kValuesSpec.path, two);
    files = entries("old-files"); // It finds double names.
    check(files["records/a-config"] == stored(kConfigSpec.path) && files["records/c-values"] == two,
        "only the files of the owners");
    write_test_file(kConfigSpec.path, "");
    check(entries("old-files-alone").count("records/a-config") == 0U, "no old file in their place");

    write_test_file(kConfigSpec.path, "damaged");
    write_test_file(kValuesSpec.path, "damaged");
    const auto both = text("two");
    check(both.find("a-config") != std::string::npos && both.find("c-values") != std::string::npos,
        "two unusable records");

    // Two saves while the record is sent replace its file: the archive breaks or has one record.
    unsigned broken = 0U, whole = 0U;
    for (std::uint32_t at = 1U; at < 8U; ++at) {
        settings = fresh_records();
        check(save(values_file, "old") && save(values_file, large + "0"), "the record to send");
        const auto archive = stream(*settings, false, [&](const std::uint32_t piece) {
            if (piece == at)
                check(save(values_file, large + "1") && save(values_file, large + "2"),
                    "saves in between");
        });
        if (archive.outcome != WebOutcome::last) {
            ++broken;
            continue;
        }
        ++whole;
        const auto record = unpack(archive, "between-" + std::to_string(at))["records/c-values"];
        newmota::RecordHeader header;
        check(newmota::intact_record(
                  reinterpret_cast<const std::uint8_t*>(record.data()), record.size(), header) &&
                  record.size() == kRecordHeader + large.size() + 1U,
            "one whole record");
    }
    check(broken != 0U && whole != 0U, "saves inside and outside the record");
}

Restored give_record(const std::string& name, const std::string& record, const bool write) {
    (void)filesystem::ensure_directory("/.newmota"); // As the web service does.
    write_test_file(kStaging, record);
    newmota::lock_records(write);
    const auto result = OwnedRecord::restore(name, kStaging, write);
    check(newmota::records_locked() == write, "the lock stays until the restart");
    check(filesystem::remove(kStaging) == filesystem::MutationResult::succeeded, "remove");
    return result;
}

/** @brief Starts again: every owner has new objects and loads its record. */
void restart_owners() {
    (void)restart();
    for (auto* const file : {&config_file, &board_file, &values_file})
        (void)load(*file);
}

/** @brief A restored record gets in past the lock and is not replaced by the live values. */
void test_restore_records() {
    auto settings = fresh_records();
    const std::string totals(11000U, 't');
    check(save(config_file, "config") && save(board_file, "board") && save(values_file, totals),
        "records for the backup");
    const auto backup = unpack(stream(*settings, false), "restore-records");
    settings = fresh_records();
    for (unsigned round = 0U; round < 3U; ++round) {
        // A new device, then one with one file of the pair, then with both.
        for (unsigned saves = 0U; saves < round; ++saves)
            check(save(config_file, "live" + std::to_string(saves)) &&
                      save(values_file, "live" + std::to_string(saves)),
                "newer values");
        const auto generation = values_file.generation();
        const std::array<std::string, 3> before{
            stored(kConfigSpec.path), stored(kValuesSpec.path), stored(kValuesSecond)};
        for (const char* const name : {"a-config", "b-board", "c-values"})
            check(give_record(name, backup.at(std::string("records/") + name), false) ==
                      Restored::accepted,
                "the check");
        check(before == std::array<std::string, 3>{stored(kConfigSpec.path),
                            stored(kValuesSpec.path), stored(kValuesSecond)},
            "a check stores nothing");
        for (const char* const name : {"a-config", "b-board", "c-values"})
            check(give_record(name, backup.at(std::string("records/") + name), true) ==
                      Restored::accepted,
                "the restore");
        check(OwnedRecord::restore("c-values", "/.newmota/none", true) == Restored::failed,
            "an upload that is repeated in vain");
        // Without settings in the backup the end of the restore opens the lock again.
        newmota::lock_records(false);
        check(!save(config_file, "live") && !save(values_file, "live"),
            "the owner does not replace it before the restart");
        restart_owners();
        auto expected = totals;
        expected[0] = '-';
        check(load(config_file) == "config" && load(board_file) == "board" &&
                  load(values_file) == expected && values_file.generation() == generation + 1U,
            "the records of the backup after the restart");
        check(save(config_file, "next") && save(values_file, "next"), "saves go on");
    }

    // Records of newer firmware and damage on the device do not stop a restore.
    auto newer_version = kValuesSpec;
    newer_version.version = 2U;
    write_test_file(kValuesSpec.path, sealed(newer_version, 90U, "newer"));
    write_test_file(kValuesSecond, "damaged");
    check(load(values_file).empty() && !values_file.writable(), "closed saves");
    check(give_record("c-values", sealed(kValuesSpec, 5U, "+1"), true) == Restored::accepted,
        "restore over it");
    restart_owners();
    check(load(values_file) == "-1" && values_file.writable(), "it loads");
}

/** @brief Nothing of a record that does not fit gets into the device. */
void test_refused_records() {
    (void)fresh_records();
    check(save(config_file, "live"), "a live record");
    const auto before = stored(kConfigSpec.path);
    const auto refused = [&](const std::string& name, const std::string& record,
                             const Restored expected, const std::string& what) {
        for (const bool write : {false, true})
            check(give_record(name, record, write) == expected, what);
        std::string names;
        const auto visit = [](void* const context, const filesystem::DirectoryEntry& entry) {
            static_cast<std::string*>(context)->append(entry.name).append(" ");
            return true;
        };
        check(filesystem::list("/.newmota", visit, &names) == filesystem::DirectoryResult::listed &&
                  names == "a-config " && stored(kConfigSpec.path) == before,
            what + " stores nothing: " + names);
        newmota::lock_records(false);
        check(save(config_file, "live"), what + " leaves the saves of the owner open");
    };
    const auto intact = sealed(kConfigSpec, 5U, "content");
    for (std::size_t size = 0U; size < intact.size(); ++size)
        refused("a-config", intact.substr(0U, size), Restored::invalid, "a short record");
    refused("a-config", intact + "x", Restored::invalid, "a record with a tail");
    refused("a-config", std::string(66000U, 'x'), Restored::invalid, "a record that is too long");
    for (std::size_t offset = 0U; offset < intact.size(); ++offset) {
        auto damaged = intact;
        damaged[offset] = static_cast<char>(damaged[offset] ^ 4);
        refused("a-config", damaged, Restored::invalid, "a damaged record");
    }
    auto other = kConfigSpec;
    other.record_class = RecordClass::values;
    refused("a-config", sealed(other, 5U, "content"), Restored::invalid, "another class");
    other.record_class = RecordClass::local;
    refused("a-config", sealed(other, 5U, "content"), Restored::invalid, "a local record");
    refused("unknown", sealed(kLocalSpec, 5U, "content"), Restored::invalid, "a local one alone");
    refused("a-config", sealed(kBoardSpec, 5U, "content"), Restored::invalid, "another owner");
    refused("unknown", intact, Restored::skipped, "no owner");
    refused("d-local", intact, Restored::skipped, "the name of a local record");
    other = kConfigSpec;
    for (const auto version : {std::uint8_t{1U}, std::uint8_t{3U}}) {
        other.version = version;
        refused("a-config", sealed(other, 5U, "content"), Restored::skipped, "another version");
    }
    refused("a-config", sealed(kConfigSpec, 5U, "!"), Restored::skipped, "content of others");

    for (const char* const name :
        {"", "a/b", "../a", ".a", "a.a", "A", "a b", "a_b", "a-name-that-is-longer-than-any"})
        check(!newmota::is_record_name(name), std::string("no record name: ") + name);
    check(newmota::is_record_name("counter-total") && newmota::is_record_name("settings"), "names");
}

/** @brief A power cut at any flash access leaves the live or the restored record. */
void test_records_power_cut() {
    (void)fresh_records();
    const std::string live(9000U, 'l');
    check(save(values_file, "old") && save(values_file, live), "live values");
    const auto record = sealed(kValuesSpec, 1U, std::string(10000U, '-'));
    filesystem::unmount();
    const auto before = std::make_unique<decltype(flash)>(flash);
    unsigned kept = 0U, restored = 0U;
    for (int budget = 0; budget < 2000 && restored < 3U; ++budget) {
        flash = *before;
        restart_owners();
        power_budget = budget;
        newmota::lock_records(true);
        if (filesystem::write_file(kStaging, record.data(), record.size()) ==
            filesystem::MutationResult::succeeded)
            (void)OwnedRecord::restore("c-values", kStaging, true);
        restart_owners();
        const auto loaded = load(values_file);
        const bool done = loaded == record.substr(kRecordHeader);
        check(done || loaded == live, "live or restored values after a power cut");
        check(save(values_file, "next") && load(values_file) == "next", "saves go on");
        ++(done ? restored : kept);
        filesystem::unmount();
    }
    std::printf("web backup: %u power cuts kept the live values\n", kept);
    check(kept > 10U && restored == 3U, "power cuts before and after the record");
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
    check(settings->load() == newmota::SettingsLoadResult::defaults, "nothing stored");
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
    test_records_in_archive();
    test_restore_records();
    test_refused_records();
    test_records_power_cut();
    if (failures != 0)
        return 1;
    std::puts("web backup: ok");
    return 0;
}
