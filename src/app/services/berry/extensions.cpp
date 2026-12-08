/*
  extensions.cpp - Berry extensions started from /ext at boot

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file extensions.cpp
 * @brief Finds the extensions in /ext and checks their manifests; the solidified Extensions
 * class runs each one (extension_class.be).
 */
#include "services/berry/extensions.h"

#include "core/storage/filesystem.h"
#include "core/system/boot_guard.h"
#include "newmota/log.h"
#include "services/berry/berry_service.h"
#include "support/json.h"

extern "C" {
#include "be_sys.h"
}

#include <array>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>

namespace newmota {
namespace {

constexpr std::string_view kDirectory = "/ext";
constexpr std::string_view kPackageSuffix = ".next";
constexpr std::string_view kManifestPrefix = "#@ extension:";
constexpr std::size_t kManifestCapacity = 1024U; ///< The first line, without its line end.
constexpr std::size_t kPathCapacity = 192U;      ///< As the filesystem's path limit.
constexpr std::size_t kClassCapacity = 64U;

constexpr const char* kManifestErrors[] = {
    "",
    "no manifest in the first line",
    "invalid manifest",
    "manifest id differs from the file name",
    "manifest api not supported",
};

/** @brief Names of the boot load, on the heap while it runs. */
struct ExtensionWork final {
    std::array<char, kPathCapacity> previous{}, name{}, main{};
    std::array<char, kClassCapacity> class_name{};
    bool listed{}; ///< `previous` holds the last name started.
    bool found{};
};

/** @brief Manifest scratch, freed before the main file is compiled. */
struct ManifestScratch final {
    std::array<char, kManifestCapacity + 3U> line; ///< With CR LF and the NUL.
    std::array<support::JsonToken, kExtensionManifestTokens> tokens;
};

/** @brief Keeps the smallest extension name after `previous`; one pass per extension keeps
 * the name order without a list of names. */
bool VisitExtension(void* const context, const filesystem::DirectoryEntry& entry) {
    auto& work = *static_cast<ExtensionWork*>(context);
    const auto id = extension_id(entry.name);
    if (entry.type != filesystem::EntryType::file || id.empty()) {
        return true;
    }
    if (entry.name.size() >= work.name.size()) {
        if (!work.listed) { // The first pass visits every entry, so this logs once.
            AddLog(LogLevel::error, "EXT: %.*s: name too long", static_cast<int>(id.size()),
                id.data());
        }
        return true;
    }
    if ((work.listed && entry.name <= std::string_view{work.previous.data()}) ||
        (work.found && entry.name >= std::string_view{work.name.data()})) {
        return true;
    }
    std::memcpy(work.name.data(), entry.name.data(), entry.name.size());
    work.name[entry.name.size()] = '\0';
    work.found = true;
    return true;
}

/** @brief Reads and checks the manifest in the first line of the main file.
 * @return nullptr for a valid manifest, otherwise the reason to log.
 */
[[nodiscard]] const char* CheckManifest(ExtensionWork& work, const std::string_view id) {
    const std::unique_ptr<ManifestScratch> scratch{new (std::nothrow) ManifestScratch};
    if (!scratch) {
        return "no memory for the manifest";
    }
    void* const file = be_fopen(work.main.data(), "r");
    if (file == nullptr) {
        return "cannot open the main file";
    }
    const char* const text =
        be_fgets(file, scratch->line.data(), static_cast<int>(scratch->line.size()));
    (void)be_fclose(file);
    std::string_view line = text == nullptr ? std::string_view{} : std::string_view{text};
    // be_fgets ends a last line without a line end with a newline while there is room, so a
    // line without one filled the buffer.
    const bool ended = line.empty() || line.back() == '\n';
    if (!line.empty() && ended) {
        line.remove_suffix(line.size() > 1U && line[line.size() - 2U] == '\r' ? 2U : 1U);
    }
    if (!ended || line.size() > kManifestCapacity) {
        return line.substr(0U, kManifestPrefix.size()) == kManifestPrefix
                   ? "manifest longer than 1 KiB"
                   : kManifestErrors[static_cast<std::size_t>(ExtensionManifestResult::missing)];
    }
    const auto result = parse_extension_manifest(
        line, id, work.class_name.data(), work.class_name.size(), scratch->tokens.data());
    return result == ExtensionManifestResult::valid
               ? nullptr
               : kManifestErrors[static_cast<std::size_t>(result)];
}

/** @brief Checks and starts the extension in `work.name`; failures are logged with its ID. */
void LoadExtension(BerryService& berry, ExtensionWork& work) {
    const std::string_view name{work.name.data()};
    const auto id = extension_id(name);
    const bool package = name.substr(id.size()) == kPackageSuffix;
    const int length =
        package ? std::snprintf(work.main.data(), work.main.size(), "/ext/%s/%.*s.be",
                      work.name.data(), static_cast<int>(id.size()), id.data())
                : std::snprintf(work.main.data(), work.main.size(), "/ext/%s", work.name.data());
    work.name[id.size()] = '\0';
    const char* const id_text = work.name.data();
    AddLog(LogLevel::info, "EXT: starting %s", id_text);
    if (length < 0 || static_cast<std::size_t>(length) >= work.main.size()) {
        AddLog(LogLevel::error, "EXT: %s: name too long", id_text);
        return;
    }
    if (const char* const error = CheckManifest(work, id); error != nullptr) {
        AddLog(LogLevel::error, "EXT: %s: %s", id_text, error);
        return;
    }
    // start_extension logs its own failure.
    (void)berry.start_extension(id_text, work.main.data(), work.class_name.data());
}

} // namespace

std::string_view extension_id(const std::string_view name) {
    for (const std::string_view suffix : {std::string_view{".be"}, kPackageSuffix}) {
        if (name.size() > suffix.size() && name.substr(name.size() - suffix.size()) == suffix) {
            return name.substr(0U, name.size() - suffix.size());
        }
    }
    return {};
}

ExtensionManifestResult parse_extension_manifest(std::string_view line, const std::string_view id,
    char* const class_name, const std::size_t capacity, support::JsonToken* const tokens) {
    if (line.substr(0U, kManifestPrefix.size()) != kManifestPrefix) {
        return ExtensionManifestResult::missing;
    }
    line.remove_prefix(kManifestPrefix.size());
    support::JsonReader json{line, tokens, kExtensionManifestTokens};
    std::size_t root = 0U;
    if (!json.parse(root) || json.token(root).kind != support::JsonKind::object) {
        return ExtensionManifestResult::invalid;
    }
    const auto id_token = json.member(root, "id");
    std::int32_t api = 0;
    std::size_t length = 0U;
    if (id_token >= json.token_count() || json.token(id_token).kind != support::JsonKind::string ||
        !support::json_integer(json, json.member(root, "api"),
            std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max(),
            api) ||
        !support::json_copy_string(
            json, json.member(root, "class"), class_name, capacity, length) ||
        length == 0U) {
        return ExtensionManifestResult::invalid;
    }
    if (json.text(id_token) != id) {
        return ExtensionManifestResult::id_mismatch;
    }
    return api == kExtensionApi ? ExtensionManifestResult::valid
                                : ExtensionManifestResult::api_mismatch;
}

/** @brief Skipped after a boot loop, as autoexec.be; without a retained boot count it runs. */
void ExtensionService::poll() {
    if (done_) {
        return;
    }
    done_ = true;
    if (!filesystem::is_mounted()) {
        return;
    }
    if (boot_guard().reduced()) {
        AddLog(LogLevel::error, "EXT: extensions skipped after %u fast boots",
            static_cast<unsigned int>(boot_guard().restart().count));
        return;
    }
    const std::unique_ptr<ExtensionWork> work{new (std::nothrow) ExtensionWork{}};
    if (!work) {
        AddLog(LogLevel::error, "EXT: no memory to start extensions");
        return;
    }
    while (true) {
        work->found = false;
        if (filesystem::list(kDirectory, VisitExtension, work.get()) !=
                filesystem::DirectoryResult::listed ||
            !work->found) {
            return;
        }
        work->previous = work->name;
        work->listed = true;
        LoadExtension(berry_, *work);
    }
}

} // namespace newmota
