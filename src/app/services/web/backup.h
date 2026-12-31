/*
  backup.h - device backup as a streamed tar archive for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include "core/storage/filesystem.h"
#include "newmota/platform/web.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace newmota {

class Settings;

/** @brief The folder of all records in the archive. */
inline constexpr std::string_view kBackupRecords{"records/"};
/** @brief The name of the settings record, which is encoded without the state of the device. */
inline constexpr std::string_view kSettingsRecord{"settings"};

/** @brief Whether a backup leaves out the file @p path: internal files, keys and the SD card. */
[[nodiscard]] bool backup_leaves_out(std::string_view path);

/**
 * @brief Writes the backup of the device as a plain ustar archive, one web response at a time.
 *
 * Between two pieces it keeps only names and numbers, no open file and no heap, so a client may
 * vanish at any time. Each file starts a new piece, so one that fits into it is never split. A
 * longer file is checked each time it is opened; when it has changed, the backup ends as broken.
 */
class BackupStream final {
  public:
    /**
     * @brief Starts a backup in place of an unfinished one and sets the headers of its response.
     * @param files Whether the user files in flash are included.
     * @param values_saved Whether the stored totals and counts are current; the text file tells it.
     */
    void begin(bool files, bool values_saved, platform::WebResponse& response);
    /** @brief Writes the next piece into an empty response body; broken after end(). */
    void next(const Settings& settings, platform::WebResponse& response);

    /** @brief Ends the backup for a new WebPassword or an update; its next piece is broken. */
    void end() { stage_ = Stage::idle; }

  private:
    enum class Stage : std::uint8_t { idle, description, settings, records, files, end_mark };
    /** @brief The file that path_ names. */
    enum class File : std::uint8_t {
        passed,  /**< Finished or skipped; the next one follows it by name. */
        waiting, /**< Found, but not yet in the archive. */
        open,    /**< Its header and the first offset_ bytes are sent. */
    };
    enum class Step : std::uint8_t { done, piece_full, failed };

    [[nodiscard]] Step add_description(const Settings& settings, platform::WebResponse& response);
    [[nodiscard]] Step add_settings(const Settings& settings, platform::WebResponse& response);
    /** @brief Moves path_ to the next record or file by name, or ends the stage. */
    [[nodiscard]] Step find_file();
    [[nodiscard]] Step add_file(platform::WebResponse& response);
    [[nodiscard]] Step add_file_data(
        filesystem::FileReader& reader, platform::WebResponse& response);
    [[nodiscard]] Step fail(const char* reason) const;

    // The path of the current file. Before the first record it holds the Content-Disposition.
    std::array<char, 192> path_{};
    std::uint32_t offset_{};
    std::uint32_t size_{};
    std::uint32_t last_block_{};
    Stage stage_{Stage::idle};
    File file_{File::passed};
    bool files_{};
    bool values_saved_{};
};

} // namespace newmota
