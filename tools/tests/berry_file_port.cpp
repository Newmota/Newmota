/*
  berry_file_port.cpp - host tests for Berry plain-file reads on LittleFS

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

extern "C" {
#include "be_sys.h"
#include "lfs.h"
}

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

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

/** @brief Formats the flash image as the factory image tool does before the first mount. */
bool format_flash() {
    flash.fill(0xFF);
    static std::array<std::uint8_t, 512U> read_buffer{}, program_buffer{};
    static std::array<std::uint8_t, 128U> lookahead_buffer{};
    lfs_config config{};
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
    lfs_t filesystem{};
    return lfs_format(&filesystem, &config) == LFS_ERR_OK;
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

/** @brief A handle kept across an unmount fails every access, and close still releases it. */
void test_unmounted() {
    write_test_file("/kept.txt", "kept\n");
    void* const handle = be_fopen("/kept.txt", "r");
    check(handle != nullptr, "open kept");
    newmota::filesystem::unmount();
    std::array<char, 8> buffer{};
    check(be_fread(handle, buffer.data(), buffer.size()) == 0U, "read after unmount");
    check(be_fgets(handle, buffer.data(), static_cast<int>(buffer.size())) == nullptr,
        "fgets after unmount");
    check(be_ftell(handle) == -1, "tell after unmount");
    check(be_fsize(handle) == 0U, "size after unmount");
    check(be_fseek(handle, 0) == -1, "seek after unmount");
    check(be_fclose(handle) == 0, "close after unmount");
    check(be_fopen("/kept.txt", "r") == nullptr &&
              newmota::berry_file_open_result() == newmota::BerryFileOpenResult::unavailable,
        "open after unmount");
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
    test_unmounted();
    if (failures != 0) {
        return 1;
    }
    std::puts("berry file port: ok");
    return 0;
}
