/*
  berry_file_port.cpp - host tests for Berry file reads and writes and .next package members

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "core/storage/filesystem.h"
#include "newmota/log.h"
#include "newmota/platform/block_device.h"
#include "services/berry/berry_port.h"
#include "support/tamp.h"

extern "C" {
#include "be_sys.h"
#include "lfs.h"
#include "tamp/compressor.h"
}

#include <array>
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
std::uint32_t programs = 0U;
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
    ++programs;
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
    write_package("/demo.next", {{"demo.be", source, true}, {"effects.jsonl", lines, true},
                                    {"raw.bin", stored, false}, {"empty", "", false}});
    check(tamp_stream(source, 10U).size() < source.size(), "the source member compresses");

    check(load_source("/demo.next/demo.be") == source, "load a Tamp member");
    check(load_source("/demo.next/raw.bin") == stored, "load a stored member");

    void* handle = be_fopen("/demo.next/effects.jsonl", "r");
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

    handle = be_fopen("/demo.next/raw.bin", "rb");
    check(be_fsize(handle) == stored.size(), "stored member size");
    check(be_fseek(handle, 3) == 0 && be_ftell(handle) == 3, "seek a stored member");
    check(read_line(handle) == "3456789\n", "readline on a stored member");
    check(read_rest(handle) == "stored", "read the rest of a stored member");
    check(be_fseek(handle, 18) == -1, "seek past a stored member");
    check(be_fclose(handle) == 0, "close a stored member");

    handle = be_fopen("/demo.next/empty", "r");
    check(handle != nullptr && be_fsize(handle) == 0U && read_rest(handle).empty(), "empty member");
    (void)be_fclose(handle);

    check(be_fopen("/demo.next/missing", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::not_found,
        "missing member");
    check(be_fopen("/demo.next/", "r") == nullptr, "empty member name");
    check(be_fopen("/none.next/demo.be", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::not_found,
        "missing package");
    check(be_fopen("/demo.next/raw.bin/x", "r") == nullptr, "member names are flat");
    check(be_fopen("/lines.txt/raw.bin", "r") == nullptr, "a plain file is no package");
    check(newmota::filesystem::ensure_directory("/dir") ==
                  newmota::filesystem::MutationResult::succeeded &&
              newmota::filesystem::ensure_directory("/dir/data.next") ==
                  newmota::filesystem::MutationResult::succeeded,
        "create /dir/data.next");
    write_test_file("/dir/data.next/plain.txt", "plain\n");
    handle = be_fopen("/dir/data.next/plain.txt", "r");
    check(handle != nullptr && read_line(handle) == "plain\n", "packages are only read in /");
    (void)be_fclose(handle);
}

void test_package_rejects() {
    const std::string text(400, 'x');
    write_package("/window.next", {{"window.be", text, true, 11U}});
    check(be_fopen("/window.next/window.be", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::failed,
        "a window above 10 bits is rejected");

    write_package("/short.next", {{"short.be", text, true, 10U, 1}});
    check(be_fopen("/short.next/short.be", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::failed,
        "a stream ending before raw_size fails the open");
    write_package("/long.next", {{"long.be", text, true, 10U, -1}});
    check(be_fopen("/long.next/long.be", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::failed,
        "a stream running past raw_size fails the open");

    write_package("/stored.next", {{"stored.be", text, false, 10U, -1}});
    check(be_fopen("/stored.next/stored.be", "r") == nullptr,
        "a stored member whose raw_size differs is rejected");

    write_test_file("/magic.next", "NXT0\1\0");
    check(be_fopen("/magic.next/a.be", "r") == nullptr, "a wrong magic is rejected");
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

    write_package("/pkg.next", {{"m.be", "print(1)", true}});
    check(be_fopen("/pkg.next/m.be", "w") == nullptr && be_fopen("/pkg.next/m.be", "a+") == nullptr,
        "a package member does not open for writing");
    handle = be_fopen("/pkg.next/m.be", "r+");
    check(handle != nullptr && read_rest(handle) == "print(1)" && !write_text(handle, "x") &&
              be_fflush(handle) == -1 && be_fclose(handle) == 0,
        "r+ opens a package member read-only, as a .tapp member in Tasmota");
    check(
        newmota::filesystem::remove("/pkg.next") == newmota::filesystem::MutationResult::succeeded,
        "remove the test package");
    bool removed = true;
    for (const char* const path : {"/w.txt", "/a.txt", "/x.txt", "/.newmota"}) {
        removed =
            newmota::filesystem::remove(path) == newmota::filesystem::MutationResult::succeeded &&
            removed;
    }
    check(removed, "remove the written files");
}

/** @brief A directory is not moved below itself, which would unlink it with its content. */
void test_rename() {
    using newmota::filesystem::MutationResult;
    const auto rename = [](const char* const from, const char* const to) {
        return newmota::filesystem::rename(from, to) == MutationResult::succeeded;
    };
    check(newmota::filesystem::ensure_directory("/a") == MutationResult::succeeded &&
              newmota::filesystem::ensure_directory("/a/b") == MutationResult::succeeded &&
              newmota::filesystem::ensure_directory("/c") == MutationResult::succeeded,
        "create directories to rename");
    write_test_file("/a/f", "kept");
    for (const char* const inside :
        {"/a/x", "/a/b/x", "/a/b", "a/b/x", "//a/x", "/./a/x", "/c/../a/x", "/a/b/../x"}) {
        check(
            !rename("/a", inside) && !rename("/c/../a/", inside) && file_content("/a/f") == "kept",
            inside);
    }
    check(rename("/a", "/a") && rename("/a", "/ab") && rename("/ab/b", "/ab/bc") &&
              rename("/ab", "/c/a") && rename("/c/a", "/c/../a") && file_content("/a/f") == "kept",
        "other directory renames work");
    check(rename("/a/f", "/f") && file_content("/f") == "kept", "move a file up");
    for (const char* const path : {"/f", "/a/bc", "/a", "/c"}) {
        check(newmota::filesystem::remove(path) == MutationResult::succeeded, "remove renamed");
    }
}

/** @brief A commit stores its time with the data; closing an unchanged writer writes no flash. */
void test_modified() {
    static std::uint32_t now = 1000U;
    newmota::filesystem::set_clock([](void*) { return now; }, nullptr);
    const auto modified = [](const char* const path) {
        std::uint32_t seconds = 0U;
        check(newmota::filesystem::last_modified(path, seconds) ==
                  newmota::filesystem::ReadResult::succeeded,
            "read a file time");
        return seconds;
    };
    write_test_file("/t.txt", "one");
    check(modified("/t.txt") == 1000U, "write_file stores the time");
    now = 2000U;
    const auto before = programs;
    for (const char* const mode : {"r", "a", "a+", "r+"}) {
        void* const handle = be_fopen("/t.txt", mode);
        check(handle != nullptr && be_fflush(handle) == 0 && be_fclose(handle) == 0,
            "open and close without a write");
    }
    check(programs == before && modified("/t.txt") == 1000U, "an unchanged file is not committed");
    void* handle = be_fopen("/t.txt", "a");
    check(handle != nullptr && write_text(handle, "+") && be_fclose(handle) == 0 &&
              modified("/t.txt") == 2000U,
        "an append stores the time");
    now = 3000U;
    check(newmota::filesystem::rename("/t.txt", "/u.txt") ==
                  newmota::filesystem::MutationResult::succeeded &&
              modified("/u.txt") == 2000U,
        "a rename keeps the time");
    now = 0U;
    handle = be_fopen("/u.txt", "r+");
    check(handle != nullptr && write_text(handle, "x") && be_fclose(handle) == 0 &&
              modified("/u.txt") == 0U,
        "a write at an unknown time clears the old one");
    newmota::filesystem::set_clock(nullptr, nullptr);
    check(newmota::filesystem::remove("/u.txt") == newmota::filesystem::MutationResult::succeeded,
        "remove the timed file");
}

/** @brief A write that fails on a full flash leaves the last committed content. */
void test_full_flash() {
    const std::string block(kBlockSize, 'n');
    for (const char* const mode : {"w", "a", "r+"}) {
        for (const bool restart : {false, true}) {
            write_test_file("/full.txt", "old");
            void* const handle = be_fopen("/full.txt", mode);
            std::uint32_t blocks = 0U;
            while (blocks < kBlockCount && write_text(handle, block)) {
                ++blocks;
            }
            check(blocks != 0U && blocks < kBlockCount, "fill the flash");
            if (restart) {
                newmota::filesystem::sync_flash_writers();
            }
            check(be_fflush(handle) == -1 && be_fclose(handle) == -1, "a failed write is reported");
            check(file_content("/full.txt") == "old", "a failed write keeps the old content");
        }
    }
    check(
        newmota::filesystem::remove("/full.txt") == newmota::filesystem::MutationResult::succeeded,
        "remove the full file");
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
void AddLog(LogLevel, const char*, ...) {}
} // namespace newmota

namespace newmota::platform {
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
    test_writes();
    test_rename();
    test_modified();
    test_full_flash();
    test_unmounted();
    if (failures != 0) {
        return 1;
    }
    std::puts("berry file port: ok");
    return 0;
}
