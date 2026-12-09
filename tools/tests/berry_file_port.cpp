/*
  berry_file_port.cpp - host tests for Berry file reads and writes, .next members, the extension
  boot load and commands, and the file browser rename on LittleFS

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "core/storage/filesystem.h"
#include "core/system/boot_guard.h"
#include "newmota/log.h"
#include "newmota/platform/block_device.h"
#include "services/berry/berry_port.h"
#include "services/berry/berry_service.h"
#include "services/berry/extensions.h"
#include "services/web/web_filesystem_path.h"
#include "support/tamp.h"
#include "support/text.h"

extern "C" {
#include "be_sys.h"
#include "lfs.h"
#include "tamp/compressor.h"
}

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::uint32_t kBlockSize = 4096U;
constexpr std::uint32_t kBlockCount = 32U;
constexpr std::uint32_t kPageSize = 128U;

std::array<std::uint8_t, kBlockSize * kBlockCount> flash{};
int failures = 0;

void check(const bool condition, const char* const what) {
    if (!condition) {
        std::fprintf(stderr, "berry file port: %s\n", what);
        ++failures;
    }
}

bool flash_read(
    const void*, const std::uint32_t offset, void* const buffer, const std::size_t size) {
    std::memcpy(buffer, flash.data() + offset, size);
    return true;
}

bool flash_program(
    const void*, const std::uint32_t offset, const void* const buffer, const std::size_t size) {
    std::memcpy(flash.data() + offset, buffer, size);
    return true;
}

bool flash_erase(const void*, const std::uint32_t offset, const std::size_t size) {
    std::memset(flash.data() + offset, 0xFF, size);
    return true;
}

bool flash_sync(const void*) {
    return true;
}

int lfs_flash_read(const lfs_config*, const lfs_block_t block, const lfs_off_t offset,
    void* const buffer, const lfs_size_t size) {
    return flash_read(nullptr, block * kBlockSize + offset, buffer, size) ? 0 : LFS_ERR_IO;
}

int lfs_flash_program(const lfs_config*, const lfs_block_t block, const lfs_off_t offset,
    const void* const buffer, const lfs_size_t size) {
    return flash_program(nullptr, block * kBlockSize + offset, buffer, size) ? 0 : LFS_ERR_IO;
}

int lfs_flash_erase(const lfs_config*, const lfs_block_t block) {
    return flash_erase(nullptr, block * kBlockSize, kBlockSize) ? 0 : LFS_ERR_IO;
}

int lfs_flash_sync(const lfs_config*) {
    return 0;
}

/** @brief The LittleFS configuration of the test flash, for direct access. */
lfs_config& raw_config() {
    static std::array<std::uint8_t, 512U> read_buffer{}, program_buffer{};
    static std::array<std::uint8_t, 128U> lookahead_buffer{};
    static lfs_config config{};
    config.read = lfs_flash_read;
    config.prog = lfs_flash_program;
    config.erase = lfs_flash_erase;
    config.sync = lfs_flash_sync;
    config.read_size = kPageSize;
    config.prog_size = kPageSize;
    config.block_size = kBlockSize;
    config.block_count = kBlockCount;
    config.block_cycles = 512;
    config.cache_size = 512U;
    config.lookahead_size = 128U;
    config.read_buffer = read_buffer.data(); // The host LittleFS has no malloc, as on ESP.
    config.prog_buffer = program_buffer.data();
    config.lookahead_buffer = lookahead_buffer.data();
    config.disk_version = 0x00020000U;
    return config;
}

/** @brief Formats the flash image as the factory image tool does before the first mount. */
bool format_flash() {
    flash.fill(0xFF);
    lfs_t filesystem{};
    return lfs_format(&filesystem, &raw_config()) == LFS_ERR_OK;
}

/** @brief Writes a file through LittleFS itself, for a name longer than the filesystem's paths. */
void write_raw_file(const char* const path, const std::string_view content) {
    newmota::filesystem::unmount();
    static std::array<std::uint8_t, 512U> file_buffer{};
    lfs_file_config file_config{};
    file_config.buffer = file_buffer.data();
    lfs_t filesystem{};
    lfs_file_t file{};
    bool written = lfs_mount(&filesystem, &raw_config()) == LFS_ERR_OK;
    if (written) {
        written = lfs_file_opencfg(&filesystem, &file, path,
                      LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC, &file_config) == LFS_ERR_OK;
        if (written) {
            written = lfs_file_write(&filesystem, &file, content.data(),
                          static_cast<lfs_size_t>(content.size())) ==
                      static_cast<lfs_ssize_t>(content.size());
            written = lfs_file_close(&filesystem, &file) == LFS_ERR_OK && written;
        }
        written = lfs_unmount(&filesystem) == LFS_ERR_OK && written;
    }
    check(written, "write a raw test file");
    check(newmota::filesystem::mount() == newmota::filesystem::MountResult::mounted, "remount");
}

void write_test_file(const std::string_view path, const std::string_view content) {
    check(newmota::filesystem::write_file(path, content.data(), content.size()) ==
              newmota::filesystem::MutationResult::succeeded,
        "write a test file");
}

/** @brief Reads as Berry's file.read() without a size: size minus position, then fread. */
std::string read_rest(void* const handle) {
    const std::size_t size = be_fsize(handle) - static_cast<std::size_t>(be_ftell(handle));
    std::string text(size, '\0');
    text.resize(be_fread(handle, text.data(), size));
    return text;
}

/** @brief Reads as Berry's file.readline(): fgets in steps of 100 until a newline or the end. */
std::string read_line(void* const handle) {
    constexpr int kStep = 100;
    std::size_t position = 0U, size = kStep;
    auto* buffer = static_cast<char*>(std::malloc(size));
    char* result = be_fgets(handle, buffer, kStep);
    while (result != nullptr) {
        position += std::strlen(buffer + position);
        if (position == 0U || buffer[position - 1U] == '\n') {
            break;
        }
        buffer = static_cast<char*>(std::realloc(buffer, size + kStep));
        result = be_fgets(handle, buffer + position, kStep);
        size += kStep;
    }
    std::string line(buffer, position);
    std::free(buffer);
    return line;
}

void test_lines() {
    write_test_file("/lines.txt", "a\nbb\n\nccc");
    void* const handle = be_fopen("/lines.txt", "r");
    check(handle != nullptr, "open lines");
    check(read_line(handle) == "a\n", "first line");
    check(be_ftell(handle) == 2, "position after the first line");
    check(read_line(handle) == "bb\n", "second line");
    check(read_line(handle) == "\n", "empty line");
    check(read_line(handle) == "ccc\n", "last line without newline gets one, as Tasmota");
    check(read_line(handle).empty(), "end of file");
    check(be_fclose(handle) == 0, "close lines");
}

void test_long_lines() {
    const std::string long_line = std::string(250, 'x') + "\n";
    const std::string exact_line = std::string(99, 'z') + "\n";
    write_test_file("/long.txt", long_line + exact_line + "y\n");
    void* const handle = be_fopen("/long.txt", "r");
    check(read_line(handle) == long_line, "line longer than one fgets step");
    check(read_line(handle) == exact_line, "line filling one fgets step exactly");
    check(read_line(handle) == "y\n", "line after the long ones");
    check(read_line(handle).empty(), "end of long file");
    (void)be_fclose(handle);
}

void test_read_seek_tell_size() {
    const std::string content = "0123456789";
    write_test_file("/data.bin", content);
    void* const handle = be_fopen("/data.bin", "rb");
    check(be_fsize(handle) == content.size(), "size");
    check(be_ftell(handle) == 0, "initial position");
    check(read_rest(handle) == content, "read without size returns the whole file");
    check(be_ftell(handle) == 10, "position at the end");
    check(read_rest(handle).empty(), "read at the end returns nothing");
    check(be_fseek(handle, 3) == 0, "seek");
    check(be_ftell(handle) == 3, "position after seek");
    std::array<char, 2> pair{};
    check(be_fread(handle, pair.data(), pair.size()) == 2U && pair[0] == '3' && pair[1] == '4',
        "read after seek");
    check(read_rest(handle) == "56789", "read without size returns the rest");
    check(be_fseek(handle, -1) == -1, "negative seek fails");
    check(be_fseek(handle, 0) == 0 && read_line(handle) == content + "\n", "readline after rewind");
    (void)be_fclose(handle);
}

void test_empty_and_missing() {
    write_test_file("/empty.txt", "");
    void* const handle = be_fopen("/empty.txt", "r");
    check(be_fsize(handle) == 0U, "empty size");
    check(read_rest(handle).empty(), "empty read");
    std::array<char, 8> buffer{};
    check(be_fgets(handle, buffer.data(), static_cast<int>(buffer.size())) == nullptr,
        "fgets at the end of an empty file");
    (void)be_fclose(handle);

    write_test_file("/short.txt", "ab\n");
    void* const short_handle = be_fopen("/short.txt", "r");
    check(be_fgets(short_handle, buffer.data(), 2) == nullptr, "fgets needs a size above 2");
    (void)be_fclose(short_handle);

    check(be_fopen("/missing.txt", "r") == nullptr, "missing file");
    check(newmota::berry_file_open_result() == newmota::BerryFileOpenResult::not_found,
        "missing file result");
}

/** @brief Reads as load() and compile(path, "file"): be_loadmode checks for bytecode with a 3-byte
 * read, then the parser reads 256-byte chunks until fread returns 0. */
std::string load_source(const char* const path) {
    void* const check_handle = be_fopen(path, "rb");
    if (check_handle == nullptr) {
        return "(cannot open)";
    }
    std::array<char, 256> chunk{};
    (void)be_fread(check_handle, chunk.data(), 3U);
    (void)be_fclose(check_handle);
    void* const handle = be_fopen(path, "r");
    std::string text;
    for (std::size_t read = 0U; (read = be_fread(handle, chunk.data(), chunk.size())) != 0U;) {
        text.append(chunk.data(), read);
    }
    (void)be_fclose(handle);
    return text;
}

struct TestMember final {
    std::string name, data;
    bool tamp;
    std::uint16_t window_bits = 10U;
    long raw_size_error = 0; /**< Added to the raw_size written to the index. */
};

std::string tamp_stream(const std::string& raw, const std::uint16_t window_bits) {
    std::vector<unsigned char> window(std::size_t{1U} << window_bits);
    TampConf conf{};
    conf.window = window_bits & 0xFU;
    conf.literal = 8U;
    conf.extended = 1U;
    TampCompressor compressor{};
    std::string stream(raw.size() * 2U + 64U, '\0');
    std::size_t written = 0U, consumed = 0U;
    check(tamp_compressor_init(&compressor, &conf, window.data()) == TAMP_OK &&
              tamp_compressor_compress_and_flush(&compressor,
                  reinterpret_cast<unsigned char*>(stream.data()), stream.size(), &written,
                  reinterpret_cast<const unsigned char*>(raw.data()), raw.size(), &consumed,
                  false) == TAMP_OK &&
              consumed == raw.size(),
        "compress a test member");
    stream.resize(written);
    return stream;
}

void append_u32(std::string& out, const std::size_t value) {
    for (unsigned shift = 0U; shift < 32U; shift += 8U) {
        out.push_back(static_cast<char>((value >> shift) & 0xFFU));
    }
}

/** @brief Writes a package in the ext_pack.py layout. */
void write_package(const std::string_view path, const std::vector<TestMember>& members) {
    std::size_t offset = 6U;
    for (const auto& member : members) {
        offset += 14U + member.name.size();
    }
    std::string package = "NXT1", payloads;
    package.push_back(static_cast<char>(members.size() & 0xFFU));
    package.push_back(static_cast<char>(members.size() >> 8U));
    for (const auto& member : members) {
        const std::string payload =
            member.tamp ? tamp_stream(member.data, member.window_bits) : member.data;
        append_u32(package, offset + payloads.size());
        append_u32(package, payload.size());
        append_u32(package, static_cast<std::size_t>(
                                static_cast<long>(member.data.size()) + member.raw_size_error));
        package.push_back(member.tamp ? '\1' : '\0');
        package.push_back(static_cast<char>(member.name.size()));
        package += member.name;
        payloads += payload;
    }
    write_test_file(path, package + payloads);
}

void test_package() {
    std::string source, lines;
    for (int index = 0; index < 60; ++index) {
        source += "var value_" + std::to_string(index) + " = " + std::to_string(index * index) +
                  "   # a comment that repeats\n";
        lines += "{\"effect\":" + std::to_string(index) + "}\n";
    }
    lines += std::string(250, 'l') + "\n" + "last";
    const std::string stored = "0123456789\nstored";
    check(newmota::filesystem::ensure_directory("/ext") ==
              newmota::filesystem::MutationResult::succeeded,
        "create /ext");
    write_package("/ext/demo.next", {{"demo.be", source, true}, {"effects.jsonl", lines, true},
                                        {"raw.bin", stored, false}, {"empty", "", false}});
    check(tamp_stream(source, 10U).size() < source.size(), "the source member compresses");

    check(load_source("/ext/demo.next/demo.be") == source, "load a Tamp member");
    check(load_source("/ext/demo.next/raw.bin") == stored, "load a stored member");

    void* handle = be_fopen("/ext/demo.next/effects.jsonl", "r");
    check(handle != nullptr && be_fsize(handle) == lines.size(), "Tamp member size is raw_size");
    check(read_line(handle) == "{\"effect\":0}\n", "readline on a Tamp member");
    check(be_ftell(handle) == 13, "position after a Tamp line");
    check(be_fseek(handle, 3) == -1, "a Tamp member does not seek forward");
    for (int index = 1; index < 60; ++index) {
        (void)read_line(handle);
    }
    check(read_line(handle) == std::string(250, 'l') + "\n", "long line of a Tamp member");
    check(read_line(handle) == "last\n", "last Tamp line without newline gets one");
    check(read_line(handle).empty(), "end of a Tamp member");
    check(be_fseek(handle, 0) == 0 && read_rest(handle) == lines, "rewind and read a Tamp member");
    check(read_rest(handle).empty(), "read at the end of a Tamp member");
    check(be_fclose(handle) == 0, "close a Tamp member");

    handle = be_fopen("/ext/demo.next/raw.bin", "rb");
    check(be_fsize(handle) == stored.size(), "stored member size");
    check(be_fseek(handle, 3) == 0 && be_ftell(handle) == 3, "seek a stored member");
    check(read_line(handle) == "3456789\n", "readline on a stored member");
    check(read_rest(handle) == "stored", "read the rest of a stored member");
    check(be_fseek(handle, 18) == -1, "seek past a stored member");
    check(be_fclose(handle) == 0, "close a stored member");

    handle = be_fopen("/ext/demo.next/empty", "r");
    check(handle != nullptr && be_fsize(handle) == 0U && read_rest(handle).empty(), "empty member");
    (void)be_fclose(handle);

    check(be_fopen("/ext/demo.next/missing", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::not_found,
        "missing member");
    check(be_fopen("/ext/demo.next/", "r") == nullptr, "empty member name");
    check(be_fopen("/ext/none.next/demo.be", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::not_found,
        "missing package");
    check(be_fopen("/ext/demo.next/raw.bin/x", "r") == nullptr, "member names are flat");
    check(be_fopen("/lines.txt/raw.bin", "r") == nullptr, "a plain file is no package");
    check(newmota::filesystem::ensure_directory("/data.next") ==
              newmota::filesystem::MutationResult::succeeded,
        "create /data.next");
    write_test_file("/data.next/plain.txt", "plain\n");
    handle = be_fopen("/data.next/plain.txt", "r");
    check(handle != nullptr && read_line(handle) == "plain\n", "packages are only read in /ext");
    (void)be_fclose(handle);
}

void test_package_rejects() {
    const std::string text(400, 'x');
    write_package("/ext/window.next", {{"window.be", text, true, 11U}});
    check(be_fopen("/ext/window.next/window.be", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::failed,
        "a window above 10 bits is rejected");

    write_package("/ext/short.next", {{"short.be", text, true, 10U, 1}});
    check(be_fopen("/ext/short.next/short.be", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::failed,
        "a stream ending before raw_size fails the open");
    write_package("/ext/long.next", {{"long.be", text, true, 10U, -1}});
    check(be_fopen("/ext/long.next/long.be", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::failed,
        "a stream running past raw_size fails the open");

    write_package("/ext/stored.next", {{"stored.be", text, false, 10U, -1}});
    check(be_fopen("/ext/stored.next/stored.be", "r") == nullptr,
        "a stored member whose raw_size differs is rejected");

    write_test_file("/ext/magic.next", "NXT0\1\0");
    check(be_fopen("/ext/magic.next/a.be", "r") == nullptr, "a wrong magic is rejected");
}

std::vector<std::string> started; ///< "id main class" of each start_extension() call.
std::vector<std::string> running; ///< IDs the stubbed Extensions instance holds.
std::vector<std::string> logs;    ///< Every AddLog() line.
newmota::platform::FastRestartInfo fast_restart{}; ///< What the boot guard begins with.
std::uint32_t retained_word{};                     ///< The platform's retained marker word.
std::uint32_t retained_writes{};                   ///< Stores into it.
std::uint32_t marker_in_call{};                    ///< The word while the last start or stop ran.
newmota::platform::RestartReason restart_cause{newmota::platform::RestartReason::power_on};

/** @brief Counts the log lines equal to @p line. */
std::size_t log_count(const std::string_view line) {
    std::size_t count = 0U;
    for (const auto& logged : logs) {
        count += logged == line ? 1U : 0U;
    }
    return count;
}

/** @brief A manifest line for @p id padded to @p size bytes, without a line end. */
std::string manifest_of_size(const std::string_view id, const std::size_t size) {
    std::string line = R"(#@ extension:{"id":")" + std::string{id} + R"(","api":1,"class":"C_)" +
                       std::string{id} + R"(","pad":")";
    line.append(size - line.size() - 2U, ' ');
    return line + "\"}";
}

void test_extension_manifest() {
    using newmota::ExtensionManifestResult;
    std::array<char, 16> name{};
    std::array<newmota::support::JsonToken, newmota::kExtensionManifestTokens> tokens{};
    const auto parse = [&name, &tokens](const std::string_view line) {
        return newmota::parse_extension_manifest(
            line, "scd41", name.data(), name.size(), tokens.data());
    };
    check(parse(R"(#@ extension:{"id":"scd41","version":3,"api":1,"class":"SCD41"})") ==
                  ExtensionManifestResult::valid &&
              std::string_view{name.data()} == "SCD41",
        "valid manifest");
    check(parse(R"(#@ extension:{"class":"X","api":1,"id":"scd41","more":[1,{"a":2}]})") ==
              ExtensionManifestResult::valid,
        "members in any order and unknown members");
    check(parse(R"(# extension:{"id":"scd41","api":1,"class":"X"})") ==
              ExtensionManifestResult::missing,
        "no manifest prefix");
    check(parse("") == ExtensionManifestResult::missing, "empty first line");
    check(parse(R"(#@ extension:{"id":"scd41","api":1,"class":"X")") ==
              ExtensionManifestResult::invalid,
        "unterminated JSON");
    check(parse(R"(#@ extension:["scd41"])") == ExtensionManifestResult::invalid, "not an object");
    check(parse(R"(#@ extension:{"id":"scd41","api":1})") == ExtensionManifestResult::invalid,
        "class missing");
    check(parse(R"(#@ extension:{"id":"scd41","api":1,"class":""})") ==
              ExtensionManifestResult::invalid,
        "empty class");
    check(parse(R"(#@ extension:{"id":"scd41","api":1,"class":"ClassNameTooLong"})") ==
              ExtensionManifestResult::invalid,
        "class longer than its buffer");
    check(parse(R"(#@ extension:{"id":"scd41","api":"1","class":"X"})") ==
              ExtensionManifestResult::invalid,
        "api as a string");
    check(parse(R"(#@ extension:{"id":7,"api":1,"class":"X"})") == ExtensionManifestResult::invalid,
        "id as a number");
    check(parse(R"(#@ extension:{"id":"scd40","api":1,"class":"X"})") ==
              ExtensionManifestResult::id_mismatch,
        "id differs from the file name");
    check(parse(R"(#@ extension:{"id":"scd41","api":2,"class":"X"})") ==
              ExtensionManifestResult::api_mismatch,
        "unsupported api");
}

void test_extension_ids() {
    check(newmota::extension_id("scd41.be") == "scd41", "id of a .be file");
    check(newmota::extension_id("wled.next") == "wled", "id of a package");
    check(newmota::extension_id("scd41.be_").empty(), "a disabled file is skipped");
    check(newmota::extension_id("wled.next_").empty(), "a disabled package is skipped");
    check(newmota::extension_id("scd41.json").empty(), "settings are skipped");
    check(newmota::extension_id(".be").empty(), "no empty id");
}

/** @brief Main file text with a manifest for @p id. */
std::string extension_source(const std::string_view id, const std::string_view api = "1") {
    return R"(#@ extension:{"id":")" + std::string{id} + R"(","version":1,"api":)" +
           std::string{api} + R"(,"class":"C_)" + std::string{id} + "\"}\nclass C_" +
           std::string{id} + "\nend\n";
}

/** @brief Runs after test_package(), whose packages in /ext fail or lack a manifest. */
void test_extension_boot() {
    write_test_file("/ext/b.be", extension_source("b"));
    write_package("/ext/a.next", {{"a.be", extension_source("a"), true}, {"x.be", "", false}});
    write_test_file("/ext/c.be_", extension_source("c"));
    write_test_file("/ext/c.json", "{}");
    write_test_file("/ext/d.be", extension_source("other"));
    write_test_file("/ext/e.be", extension_source("e", "2"));
    write_test_file("/ext/f.be", "class F\nend\n");
    write_test_file("/ext/g.be",
        "#@ extension:{\"id\":\"g\",\"api\":1,\"class\":\"G\"," + std::string(1100, ' ') + "}\n");
    std::string crlf = extension_source("h");
    crlf.insert(crlf.find('\n'), "\r");
    write_test_file("/ext/h.be", crlf);
    write_package("/ext/i.next", {{"other.be", extension_source("i"), false}});
    check(newmota::filesystem::ensure_directory("/ext/j.be") ==
              newmota::filesystem::MutationResult::succeeded,
        "create a directory named like an extension");
    write_test_file("/ext/k.be", manifest_of_size("k", 1024U));
    write_test_file("/ext/l.be", manifest_of_size("l", 1024U) + "\r\nclass C_l\nend\n");
    write_test_file("/ext/m.be", manifest_of_size("m", 1025U));
    write_test_file("/ext/n.be", manifest_of_size("n", 1025U) + "\nclass C_n\nend\n");
    const std::string long_id(200U, 'z');
    write_raw_file(("/ext/" + long_id + ".be").c_str(), extension_source(long_id));

    logs.clear();
    newmota::BerryService berry;
    newmota::ExtensionService extensions{berry};
    extensions.poll();
    const std::vector<std::string> expected{"a /ext/a.next/a.be C_a", "b /ext/b.be C_b",
        "h /ext/h.be C_h", "k /ext/k.be C_k", "l /ext/l.be C_l"};
    check(started == expected, "extensions start in name order; the others are skipped");
    check(log_count("EXT: m: manifest longer than 1 KiB") == 1U &&
              log_count("EXT: n: manifest longer than 1 KiB") == 1U,
        "a manifest line over 1024 bytes is rejected");
    check(log_count("EXT: " + long_id + ": name too long") == 1U,
        "a name too long for the buffers is logged once");
    extensions.poll();
    check(started.size() == expected.size(), "the boot load runs once");
}

/** @brief Extensions skip a boot loop as autoexec.be, but not a count that is not retained. */
void test_extension_boot_loop() {
    newmota::BerryService berry;
    started.clear();
    logs.clear();
    fast_restart = {newmota::kBootLoopReducedCount, true};
    newmota::boot_guard().begin(0U);
    newmota::ExtensionService skipped{berry};
    skipped.poll();
    check(started.empty() && log_count("EXT: extensions skipped after 4 fast boots") == 1U,
        "a boot loop skips the extensions");

    fast_restart = {newmota::kBootLoopSafebootCount, false};
    newmota::boot_guard().begin(0U);
    running.clear(); // a new VM: nothing runs
    newmota::ExtensionService unretained{berry};
    unretained.poll();
    check(started.size() == 5U, "extensions start without a retained boot count");

    fast_restart = {newmota::kBootLoopReducedCount - 1U, true};
    newmota::boot_guard().begin(0U);
    started.clear();
    running.clear();
    newmota::ExtensionService below{berry};
    below.poll();
    check(started.size() == 5U, "extensions start below the boot-loop count");
}

/** @brief Runs one command through dispatch_extensions() and returns its response. */
std::string run_command(newmota::BerryService& berry, const std::string_view name,
    const std::string_view payload, newmota::CommandStatus& status, const bool has_index = false) {
    std::string response;
    newmota::CommandOutput output{[](void* const context, const std::string_view text) {
                                      static_cast<std::string*>(context)->append(text);
                                      return true;
                                  },
        &response};
    const newmota::CommandRequest request{
        newmota::CommandSource::serial, name, payload, 1U, has_index, !payload.empty()};
    status = newmota::dispatch_extensions(request, berry, output);
    return response;
}

/** @brief ExtStart, ExtStop and Ext; disabling and enabling are renames. Runs after
 * test_extension_boot(), whose files stay in /ext.
 */
void test_extension_commands() {
    using newmota::CommandStatus;
    newmota::BerryService berry;
    CommandStatus status{};
    started.clear();
    running.clear();
    logs.clear();
    const auto command = [&berry, &status](const std::string_view name,
                             const std::string_view payload, const bool has_index = false) {
        return run_command(berry, name, payload, status, has_index);
    };

    check(command("ExtStart", "b") == R"({"ExtStart":{"Id":"b","Result":"Started"}})" &&
              status == CommandStatus::handled && started.back() == "b /ext/b.be C_b" &&
              log_count("EXT: starting b") == 1U,
        "ExtStart starts a .be extension");
    check(command("extstart", " a ") == R"({"ExtStart":{"Id":"a","Result":"Started"}})" &&
              started.back() == "a /ext/a.next/a.be C_a",
        "ExtStart starts a package, the name without regard to case");
    check(command("ExtStart", "b") == R"({"ExtStart":{"Id":"b","Error":"already started"}})" &&
              status == CommandStatus::failed,
        "a running extension is not started twice");
    check(command("ExtStart", "c") == R"({"ExtStart":{"Id":"c","Error":"disabled"}})" &&
              status == CommandStatus::failed,
        "a disabled extension does not start");
    check(command("ExtStart", "zz") == R"({"ExtStart":{"Id":"zz","Error":"not found"}})",
        "a missing extension is reported");
    check(command("ExtStart", "d") ==
              R"({"ExtStart":{"Id":"d","Error":"manifest id differs from the file name"}})",
        "ExtStart checks the manifest as the boot load");
    check(command("ExtStart", "j") == R"({"ExtStart":{"Id":"j","Error":"not found"}})",
        "a directory named like an extension is not one");
    check(command("ExtStop", "b") == R"({"ExtStop":{"Id":"b","Result":"Stopped"}})" &&
              status == CommandStatus::handled && log_count("EXT: stopping b") == 1U,
        "ExtStop stops a running extension");
    check(command("ExtStop", "b") == R"({"ExtStop":{"Id":"b","Error":"not running"}})" &&
              status == CommandStatus::failed,
        "a stopped extension cannot be stopped again");
    check(command("ExtStart", "b") == R"({"ExtStart":{"Id":"b","Result":"Started"}})",
        "a stopped extension starts again without a restart");

    // Disabling renames the file and does not stop it, as in Tasmota.
    check(newmota::filesystem::rename("/ext/b.be", "/ext/b.be_") ==
              newmota::filesystem::MutationResult::succeeded,
        "disable by rename");
    check(command("Ext", "") ==
                  R"({"Ext":{"Running":["a","b"],"Stopped":["h","k","l"],"Disabled":["b","c"]}})" &&
              status == CommandStatus::handled,
        "Ext lists running, stopped and disabled extensions");
    check(command("ExtStop", "b") == R"({"ExtStop":{"Id":"b","Result":"Stopped"}})",
        "a disabled extension that runs can be stopped");
    check(command("ExtStart", "b") == R"({"ExtStart":{"Id":"b","Error":"disabled"}})",
        "a disabled extension cannot be started");
    started.clear();
    newmota::ExtensionService boot{berry};
    boot.poll();
    const std::vector<std::string> booted{"h /ext/h.be C_h", "k /ext/k.be C_k", "l /ext/l.be C_l"};
    check(started == booted, "the boot load skips the disabled extension");
    check(log_count("EXT: starting a") == 1U,
        "the boot load skips an extension ExtStart started before it, without a log line");
    check(newmota::filesystem::rename("/ext/b.be_", "/ext/b.be") ==
              newmota::filesystem::MutationResult::succeeded,
        "enable by rename");
    check(command("ExtStart", "b") == R"({"ExtStart":{"Id":"b","Result":"Started"}})",
        "an enabled extension starts again");

    command("ExtStart", "");
    check(status == CommandStatus::invalid, "ExtStart needs an ID");
    command("ExtStop", "?");
    check(status == CommandStatus::invalid, "ExtStop needs an ID");
    command("ExtStart", "../b");
    check(status == CommandStatus::invalid, "an ID cannot name a path");
    command("ExtStart", "b", true);
    check(status == CommandStatus::invalid, "the commands take no index");
    command("Ext", "b");
    check(status == CommandStatus::invalid, "Ext is a query");
    check(command("ExtStart", std::string(186U, 'y')) ==
              R"({"ExtStart":{"Id":")" + std::string(186U, 'y') + R"(","Error":"name too long"}})",
        "an ID too long for a path is reported");
    command("ExtStop", std::string(192U, 'y'));
    check(status == CommandStatus::invalid, "an ID longer than any path is refused");
    command("Extension", "b");
    check(status == CommandStatus::unknown, "other commands are not taken");

    const auto kept = running;
    running.assign(100U, std::string(10U, 'r'));
    check(command("Ext", "") == R"({"Ext":{"Error":"response too long"}})" &&
              status == CommandStatus::failed,
        "a list longer than a command response is an error, not truncated JSON");
    running = kept;
}

/** @brief The retained crash marker: held while an extension starts or stops, named after a panic
 * or watchdog reset only. Runs after test_extension_commands(), whose files stay in /ext.
 */
void test_extension_markers() {
    using newmota::CommandStatus;
    using newmota::extension_marker;
    using newmota::ExtensionMarkerScope;
    using newmota::platform::RestartReason;
    check(extension_marker("") == 2166136261U && extension_marker("a") == 0xe40c292cU,
        "the marker is the FNV-1a hash of the ID");
    check(extension_marker("h") != extension_marker("k") && extension_marker("h") != 0U,
        "IDs have their own nonzero markers");

    restart_cause = RestartReason::power_on;
    newmota::begin_extension_markers();
    retained_writes = 0U;
    {
        const ExtensionMarkerScope outer{extension_marker("h")};
        {
            const ExtensionMarkerScope inner{extension_marker("k")};
            check(retained_word == extension_marker("k"), "an inner call holds its own marker");
        }
        check(retained_word == extension_marker("h"), "the outer marker comes back");
        const ExtensionMarkerScope same{extension_marker("h")};
    }
    check(retained_word == 0U && retained_writes == 4U,
        "the word is cleared after the call and written only when it changes");

    newmota::BerryService berry;
    CommandStatus status{};
    const auto command = [&berry, &status](
                             const std::string_view name, const std::string_view payload) {
        return run_command(berry, name, payload, status);
    };
    started.clear();
    running.clear();
    check(command("ExtStart", "h") == R"({"ExtStart":{"Id":"h","Result":"Started"}})" &&
              marker_in_call == extension_marker("h") && retained_word == 0U,
        "ExtStart holds the marker while the extension loads");
    check(command("ExtStop", "h") == R"({"ExtStop":{"Id":"h","Result":"Stopped"}})" &&
              marker_in_call == extension_marker("h") && retained_word == 0U,
        "ExtStop holds the marker while unload() runs");
    check(command("ExtStart", "d") ==
                  R"({"ExtStart":{"Id":"d","Error":"manifest id differs from the file name"}})" &&
              retained_word == 0U,
        "a failed start clears the marker");
    check(command("Ext", "").find("LastActive") == std::string::npos,
        "no LastActive without a marker from the previous run");

    // The boot load holds each extension's marker as it starts.
    newmota::ExtensionService loader{berry};
    marker_in_call = 0U;
    loader.poll();
    check(marker_in_call == extension_marker("l") && retained_word == 0U,
        "the boot load holds the marker of the extension it starts");

    const auto boot = [&berry](const std::uint32_t word, const RestartReason reason) {
        retained_word = word;
        restart_cause = reason;
        newmota::begin_extension_markers();
        check(retained_word == 0U, "the boot takes the marker and clears it");
        logs.clear();
        running.clear();
        newmota::ExtensionService extensions{berry};
        extensions.poll();
    };
    boot(extension_marker("h"), RestartReason::panic);
    check(log_count("EXT: last active before Panic: h") == 1U,
        "the boot logs the extension last active before a panic");
    const auto answer = command("Ext", "");
    const std::string tail = R"(,"LastActive":"h"}})";
    check(status == CommandStatus::handled && answer.size() > tail.size() &&
              answer.substr(answer.size() - tail.size()) == tail,
        "Ext names it as LastActive");
    boot(extension_marker("c"), RestartReason::watchdog);
    check(log_count("EXT: last active before Watchdog: c") == 1U &&
              command("Ext", "").find(R"("LastActive":"c")") != std::string::npos,
        "a disabled extension is named after a watchdog reset");
    boot(extension_marker("h"), RestartReason::software);
    check(logs.end() == std::find_if(logs.begin(), logs.end(),
                            [](const std::string& line) {
                                return line.find("last active") != std::string::npos;
                            }) &&
              command("Ext", "").find("LastActive") == std::string::npos,
        "a normal restart shows nothing");
    boot(extension_marker("h"), RestartReason::unknown);
    check(command("Ext", "").find("LastActive") == std::string::npos,
        "a reset of unknown cause shows nothing");
    boot(extension_marker("zz"), RestartReason::panic);
    check(log_count("EXT: last active before Panic: zz") == 0U &&
              command("Ext", "").find("LastActive") == std::string::npos,
        "a marker no file in /ext matches shows nothing");
    restart_cause = RestartReason::power_on;
    newmota::begin_extension_markers();

    std::string response;
    newmota::CommandOutput output{[](void* const context, const std::string_view text) {
                                      static_cast<std::string*>(context)->append(text);
                                      return true;
                                  },
        &response};
    check(newmota::write_extension_list(output, R"({"Running":[]})", R"(q"x)") &&
              response == R"({"Ext":{"Running":[],"LastActive":"q\"x"}})",
        "LastActive is the last member, escaped");
    response.clear();
    const std::string full = R"({"Running":[")" + std::string(1000U, 'r') + R"("]})";
    check(full.size() == 1016U && newmota::write_extension_list(output, full, "h") &&
              response == R"({"Ext":)" + full + "}",
        "a list that fits only without LastActive is written without it");
    response.clear();
    check(!newmota::write_extension_list(output, full + " ", "h") && response.empty(),
        "a list too long by itself is refused, nothing written");
}

/** @brief The size of the file at @p path, 0 when there is none. */
std::uint32_t file_size(const std::string_view path) {
    newmota::filesystem::EntryType type{};
    std::uint32_t size{};
    return newmota::filesystem::stat(path, type, size) ==
                       newmota::filesystem::ReadResult::succeeded &&
                   type == newmota::filesystem::EntryType::file
               ? size
               : 0U;
}

/** @brief Reads a whole file back, or "<missing>". */
std::string file_content(const std::string_view path) {
    std::array<char, 256> buffer{};
    std::size_t size = 0U;
    return newmota::filesystem::read_file(path, buffer.data(), buffer.size(), size) ==
                   newmota::filesystem::ReadResult::succeeded
               ? std::string(buffer.data(), size)
               : std::string{"<missing>"};
}

/** @brief Writes all of @p text as Berry's file.write() does; true when all of it was taken. */
bool write_text(void* const handle, const std::string_view text) {
    return be_fwrite(handle, text.data(), text.size()) == text.size();
}

/** @brief Berry writes with Tasmota's open() modes anywhere but into a package, and a handle
 * used against its mode fails instead of reaching LittleFS's asserts.
 */
void test_writes() {
    void* handle = be_fopen("/w.txt", "w");
    check(handle != nullptr && write_text(handle, "hello ") && write_text(handle, "world") &&
              be_fflush(handle) == 0,
        "w writes and flushes");
    check(file_content("/w.txt") == "hello world", "a flush commits");
    check(be_fread(handle, std::array<char, 4>{}.data(), 4U) == 0U, "w does not read");
    check(be_fclose(handle) == 0, "close a writer");
    handle = be_fopen("/w.txt", "wb");
    check(handle != nullptr && write_text(handle, "new") && be_fclose(handle) == 0 &&
              file_content("/w.txt") == "new",
        "w empties the file");

    handle = be_fopen("/w.txt", "a");
    check(handle != nullptr && be_fseek(handle, 0) == 0 && write_text(handle, "+1") &&
              be_fclose(handle) == 0 && file_content("/w.txt") == "new+1",
        "a writes at the end even after a seek");
    handle = be_fopen("/a.txt", "a+");
    check(handle != nullptr && write_text(handle, "abc") && be_fseek(handle, 0) == 0 &&
              read_rest(handle) == "abc" && be_fclose(handle) == 0,
        "a+ creates, writes and reads");

    handle = be_fopen("/w.txt", "r+");
    check(handle != nullptr && be_fseek(handle, 1) == 0 && write_text(handle, "EW") &&
              be_fseek(handle, 0) == 0 && read_rest(handle) == "nEW+1" && be_fclose(handle) == 0 &&
              file_content("/w.txt") == "nEW+1",
        "r+ overwrites in place and reads");
    check(be_fopen("/none.txt", "r+") == nullptr && file_content("/none.txt") == "<missing>",
        "r+ does not create");
    handle = be_fopen("/w.txt", "w+");
    check(handle != nullptr && be_fsize(handle) == 0U && write_text(handle, "xy") &&
              be_fseek(handle, 0) == 0 && read_rest(handle) == "xy" && be_fclose(handle) == 0,
        "w+ empties, writes and reads");

    handle = be_fopen("/w.txt", "r");
    check(handle != nullptr && !write_text(handle, "z") && be_fflush(handle) == 0 &&
              be_fclose(handle) == 0 && file_content("/w.txt") == "xy",
        "r does not write");
    check(be_fopen("/w.txt", "x") == nullptr && be_fopen("/w.txt", "+w") == nullptr &&
              be_fopen("/w.txt", "") == nullptr && file_content("/w.txt") == "xy",
        "a mode starts with r, w or a, as in newlib");
    handle = be_fopen("/w.txt", "rbz");
    check(handle != nullptr && read_rest(handle) == "xy" && be_fclose(handle) == 0,
        "newlib ignores unknown letters");
    handle = be_fopen("/w.txt", "rt+b");
    check(handle != nullptr && write_text(handle, "X") && be_fclose(handle) == 0 &&
              file_content("/w.txt") == "Xy",
        "b and t change nothing, + anywhere adds writing");
    check(be_fopen("/w.txt", "wx") == nullptr && be_fopen("/w.txt", "a+x") == nullptr &&
              be_fopen("/w.txt", "r+x") == nullptr && be_fopen("/w.txt", "rx") == nullptr &&
              file_content("/w.txt") == "Xy",
        "x fails on an existing file");
    handle = be_fopen("/x.txt", "wbx");
    check(handle != nullptr && write_text(handle, "new") && be_fclose(handle) == 0 &&
              file_content("/x.txt") == "new",
        "x creates a missing file");
    check(be_fopen("/none.txt", "rx") == nullptr && be_fopen("/none.txt", "r+x") == nullptr &&
              file_content("/none.txt") == "<missing>",
        "rx and r+x never open on flash, as in Tasmota");

    handle = be_fopen("/a.txt", "a");
    check(handle != nullptr && write_text(handle, "def") && file_content("/a.txt") == "abc",
        "an unflushed write is not committed");
    newmota::filesystem::sync_flash_writers();
    check(file_content("/a.txt") == "abcdef" && write_text(handle, "g") && be_fclose(handle) == 0 &&
              file_content("/a.txt") == "abcdefg",
        "a restart commits open writers, which stay open");

    check(newmota::filesystem::ensure_directory("/.newmota") ==
              newmota::filesystem::MutationResult::succeeded,
        "create /.newmota");
    handle = be_fopen("/.newmota/b.txt", "w");
    check(handle != nullptr && write_text(handle, "s") && be_fclose(handle) == 0 &&
              file_content("/.newmota/b.txt") == "s" &&
              newmota::filesystem::remove("/.newmota/b.txt") ==
                  newmota::filesystem::MutationResult::succeeded,
        "/.newmota is writable, as in Tasmota");

    write_package("/ext/pkg.next", {{"m.be", "print(1)", true}});
    check(be_fopen("/ext/pkg.next/m.be", "w") == nullptr &&
              be_fopen("/ext/pkg.next/m.be", "a+") == nullptr,
        "a package member does not open for writing");
    handle = be_fopen("/ext/pkg.next/m.be", "r+");
    check(handle != nullptr && read_rest(handle) == "print(1)" && !write_text(handle, "x") &&
              be_fflush(handle) == -1 && be_fclose(handle) == 0,
        "r+ opens a package member read-only, as a .tapp member in Tasmota");
    check(newmota::filesystem::remove("/ext/pkg.next") ==
              newmota::filesystem::MutationResult::succeeded,
        "remove the test package");
    bool removed = true;
    for (const char* const path : {"/w.txt", "/a.txt", "/x.txt", "/.newmota"}) {
        removed =
            newmota::filesystem::remove(path) == newmota::filesystem::MutationResult::succeeded &&
            removed;
    }
    check(removed, "remove the written files");
}

/** @brief The file browser renames within one volume, never replaces and never leaves the
 * filesystem's mutable paths.
 */
void test_web_rename() {
    using newmota::web::FilesystemRenameResult;
    using newmota::web::rename_filesystem_entry;
    check(newmota::web::canonical_filesystem_path("/") &&
              newmota::web::canonical_filesystem_path("/a/b.txt") &&
              !newmota::web::canonical_filesystem_path("a.txt") &&
              !newmota::web::canonical_filesystem_path("/a/../b") &&
              !newmota::web::canonical_filesystem_path("/a/./b") &&
              !newmota::web::canonical_filesystem_path("/a//b") &&
              !newmota::web::canonical_filesystem_path("/a/") &&
              !newmota::web::canonical_filesystem_path(std::string_view{"/a\0b", 4U}) &&
              !newmota::web::canonical_filesystem_path("/a\x01") &&
              !newmota::web::canonical_filesystem_path("/" + std::string(191U, 'x')),
        "canonical paths");
    check(newmota::web::mutable_filesystem_path("/a.txt") &&
              newmota::web::mutable_filesystem_path("/.newmotax") &&
              !newmota::web::mutable_filesystem_path("/") &&
              !newmota::web::mutable_filesystem_path("/.newmota") &&
              !newmota::web::mutable_filesystem_path("/.newmota/settings"),
        "mutable paths");

    write_test_file("/old.txt", "old");
    write_test_file("/kept.txt", "kept");
    check(rename_filesystem_entry("/old.txt", "/kept.txt") == FilesystemRenameResult::exists,
        "an existing target is refused");
    check(file_size("/kept.txt") == 4U && file_size("/old.txt") == 3U,
        "a refused rename changes nothing");
    check(rename_filesystem_entry("/old.txt", "/ext/new.txt") == FilesystemRenameResult::renamed &&
              file_size("/ext/new.txt") == 3U && file_size("/old.txt") == 0U,
        "a file is renamed into another directory");
    check(rename_filesystem_entry("/old.txt", "/x.txt") == FilesystemRenameResult::not_found,
        "a missing source is reported");
    check(rename_filesystem_entry("/ext/new.txt", "/none/x.txt") == FilesystemRenameResult::failed,
        "a missing target directory fails");
    check(
        rename_filesystem_entry("/ext/new.txt", "/ext/new.txt") ==
                FilesystemRenameResult::invalid_path &&
            rename_filesystem_entry("/ext/new.txt", "/../new.txt") ==
                FilesystemRenameResult::invalid_path &&
            rename_filesystem_entry("/ext/new.txt", "new.txt") ==
                FilesystemRenameResult::invalid_path &&
            rename_filesystem_entry("/ext/new.txt", "/.newmota/new.txt") ==
                FilesystemRenameResult::invalid_path &&
            rename_filesystem_entry("/ext/new.txt", "/") == FilesystemRenameResult::invalid_path &&
            rename_filesystem_entry("/", "/root") == FilesystemRenameResult::invalid_path &&
            rename_filesystem_entry("/.newmota", "/n") == FilesystemRenameResult::invalid_path,
        "a rename stays among the mutable paths");
    check(newmota::filesystem::ensure_directory("/dir") ==
                  newmota::filesystem::MutationResult::succeeded &&
              newmota::filesystem::ensure_directory("/dir/sub") ==
                  newmota::filesystem::MutationResult::succeeded,
        "create directories");
    check(rename_filesystem_entry("/dir", "/dir/sub/dir") == FilesystemRenameResult::invalid_path,
        "a directory cannot move into itself");
    check(newmota::web::inside_directory("/sd/Dir", "/sd/dir/sub/Dir", true) &&
              newmota::web::inside_directory("/sd/dir", "/sd/DIR/x", true) &&
              !newmota::web::inside_directory("/sd/Dir", "/sd/dir/sub/Dir", false) &&
              !newmota::web::inside_directory("/sd/Dir", "/sd/dir2/Dir", true) &&
              !newmota::web::inside_directory("/sd/Dir", "/sd/dir", true),
        "on the card a directory cannot move into itself under another case");
    check(rename_filesystem_entry("/Dir", "/dir/Dir") != FilesystemRenameResult::invalid_path,
        "on LittleFS another case is another directory");
    check(rename_filesystem_entry("/dir", "/dir2") == FilesystemRenameResult::renamed &&
              rename_filesystem_entry("/dir2/sub", "/dir2/sub2") == FilesystemRenameResult::renamed,
        "directories are renamed");
}

/** @brief A handle kept across an unmount fails every access, and close still releases it. */
void test_unmounted() {
    write_test_file("/kept.txt", "kept\n");
    void* const handle = be_fopen("/kept.txt", "r");
    check(handle != nullptr, "open kept");
    void* const writer = be_fopen("/pending.txt", "w");
    check(writer != nullptr && write_text(writer, "p"), "write pending");
    newmota::filesystem::unmount();
    check(!write_text(writer, "q") && be_fflush(writer) == -1, "write and flush after unmount");
    std::array<char, 8> buffer{};
    check(be_fread(handle, buffer.data(), buffer.size()) == 0U, "read after unmount");
    check(be_fgets(handle, buffer.data(), static_cast<int>(buffer.size())) == nullptr,
        "fgets after unmount");
    check(be_ftell(handle) == -1, "tell after unmount");
    check(be_fsize(handle) == 0U, "size after unmount");
    check(be_fseek(handle, 0) == -1, "seek after unmount");
    check(be_fclose(handle) == 0, "close after unmount");
    check(be_fclose(writer) == 0, "unmount commits an open writer");
    check(be_fopen("/kept.txt", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::unavailable,
        "open after unmount");
    check(newmota::filesystem::mount() == newmota::filesystem::MountResult::mounted &&
              file_content("/pending.txt") == "p",
        "the committed write survives");
}

} // namespace

namespace newmota {
void AddLog(LogLevel, const char* const format, ...) {
    std::array<char, 512> line{};
    va_list arguments;
    va_start(arguments, format);
    (void)std::vsnprintf(line.data(), line.size(), format, arguments);
    va_end(arguments);
    logs.emplace_back(line.data());
}

BerryService::~BerryService() = default;

/** @brief Records the start and, like Extensions.start(), refuses a running ID. */
bool BerryService::start_extension(const char* const id, const char* const main,
    const char* const class_name, BerryErrorText& error) {
    started.push_back(std::string{id} + " " + main + " " + class_name);
    marker_in_call = retained_word;
    for (const auto& name : running) {
        if (name == id) {
            (void)std::snprintf(error.data(), error.size(), "already started");
            return false;
        }
    }
    running.emplace_back(id);
    return true;
}

bool BerryService::stop_extension(const char* const id, BerryErrorText& error) {
    marker_in_call = retained_word;
    for (auto name = running.begin(); name != running.end(); ++name) {
        if (*name == id) {
            running.erase(name);
            return true;
        }
    }
    (void)std::snprintf(error.data(), error.size(), "not running");
    return false;
}

bool BerryService::extension_running(const char* const id) {
    for (const auto& name : running) {
        if (name == id) {
            return true;
        }
    }
    return false;
}

/** @brief Lists what Extensions.list() would for the files test_extension_commands() leaves,
 * written as BerryService::list_extensions() writes it.
 */
bool BerryService::list_extensions(
    CommandOutput& output, BerryErrorText& error, const std::string_view last_active) {
    std::string text = R"({"Running":[)";
    for (const auto& name : running) {
        text += (text.back() == '[' ? "\"" : ",\"") + name + "\"";
    }
    text += R"(],"Stopped":["h","k","l"],"Disabled":["b","c"]})";
    if (!write_extension_list(output, text, last_active)) {
        (void)std::snprintf(error.data(), error.size(), "response too long");
        return false;
    }
    return true;
}

// command.cpp is not linked; these follow it.
bool CommandRequest::is_query() const {
    return !has_payload || support::trim_ascii(payload) == "?";
}

bool CommandOutput::write(const std::string_view text) {
    if (failed_ || text.empty()) {
        return !failed_;
    }
    failed_ = !writer_(context_, text);
    size_ += failed_ ? 0U : text.size();
    return !failed_;
}

bool CommandOutput::format(const char* const format, ...) {
    std::array<char, 256> buffer{};
    va_list arguments;
    va_start(arguments, format);
    const int length = std::vsnprintf(buffer.data(), buffer.size(), format, arguments);
    va_end(arguments);
    return length >= 0 && static_cast<std::size_t>(length) < buffer.size() &&
           write({buffer.data(), static_cast<std::size_t>(length)});
}

bool CommandOutput::json_string(const std::string_view text) {
    std::string quoted = "\"";
    for (const char value : text) {
        if (value == '"' || value == '\\') {
            quoted += '\\';
        }
        quoted += value;
    }
    return write(quoted + "\"");
}
} // namespace newmota

namespace newmota::platform {
FastRestartInfo begin_fast_restart_tracking() {
    return fast_restart;
}

void mark_boot_stable() {}

std::uint32_t take_retained_marker() {
    const std::uint32_t value = retained_word;
    retained_word = 0U;
    return value;
}

void set_retained_marker(const std::uint32_t value) {
    retained_word = value;
    ++retained_writes;
}

RestartReason restart_reason() {
    return restart_cause;
}

bool open_filesystem_block_device(BlockDevice& device) {
    device = BlockDevice{flash.data(), static_cast<std::uint32_t>(flash.size()), kPageSize,
        kPageSize, kBlockSize, flash_read, flash_program, flash_erase, flash_sync};
    return true;
}
} // namespace newmota::platform

int main() {
    check(format_flash(), "format");
    check(newmota::filesystem::mount() == newmota::filesystem::MountResult::mounted, "mount");
    test_lines();
    test_long_lines();
    test_read_seek_tell_size();
    test_empty_and_missing();
    test_package();
    test_package_rejects();
    test_extension_manifest();
    test_extension_ids();
    test_extension_boot();
    test_extension_boot_loop();
    test_extension_commands();
    test_extension_markers();
    test_writes();
    test_web_rename();
    test_unmounted();
    if (failures != 0) {
        return 1;
    }
    std::puts("berry file port: ok");
    return 0;
}
