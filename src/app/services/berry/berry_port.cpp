/*
  berry_port.cpp - Newmota platform hooks for Berry

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "services/berry/berry_port.h"

#include "core/storage/filesystem.h"
#include "newmota/log.h"
#include "newmota_features.h"
#if USE_WEB_CONSOLE
#include "newmota/console_history.h"
#endif
#if USE_BERRY_EXTENSIONS
#include "support/tamp.h"
#endif

extern "C" {
#include "be_sys.h"
#include "berry.h"
}

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>

namespace {

constexpr std::size_t kBerryLineCapacity = 176;
std::array<char, kBerryLineCapacity> berry_line{};
std::size_t berry_line_length = 0;
newmota::BerryFileOpenResult file_open_result = newmota::BerryFileOpenResult::unavailable;
bool exception_report = false, exception_truncated = false;
std::size_t exception_lines = 0;

/** @brief Sends the pending Berry output fragment through Newmota logging. */
void FlushBerryLine() {
#if USE_WEB_CONSOLE
    // One traceback line stays free for the truncation note.
    if (!exception_report || exception_lines + 1 < newmota::console_history::kBerryTraceLines) {
        newmota::console_history::record_berry_output({berry_line.data(), berry_line_length});
        ++exception_lines;
    } else {
        exception_truncated = true;
    }
#endif
    newmota::AddLog(newmota::LogLevel::info, "BRY: %.*s", static_cast<int>(berry_line_length),
        berry_line.data());
    berry_line_length = 0;
}

/** @brief An `fopen` mode as newlib reads it for Tasmota: "r", "w" or "a", then any letters;
 * "+" adds the other direction, "x" makes the open fail on an existing file, others are ignored.
 */
struct FileMode final {
    bool valid{}, write{}, exclusive{};
    newmota::filesystem::WriteMode mode{};
};

[[nodiscard]] FileMode parse_file_mode(const std::string_view modes) {
    using newmota::filesystem::WriteMode;
    if (modes.empty()) {
        return {};
    }
    bool plus = false;
    bool exclusive = false;
    for (const char flag : modes.substr(1U)) {
        plus = plus || flag == '+';
        exclusive = exclusive || flag == 'x';
    }
    switch (modes.front()) {
    case 'r':
        return {true, plus, exclusive, WriteMode::update};
    case 'w':
        return {true, true, exclusive, plus ? WriteMode::truncate_update : WriteMode::truncate};
    case 'a':
        return {true, true, exclusive, plus ? WriteMode::append_update : WriteMode::append};
    default:
        return {};
    }
}

#if USE_BERRY_EXTENSIONS
using newmota::filesystem::FileReader;
using newmota::filesystem::ReadResult;

/** @brief A package is a `.next` file directly in this directory; `<package>/<member>` opens a
 * member. */
constexpr std::string_view kPackageDirectory = "/ext/";
constexpr std::string_view kPackageSuffix = ".next";
constexpr std::size_t kPackageIndexEntry = 14U; // offset, stored_size, raw_size, flags, name_len
constexpr std::uint8_t kPackageTampFlag = 0x01U;
constexpr std::size_t kPackageInputCapacity = 32U;

/** @brief One open member of a `.next` package: a Tamp stream or stored bytes. */
struct PackageMember final {
    PackageMember* next{};
    FileReader file{};
    std::uint32_t payload{}, stored_size{}, raw_size{};
    std::uint32_t position{}; /**< Raw bytes delivered. */
    std::uint32_t consumed{}; /**< Payload bytes read from the file. */
    std::uint8_t header_size{};
    bool tamp{}, failed{};
    TampConf conf{};
    TampDecompressor decompressor{};
    std::size_t input_used{}, input_size{};
    std::array<unsigned char, kPackageInputCapacity> input{};
    // A Tamp member's window follows the structure in the same allocation.
};

PackageMember* open_members = nullptr;

[[nodiscard]] PackageMember* package_member(void* const handle) {
    PackageMember* member = open_members;
    while (member != nullptr && member != handle) {
        member = member->next;
    }
    return member;
}

[[nodiscard]] std::uint32_t read_u32(const unsigned char* const bytes) {
    return static_cast<std::uint32_t>(bytes[0]) | static_cast<std::uint32_t>(bytes[1]) << 8U |
           static_cast<std::uint32_t>(bytes[2]) << 16U |
           static_cast<std::uint32_t>(bytes[3]) << 24U;
}

[[nodiscard]] bool read_exact(FileReader& file, void* const data, const std::size_t size) {
    std::size_t read = 0U;
    return newmota::filesystem::read(file, data, size, read) == ReadResult::succeeded &&
           read == size;
}

/** @brief Scans the package index from the file for @p name and returns its entry. */
[[nodiscard]] ReadResult find_package_entry(FileReader& file, const std::string_view name,
    std::array<unsigned char, kPackageIndexEntry>& entry) {
    std::array<unsigned char, 6> header{};
    if (!read_exact(file, header.data(), header.size()) ||
        std::memcmp(header.data(), "NXT1", 4U) != 0) {
        return ReadResult::failed;
    }
    const auto count = static_cast<unsigned>(header[4] | header[5] << 8U);
    std::uint32_t next = static_cast<std::uint32_t>(header.size());
    for (unsigned index = 0U; index < count; ++index) {
        if (!read_exact(file, entry.data(), entry.size())) {
            return ReadResult::failed;
        }
        const std::size_t length = entry[kPackageIndexEntry - 1U];
        next += static_cast<std::uint32_t>(kPackageIndexEntry + length);
        bool same = length == name.size();
        for (std::size_t done = 0U; same && done < length;) {
            std::array<char, 16> chunk{};
            const std::size_t part = std::min(chunk.size(), length - done);
            if (!read_exact(file, chunk.data(), part)) {
                return ReadResult::failed;
            }
            same = std::memcmp(chunk.data(), name.data() + done, part) == 0;
            done += part;
        }
        if (same) {
            return ReadResult::succeeded;
        }
        if (newmota::filesystem::seek(file, next) != ReadResult::succeeded) {
            return ReadResult::failed;
        }
    }
    return ReadResult::not_found;
}

/** @brief Moves a member to its first raw byte. */
[[nodiscard]] bool restart_member(PackageMember& member) {
    member.position = 0U;
    member.consumed = member.header_size;
    member.input_used = member.input_size = 0U;
    return newmota::filesystem::seek(member.file, member.payload + member.header_size) ==
               ReadResult::succeeded &&
           (!member.tamp || tamp_decompressor_init(&member.decompressor, &member.conf,
                                reinterpret_cast<unsigned char*>(&member + 1),
                                static_cast<std::uint8_t>(member.conf.window)) == TAMP_OK);
}

/** @brief Reads the next input bytes of a Tamp member; at the payload end the input stays empty. */
[[nodiscard]] bool refill_member(PackageMember& member) {
    member.input_used = 0U;
    member.input_size =
        std::min<std::size_t>(member.input.size(), member.stored_size - member.consumed);
    member.consumed += static_cast<std::uint32_t>(member.input_size);
    return member.input_size == 0U ||
           read_exact(member.file, member.input.data(), member.input_size);
}

/**
 * @brief Decompresses up to @p capacity bytes; fewer only where the stream ends.
 * @return false on a read failure or corrupt stream.
 */
[[nodiscard]] bool inflate_member(PackageMember& member, unsigned char* const output,
    const std::size_t capacity, std::size_t& made) {
    made = 0U;
    while (made < capacity) {
        if (member.input_used == member.input_size && !refill_member(member)) {
            return false;
        }
        std::size_t written = 0U, used = 0U;
        const tamp_res result = tamp_decompressor_decompress(&member.decompressor, output + made,
            capacity - made, &written, member.input.data() + member.input_used,
            member.input_size - member.input_used, &used);
        member.input_used += used;
        made += written;
        if (result < 0) {
            return false;
        }
        if (written == 0U && member.input_used == member.input_size &&
            member.consumed == member.stored_size) {
            break; // The stream ended.
        }
    }
    return true;
}

/** @brief Decompresses a Tamp member once; true when it holds exactly raw_size bytes. */
[[nodiscard]] bool verify_member(PackageMember& member) {
    std::array<unsigned char, 32> chunk{};
    std::uint32_t total = 0U;
    std::size_t made = 0U;
    do {
        if (!inflate_member(member, chunk.data(), chunk.size(), made)) {
            return false;
        }
        total += static_cast<std::uint32_t>(made);
    } while (made == chunk.size() && total <= member.raw_size);
    return total == member.raw_size;
}

/**
 * @brief Opens @p name inside the package file @p package.
 *
 * A Tamp member's window comes from its stream header and is rejected above
 * NEWMOTA_TAMP_WINDOW_BITS_MAX, and the stream is decompressed once to check that it holds exactly
 * raw_size bytes. A stored member's raw_size must equal its stored_size.
 */
[[nodiscard]] void* open_package_member(
    const std::string_view package, const std::string_view name) {
    FileReader file{};
    ReadResult result = newmota::filesystem::open_reader(package, file);
    std::array<unsigned char, kPackageIndexEntry> entry{};
    if (result == ReadResult::succeeded) {
        result = find_package_entry(file, name, entry);
    }
    const std::uint32_t offset = read_u32(entry.data()), stored = read_u32(entry.data() + 4),
                        raw = read_u32(entry.data() + 8);
    const bool tamp = (entry[12] & kPackageTampFlag) != 0U;
    std::uint32_t size = 0U;
    if (result == ReadResult::succeeded &&
        (newmota::filesystem::file_size(file, size) != ReadResult::succeeded ||
            (entry[12] & ~kPackageTampFlag) != 0U || offset > size || stored > size - offset ||
            (!tamp && stored != raw) ||
            newmota::filesystem::seek(file, offset) != ReadResult::succeeded)) {
        result = ReadResult::failed;
    }
    TampConf conf{};
    std::size_t header_size = 0U;
    if (result == ReadResult::succeeded && tamp) {
        std::array<unsigned char, 2> header{};
        const std::size_t length = std::min<std::size_t>(header.size(), stored);
        if (!read_exact(file, header.data(), length) ||
            tamp_decompressor_read_header(&conf, header.data(), length, &header_size) != TAMP_OK ||
            conf.window > NEWMOTA_TAMP_WINDOW_BITS_MAX || conf.use_custom_dictionary != 0U) {
            result = ReadResult::failed;
        }
    }
    void* const storage =
        result == ReadResult::succeeded
            ? std::malloc(sizeof(PackageMember) + (tamp ? std::size_t{1U} << conf.window : 0U))
            : nullptr;
    if (storage == nullptr) {
        if (file.native != nullptr) {
            (void)newmota::filesystem::close(file);
        }
        file_open_result = result == ReadResult::not_found ? newmota::BerryFileOpenResult::not_found
                           : result == ReadResult::unavailable
                               ? newmota::BerryFileOpenResult::unavailable
                               : newmota::BerryFileOpenResult::failed;
        return nullptr;
    }
    auto* const member = new (storage) PackageMember{};
    member->file = file;
    member->payload = offset;
    member->stored_size = stored;
    member->raw_size = raw;
    member->header_size = static_cast<std::uint8_t>(header_size);
    member->tamp = tamp;
    member->conf = conf;
    if (!restart_member(*member) ||
        (tamp && !(verify_member(*member) && restart_member(*member)))) {
        (void)newmota::filesystem::close(member->file);
        member->~PackageMember();
        std::free(member);
        file_open_result = newmota::BerryFileOpenResult::failed;
        return nullptr;
    }
    member->next = open_members;
    open_members = member;
    file_open_result = newmota::BerryFileOpenResult::opened;
    return member;
}

/** @brief Reads raw member bytes; 0 at the end and, from then on, after an I/O error. */
[[nodiscard]] std::size_t read_member(
    PackageMember& member, void* const buffer, const std::size_t length) {
    const std::size_t wanted = std::min<std::size_t>(length, member.raw_size - member.position);
    if (member.failed || wanted == 0U) {
        return 0U;
    }
    auto* const output = static_cast<unsigned char*>(buffer);
    std::size_t made = 0U;
    if (!member.tamp) {
        member.failed =
            newmota::filesystem::read(member.file, output, wanted, made) != ReadResult::succeeded ||
            made != wanted;
    } else {
        member.failed = !inflate_member(member, output, wanted, made) || made != wanted;
    }
    if (member.failed) {
        return 0U;
    }
    member.position += static_cast<std::uint32_t>(wanted);
    return wanted;
}

/** @brief Seeks a stored member anywhere up to its end; a Tamp member only back to its start. */
[[nodiscard]] int seek_member(PackageMember& member, const long offset) {
    if (member.failed) {
        return -1;
    }
    if (member.tamp) {
        if (offset != 0) {
            return -1;
        }
        member.failed = !restart_member(member);
    } else {
        if (offset < 0 || static_cast<unsigned long>(offset) > member.raw_size) {
            return -1;
        }
        member.position = static_cast<std::uint32_t>(offset);
        member.failed = newmota::filesystem::seek(member.file, member.payload + member.position) !=
                        ReadResult::succeeded;
    }
    return member.failed ? -1 : 0;
}

/**
 * @brief Reads one line as be_fgets does. A stored member reads ahead and seeks back to the line
 * end, as plain files do; a Tamp member cannot seek back and reads byte by byte.
 */
[[nodiscard]] char* read_member_line(
    PackageMember& member, char* const text, const std::size_t capacity) {
    std::size_t length = 0U;
    if (member.tamp) {
        while (length < capacity && read_member(member, text + length, 1U) == 1U &&
               text[length++] != '\n') {}
    } else {
        const std::uint32_t start = member.position;
        length = read_member(member, text, capacity);
        if (const auto* const newline = static_cast<const char*>(std::memchr(text, '\n', length));
            newline != nullptr) {
            length = static_cast<std::size_t>(newline - text) + 1U;
            (void)seek_member(member, static_cast<long>(start + length));
        }
    }
    if (member.failed || length == 0U) {
        return nullptr;
    }
    if (text[length - 1U] != '\n' && length < capacity) {
        text[length++] = '\n';
    }
    text[length] = '\0';
    return text;
}

/** @brief Closes a member and releases its state. */
[[nodiscard]] int close_member(PackageMember* const member) {
    PackageMember** link = &open_members;
    while (*link != member) {
        link = &(*link)->next;
    }
    *link = member->next;
    const bool closed = newmota::filesystem::close(member->file);
    member->~PackageMember();
    std::free(member);
    return closed ? 0 : -1;
}
#endif

} // namespace

namespace newmota {

void begin_berry_exception_report() {
    exception_report = true;
    exception_truncated = false;
    exception_lines = 0;
}

void end_berry_exception_report() {
#if USE_WEB_CONSOLE
    if (exception_truncated)
        console_history::record_berry_output("(traceback truncated, full trace in the log)");
#endif
    exception_report = false;
}

/** @brief Returns Berry's last filesystem-open outcome. */
BerryFileOpenResult berry_file_open_result() {
    return file_open_result;
}

} // namespace newmota

/** @brief Routes Berry print output into complete Newmota log lines. */
extern "C" void be_writebuffer(const char* buffer, const size_t length) {
    for (std::size_t index = 0; index < length; ++index) {
        const char character = buffer[index];
        if (character == '\n') {
            FlushBerryLine();
            continue;
        }
        if (character == '\r') {
            continue;
        }
        if (berry_line_length == berry_line.size()) {
            FlushBerryLine();
        }
        berry_line[berry_line_length++] = character;
    }
}

/** @brief Reports that Berry's synchronous input primitive is unavailable. */
extern "C" char* be_readstring(char*, size_t) {
    return nullptr;
}

/**
 * @brief Opens a file for Berry with the modes of Tasmota's `open()`.
 *
 * As Tasmota's `.tapp` members, a `.next` package member opens only with an "r" mode and
 * stays read-only. A file is written in place; LittleFS commits it at flush(), close() and a
 * restart, so a crash or power loss before keeps the previous content.
 */
extern "C" void* be_fopen(const char* const filename, const char* const modes) {
    file_open_result = newmota::BerryFileOpenResult::failed;
    const FileMode mode = parse_file_mode(modes != nullptr ? modes : "");
    if (!mode.valid || filename == nullptr || filename[0] == '\0') {
        return nullptr;
    }
#if USE_BERRY_EXTENSIONS
    const std::string_view path{filename};
    if (const auto end = path.find('/', kPackageDirectory.size());
        path.substr(0U, kPackageDirectory.size()) == kPackageDirectory &&
        end != std::string_view::npos && end >= kPackageDirectory.size() + kPackageSuffix.size() &&
        path.substr(end - kPackageSuffix.size(), kPackageSuffix.size()) == kPackageSuffix) {
        // As Tasmota's ZipReadFS, any mode with an "r" opens a member, always read-only.
        return std::strchr(modes, 'r') != nullptr
                   ? open_package_member(path.substr(0U, end), path.substr(end + 1U))
                   : nullptr;
    }
#endif
    if (mode.write) {
        newmota::filesystem::FileWriter writer{};
        switch (newmota::filesystem::open_file(filename, mode.mode, mode.exclusive, writer)) {
        case newmota::filesystem::MutationResult::succeeded:
            file_open_result = newmota::BerryFileOpenResult::opened;
            return writer.native;
        case newmota::filesystem::MutationResult::unavailable:
            file_open_result = newmota::BerryFileOpenResult::unavailable;
            return nullptr;
        case newmota::filesystem::MutationResult::invalid_path:
        case newmota::filesystem::MutationResult::failed:
            return nullptr;
        }
        return nullptr;
    }
    // ESP-IDF's LittleFS layer refuses "x" on an existing file and "r" never creates one, so
    // Tasmota's "rx" never opens on flash; its FAT layer ignores "x" there.
    if (mode.exclusive &&
        newmota::filesystem::volume(filename) == newmota::filesystem::Volume::flash) {
        return nullptr;
    }

    newmota::filesystem::FileReader reader{};
    switch (newmota::filesystem::open_reader(filename, reader)) {
    case newmota::filesystem::ReadResult::succeeded:
        file_open_result = newmota::BerryFileOpenResult::opened;
        return reader.native;
    case newmota::filesystem::ReadResult::not_found:
        file_open_result = newmota::BerryFileOpenResult::not_found;
        return nullptr;
    case newmota::filesystem::ReadResult::unavailable:
        file_open_result = newmota::BerryFileOpenResult::unavailable;
        return nullptr;
    case newmota::filesystem::ReadResult::invalid_path:
    case newmota::filesystem::ReadResult::too_large:
    case newmota::filesystem::ReadResult::failed:
        return nullptr;
    }
    return nullptr;
}

/** @brief Closes a Berry streaming reader and releases its transient cache. */
extern "C" int be_fclose(void* const handle) {
#if USE_BERRY_EXTENSIONS
    if (auto* const member = package_member(handle)) {
        return close_member(member);
    }
#endif
    newmota::filesystem::FileReader reader{handle};
    return newmota::filesystem::close(reader) ? 0 : -1;
}

/** @brief Writes all of @p length bytes; 0 on failure, and always for a package member or a
 * file opened for reading. */
extern "C" size_t be_fwrite(void* const handle, const void* const buffer, const size_t length) {
#if USE_BERRY_EXTENSIONS
    if (package_member(handle) != nullptr) {
        return 0U;
    }
#endif
    newmota::filesystem::FileWriter writer{handle};
    return length != 0U && newmota::filesystem::write(writer, buffer, length) ==
                               newmota::filesystem::MutationResult::succeeded
               ? length
               : 0U;
}

/** @brief Reads one parser chunk from a Berry LittleFS handle. */
extern "C" size_t be_fread(void* const handle, void* const buffer, const size_t length) {
#if USE_BERRY_EXTENSIONS
    if (auto* const member = package_member(handle)) {
        return read_member(*member, buffer, length);
    }
#endif
    newmota::filesystem::FileReader reader{handle};
    std::size_t read = 0U;
    return newmota::filesystem::read(reader, buffer, length, read) ==
                   newmota::filesystem::ReadResult::succeeded
               ? read
               : 0U;
}

/**
 * @brief Reads one line of at most @p size - 1 bytes, including its newline, as fgets.
 *
 * As Tasmota, a last line without a newline gets one, and a size of 2 or less fails. A read
 * past the newline is undone with a seek; if that seek fails, the read-ahead bytes stay in the
 * returned line, as the position is already past them.
 * @return @p buffer, or nullptr at end of file or on a read failure.
 */
extern "C" char* be_fgets(void* const handle, void* const buffer, const int size) {
    if (buffer == nullptr || size <= 2) {
        return nullptr;
    }
    using newmota::filesystem::ReadResult;
    newmota::filesystem::FileReader reader{handle};
    auto* const text = static_cast<char*>(buffer);
    const auto capacity = static_cast<std::size_t>(size - 1);
#if USE_BERRY_EXTENSIONS
    if (auto* const member = package_member(handle)) {
        return read_member_line(*member, text, capacity);
    }
#endif
    std::uint32_t start = 0U;
    std::size_t read = 0U;
    if (newmota::filesystem::tell(reader, start) != ReadResult::succeeded ||
        newmota::filesystem::read(reader, text, capacity, read) != ReadResult::succeeded ||
        read == 0U) {
        return nullptr;
    }
    std::size_t length = read;
    if (const auto* const newline = static_cast<const char*>(std::memchr(text, '\n', read));
        newline != nullptr) {
        length = static_cast<std::size_t>(newline - text) + 1U;
        if (length < read &&
            newmota::filesystem::seek(reader, start + static_cast<std::uint32_t>(length)) !=
                ReadResult::succeeded) {
            length = read;
        }
    } else if (length < capacity) {
        text[length++] = '\n';
    }
    text[length] = '\0';
    return text;
}

/** @brief Moves a Berry file to an absolute byte offset; 0 on success, -1 on failure. */
extern "C" int be_fseek(void* const handle, const long offset) {
    const auto position = static_cast<std::uint32_t>(offset);
    if (offset < 0 || static_cast<long>(position) != offset) { // Out of range for any volume.
        return -1;
    }
#if USE_BERRY_EXTENSIONS
    if (auto* const member = package_member(handle)) {
        return seek_member(*member, offset);
    }
#endif
    newmota::filesystem::FileReader reader{handle};
    return newmota::filesystem::seek(reader, position) == newmota::filesystem::ReadResult::succeeded
               ? 0
               : -1;
}

/** @brief Reports the byte offset of a Berry file, or -1 on failure or above LONG_MAX. */
extern "C" long int be_ftell(void* const handle) {
#if USE_BERRY_EXTENSIONS
    if (auto* const member = package_member(handle)) {
        return static_cast<long int>(member->position);
    }
#endif
    newmota::filesystem::FileReader reader{handle};
    std::uint32_t offset = 0U;
    if (newmota::filesystem::tell(reader, offset) != newmota::filesystem::ReadResult::succeeded) {
        return -1;
    }
    const auto position = static_cast<long int>(offset); // Negative only with a 32-bit long.
    return position < 0 ? -1 : position;
}

/** @brief Commits a Berry file's writes; 0 on success, -1 on failure or for a package member. */
extern "C" long int be_fflush(void* const handle) {
#if USE_BERRY_EXTENSIONS
    if (package_member(handle) != nullptr) {
        return -1;
    }
#endif
    newmota::filesystem::FileWriter writer{handle};
    return newmota::filesystem::flush(writer) == newmota::filesystem::MutationResult::succeeded
               ? 0
               : -1;
}

/** @brief Reports the size in bytes of a Berry file, or 0 on failure. */
extern "C" size_t be_fsize(void* const handle) {
#if USE_BERRY_EXTENSIONS
    if (auto* const member = package_member(handle)) {
        return member->raw_size;
    }
#endif
    newmota::filesystem::FileReader reader{handle};
    std::uint32_t size = 0U;
    return newmota::filesystem::file_size(reader, size) ==
                   newmota::filesystem::ReadResult::succeeded
               ? size
               : 0U;
}

/** @brief Reports that Berry directory queries are not integrated yet. */
extern "C" int be_isdir(const char*) {
    return 0;
}

/** @brief Reports that Berry file queries are not integrated yet. */
extern "C" int be_isfile(const char*) {
    return 0;
}

/** @brief Reports that Berry path queries are not integrated yet. */
extern "C" int be_isexist(const char*) {
    return 0;
}

/** @brief Rejects Berry current-directory queries in the plain-runtime slice. */
extern "C" char* be_getcwd(char*, size_t) {
    return nullptr;
}

/** @brief Rejects Berry current-directory changes in the plain-runtime slice. */
extern "C" int be_chdir(const char*) {
    return -1;
}

/** @brief Rejects Berry directory creation in the plain-runtime slice. */
extern "C" int be_mkdir(const char*) {
    return -1;
}

/** @brief Rejects Berry file removal in the plain-runtime slice. */
extern "C" int be_unlink(const char*) {
    return -1;
}

/** @brief Rejects Berry directory traversal in the plain-runtime slice. */
extern "C" int be_dirfirst(bdirinfo*, const char*) {
    return -1;
}

/** @brief Rejects Berry directory traversal continuation. */
extern "C" int be_dirnext(bdirinfo*) {
    return -1;
}

/** @brief Accepts closing an unavailable Berry directory iterator. */
extern "C" int be_dirclose(bdirinfo*) {
    return -1;
}
