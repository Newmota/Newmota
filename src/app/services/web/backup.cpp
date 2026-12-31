/*
  backup.cpp - device backup as a streamed tar archive for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  File name of the download: Tasmota settings.ino SettingsConfigFilename(),
  Copyright (C) 2021 Theo Arends, GPL version 3 or later.
*/

/** @file backup.cpp
 * @brief ustar writer for the device description, the settings record and the user files.
 */

#include "newmota_features.h"
#include "services/web/backup.h"

#include "core/storage/record_file.h"
#include "newmota/log.h"
#include "newmota/platform/network.h"
#include "newmota/platform/platform.h"
#include "services/settings/settings.h"
#if USE_TIME
#include "services/time/time_service.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace newmota {
namespace {

constexpr std::size_t kBlockSize = 512U;
constexpr std::size_t kPieceSize = std::tuple_size_v<decltype(platform::WebResponse::body)>;

/** @brief Fills up to whole tar blocks. */
constexpr std::size_t padded(const std::size_t size) {
    return (size + kBlockSize - 1U) / kBlockSize * kBlockSize;
}

static_assert(kPieceSize % kBlockSize == 0U);
static_assert(padded(Settings::kMaximumExportSize) <= kPieceSize);

std::size_t room(const platform::WebResponse& response) {
    return response.body.size() - response.size;
}

/**
 * @brief Adds one ustar header block.
 * @param modified Seconds of local time, as the filesystem keeps them.
 * @return false when ustar cannot hold @p path.
 */
bool add_header(platform::WebResponse& response, const std::string_view path,
    const std::size_t size, const std::uint32_t modified) {
    constexpr std::size_t kNameSize = 100U;
    constexpr std::size_t kPrefixSize = 155U;
    std::string_view prefix;
    std::string_view name = path;
    if (path.size() > kNameSize) {
        // The first slash that leaves a short enough name.
        const auto slash = path.find('/', path.size() - kNameSize - 1U);
        if (slash == std::string_view::npos || slash > kPrefixSize)
            return false;
        prefix = path.substr(0U, slash);
        name = path.substr(slash + 1U);
    }
    char* const block = response.body.data() + response.size;
    std::memcpy(block, name.data(), name.size());
    std::snprintf(block + 100, 8U, "%07o", 0600U);
    std::snprintf(block + 108, 8U, "%07o", 0U); // User and group are root.
    std::snprintf(block + 116, 8U, "%07o", 0U);
    std::snprintf(block + 124, 12U, "%011lo", static_cast<unsigned long>(size));
    std::snprintf(block + 136, 12U, "%011lo", static_cast<unsigned long>(modified));
    std::memset(block + 148, ' ', 8U); // The checksum counts itself as spaces.
    block[156] = '0';                  // A normal file.
    std::memcpy(block + 257, "ustar\00000", 8U);
    if (!prefix.empty())
        std::memcpy(block + 345, prefix.data(), prefix.size());
    unsigned int checksum = 0U;
    for (std::size_t index = 0U; index < kBlockSize; ++index)
        checksum += static_cast<unsigned char>(block[index]);
    std::snprintf(block + 148, 8U, "%06o", checksum & 0777777U);
    response.size += kBlockSize;
    return true;
}

/** @brief Names in the root that a backup leaves out: internal files, keys and the SD card. */
bool left_out(const std::string_view name) {
    constexpr std::string_view matter{"_matter_"};
    return name.front() == '.' || name == "tlskey" || name.substr(0U, matter.size()) == matter ||
           (name == "sd" && filesystem::volume("/sd") == filesystem::Volume::sd);
}

enum class Choice : std::uint8_t { no, yes, unreadable };

/** @brief Whether a backup takes the file @p path: the one that its owner would load. */
Choice choose_record(const char* const path) {
    const auto name = record_name(path);
    if (name.empty() || name == kSettingsRecord)
        return Choice::no;
    RecordHeader header{};
    std::size_t size{};
    const auto result = filesystem::read_file(path, &header, sizeof(header), size);
    if (result == filesystem::ReadResult::failed)
        return Choice::unreadable;
    if (header.record_class == RecordClass::local)
        return Choice::no;
    std::array<char, 48> first{};
    const auto last = std::strlen(path) - 1U;
    std::memcpy(first.data(), path, last + 1U);
    const bool second = path[last - 1U] == '.' && path[last] == 'b';
    if (second)
        first[last] = 'a';
    // A record without an owner in this firmware tells its format itself.
    const RecordSpec stored{first.data(), header.magic, header.version, header.record_class};
    const auto* const owner = OwnedRecord::find(name);
    // Older firmware can have left a pair of this name, where the owner now has one file.
    if (owner != nullptr && std::strcmp(owner->spec().path, first.data()) != 0)
        return Choice::no;
    RecordFile file{owner != nullptr ? owner->spec() : stored};
    const auto loaded = file.load();
    if (loaded.state == RecordState::unavailable)
        return Choice::unreadable;
    return loaded.payload() != nullptr && file.slot() == (second ? 1U : 0U) ? Choice::yes
                                                                            : Choice::no;
}

/** @brief Looks for the entry of a folder that follows another one by name. */
struct Search final {
    std::string_view after;
    bool root;
    bool records; // Folders beside the records are not for the backup.
    std::array<char, 192> name{};
    std::size_t size{};
    filesystem::EntryType type{};
};

bool visit(void* const context, const filesystem::DirectoryEntry& entry) {
    auto& search = *static_cast<Search*>(context);
    if (entry.name <= search.after || (search.root && left_out(entry.name)) ||
        (search.records && entry.type == filesystem::EntryType::directory) ||
        (search.size != 0U && entry.name > std::string_view{search.name.data(), search.size}))
        return true;
    if (entry.name.size() > search.name.size())
        return false;
    std::memcpy(search.name.data(), entry.name.data(), entry.name.size());
    search.size = entry.name.size();
    search.type = entry.type;
    return true;
}

} // namespace

bool backup_leaves_out(const std::string_view path) {
    return left_out(path.substr(1U, path.find('/', 1U) - 1U));
}

/** @brief Resets the stream and names the download as Tasmota does, apart from the ending. */
void BackupStream::begin(
    const bool files, const bool values_saved, platform::WebResponse& response) {
    stage_ = Stage::description;
    file_ = File::passed;
    files_ = files;
    values_saved_ = values_saved;
    auto network = platform::network_info();
    for (char* character = network.hostname; *character != '\0'; ++character) {
        const char lower = static_cast<char>(*character | 0x20);
        if ((*character < '0' || *character > '9') && (lower < 'a' || lower > 'z'))
            *character = '_';
    }
    std::snprintf(path_.data(), path_.size(), "attachment; filename=\"Config_%s_%s.tar\"",
        network.hostname, platform::info().framework_version());
    response.content_type = "application/x-tar";
    response.disposition = path_.data();
}

/**
 * @brief Adds entries until the piece is full or the archive complete.
 * The search for the next file lists its whole folder, so it only starts an empty piece.
 */
void BackupStream::next(const Settings& settings, platform::WebResponse& response) {
    Step step = Step::done;
    while (step == Step::done) {
        switch (stage_) {
        case Stage::idle:
            step = fail("the WebPassword changed, or an update or wget started");
            break;
        case Stage::description:
            step = add_description(settings, response);
            break;
        case Stage::settings:
            step = add_settings(settings, response);
            break;
        case Stage::records:
        case Stage::files:
            step = file_ != File::passed ? add_file(response)
                   : response.size != 0U ? Step::piece_full
                                         : find_file();
            break;
        case Stage::end_mark:
            if (room(response) < 2U * kBlockSize) {
                step = Step::piece_full;
                break;
            }
            response.size += 2U * kBlockSize; // Two empty blocks end an archive.
            response.outcome = platform::WebOutcome::last;
            stage_ = Stage::idle;
            return;
        }
    }
    if (step == Step::failed)
        stage_ = Stage::idle;
    response.outcome =
        step == Step::failed ? platform::WebOutcome::broken : platform::WebOutcome::more;
}

BackupStream::Step BackupStream::fail(const char* const reason) const {
    AddLog(LogLevel::error, "WEB: backup stopped: %s", reason);
    return Step::failed;
}

/** @brief Adds the text file that tells what the backup holds, and the settings record's header. */
BackupStream::Step BackupStream::add_description(
    const Settings& settings, platform::WebResponse& response) {
    char date[32] = "unknown";
    const auto now = filesystem::local_time();
#if USE_TIME
    if (now != 0U) {
        const auto civil = TimeService::civil_time(now);
        std::snprintf(date, sizeof(date), "%04u-%02u-%02uT%02u:%02u:%02u", civil.year, civil.month,
            civil.day, civil.hour, civil.minute, civil.second);
    }
#endif
    // Without a record the live settings are defaults, which must not pass for the user's.
    size_ = 0U;
    if (settings.generation() != 0U) {
        size_ = static_cast<std::uint32_t>(settings.export_record(nullptr));
        if (size_ == 0U)
            return fail("no memory");
    }
    const auto network = platform::network_info();
    const auto& info = platform::info();
    // The header needs the size, so it follows the text.
    const auto capacity = room(response) - 2U * kBlockSize;
    auto size = static_cast<std::size_t>(
        std::snprintf(response.body.data() + response.size + kBlockSize, capacity,
            "Newmota backup\n"
            "Format: 1\n"
            "Firmware: %s\n"
            "Target: %s\n"
            "Chip: %s\n"
            "MAC: %s\n"
            "Host name: %s\n"
            "Date: %s\n"
            "Settings: %s\n"
            "Files: %s\n"
            "Totals and counts: %s\n"
            "Left out: relay and light state, boot count, web certificate, Matter data, SD card, "
            "empty folders, /.*, /tlskey, /_matter_*\n"
            "Unusable records:",
            info.framework_version(), info.target(), info.chip(), network.mac, network.hostname,
            date, size_ != 0U ? "included" : "missing, none were loaded or saved",
            files_ ? "included" : "left out",
            values_saved_ ? "current" : "older ones, saving them failed"));
    bool complete = true;
    for (const auto* owner = OwnedRecord::first(); owner != nullptr && size < capacity;
        owner = owner->next()) {
        RecordFile file{owner->spec()};
        const auto loaded = file.load();
        if (loaded.payload() != nullptr || loaded.state == RecordState::absent)
            continue;
        complete = false;
        const auto name = record_name(owner->spec().path);
        size += static_cast<std::size_t>(
            std::snprintf(response.body.data() + response.size + kBlockSize + size, capacity - size,
                " %.*s", static_cast<int>(name.size()), name.data()));
    }
    if (size < capacity)
        size += static_cast<std::size_t>(
            std::snprintf(response.body.data() + response.size + kBlockSize + size, capacity - size,
                "%s\n", complete ? " none" : ""));
    if (size >= capacity || !add_header(response, "newmota-backup.txt", size, now))
        return fail("no room");
    response.size += padded(size);
    if (size_ != 0U)
        (void)add_header(response, "records/settings", size_, now);
    stage_ = Stage::settings;
    return Step::done;
}

/** @brief Adds the settings record, encoded at once into a piece of its own. */
BackupStream::Step BackupStream::add_settings(
    const Settings& settings, platform::WebResponse& response) {
    // path_ holds the file name of the download until the first piece is sent.
    if (response.size != 0U)
        return Step::piece_full;
    if (size_ != 0U) {
        if (settings.export_record(response.body.data()) != size_)
            return fail("the settings record changed its size, or no memory");
        response.size = padded(size_);
    }
    stage_ = Stage::records;
    std::strcpy(path_.data(), "/.newmota/");
    return Step::done;
}

BackupStream::Step BackupStream::find_file() {
    for (;;) {
        const std::string_view path{path_.data()};
        const auto slash = path.rfind('/');
        const auto folder = path.substr(0U, std::max<std::size_t>(slash, 1U));
        const bool records = stage_ == Stage::records;
        Search search{path.substr(slash + 1U), slash == 0U, records};
        if (filesystem::list(folder, visit, &search) != filesystem::DirectoryResult::listed) {
            filesystem::EntryType type{};
            std::uint32_t size{};
            const auto state = filesystem::stat(folder, type, size);
            if (state != filesystem::ReadResult::not_found &&
                (state != filesystem::ReadResult::succeeded ||
                    type == filesystem::EntryType::directory))
                return fail("cannot list a folder");
            search.size = 0U; // The folder has been removed.
        }
        if (search.size == 0U) {
            if (records) {
                stage_ = files_ ? Stage::files : Stage::end_mark;
                std::strcpy(path_.data(), "/");
                return Step::done;
            }
            if (slash == 0U) {
                stage_ = Stage::end_mark;
                return Step::done;
            }
            path_[slash] = '\0'; // Go on behind this folder.
            continue;
        }
        const bool is_folder = search.type == filesystem::EntryType::directory;
        auto end = slash + 1U + search.size;
        if (end + (is_folder ? 1U : 0U) >= path_.size())
            return fail("a path is too long");
        std::memcpy(path_.data() + slash + 1U, search.name.data(), search.size);
        if (is_folder)
            path_[end++] = '/';
        path_[end] = '\0';
        const auto choice = records     ? choose_record(path_.data())
                            : is_folder ? Choice::no
                                        : Choice::yes;
        if (choice == Choice::unreadable)
            return fail("a record could not be read, or no memory");
        if (choice == Choice::yes) {
            file_ = File::waiting;
            return Step::done;
        }
    }
}

BackupStream::Step BackupStream::add_file(platform::WebResponse& response) {
    filesystem::FileReader reader{};
    const auto opened = filesystem::open_reader(path_.data(), reader);
    if (opened == filesystem::ReadResult::not_found && file_ == File::waiting) {
        file_ = File::passed;
        return Step::done;
    }
    Step step = Step::failed;
    if (opened == filesystem::ReadResult::succeeded) {
        step = add_file_data(reader, response);
        (void)filesystem::close(reader);
    }
    if (step == Step::failed)
        AddLog(
            LogLevel::error, "WEB: backup stopped: %s changed or cannot be stored", path_.data());
    return step;
}

BackupStream::Step BackupStream::add_file_data(
    filesystem::FileReader& reader, platform::WebResponse& response) {
    using filesystem::ReadResult;
    std::uint32_t size{};
    std::uint32_t block{};
    if (filesystem::file_size(reader, size) != ReadResult::succeeded ||
        filesystem::last_block(reader, block) != ReadResult::succeeded)
        return Step::failed;
    if (file_ == File::waiting) {
        std::array<char, 5U + sizeof(path_)> name;
        const auto record = record_name(path_.data());
        if (stage_ == Stage::records)
            std::snprintf(name.data(), name.size(), "records/%.*s", static_cast<int>(record.size()),
                record.data());
        else
            std::snprintf(name.data(), name.size(), "files%s", path_.data());
        std::uint32_t modified{};
        (void)filesystem::last_modified(path_.data(), modified);
        if (!add_header(response, name.data(), size, modified))
            return Step::failed;
        file_ = File::open;
        offset_ = 0U;
        size_ = size;
        last_block_ = block;
    } else if (size != size_ || block != last_block_ ||
               filesystem::seek(reader, offset_) != ReadResult::succeeded) {
        return Step::failed;
    }
    const auto wanted = std::min<std::size_t>(room(response), size_ - offset_);
    std::size_t received{};
    if (wanted != 0U && (filesystem::read(reader, response.body.data() + response.size, wanted,
                             received) != ReadResult::succeeded ||
                            received != wanted))
        return Step::failed;
    response.size += padded(wanted);
    offset_ += static_cast<std::uint32_t>(wanted);
    if (offset_ != size_)
        return Step::piece_full;
    // A save during the backup makes the other file of a record newer. It must not follow as well.
    const auto last = std::strlen(path_.data()) - 1U;
    if (stage_ == Stage::records && path_[last - 1U] == '.')
        path_[last] = 'b';
    file_ = File::passed;
    return Step::done;
}

} // namespace newmota
