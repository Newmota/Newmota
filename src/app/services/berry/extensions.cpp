/*
  extensions.cpp - Berry extensions started at boot

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file extensions.cpp
 * @brief Finds the extensions in / and checks their manifests; the solidified Extensions
 * class runs each one (extension_class.be).
 */
#include "services/berry/extensions.h"

#include "core/storage/filesystem.h"
#include "core/system/boot_guard.h"
#include "newmota/log.h"
#include "newmota/platform/platform.h"
#include "services/berry/berry_service.h"
#include "support/json.h"
#include "support/text.h"

extern "C" {
#include "be_sys.h"
}

#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

namespace newmota {
namespace {

constexpr std::string_view kDirectory = "/";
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

/** @brief Names of a boot load or a command, on the heap while it runs. */
struct ExtensionWork final {
    std::array<char, kPathCapacity> previous{}, name{}, main{};
    std::array<char, kClassCapacity> class_name{};
    BerryErrorText error{};
    std::uint32_t marker{}; ///< The marker FindLastActive() looks for.
    bool listed{};          ///< `previous` holds the last name started.
    bool found{};
};

std::uint32_t active_marker{};      ///< What the platform word holds now.
std::uint32_t last_active_marker{}; ///< The previous run's, after a panic or watchdog reset.

/** @brief Keeps in `work.name` the ID, enabled or disabled, whose marker is `work.marker`. */
bool VisitMarkedExtension(void* const context, const filesystem::DirectoryEntry& entry) {
    auto& work = *static_cast<ExtensionWork*>(context);
    auto name = entry.name;
    if (!name.empty() && name.back() == '_') {
        name.remove_suffix(1U);
    }
    const auto id = extension_id(name);
    if (entry.type != filesystem::EntryType::file || id.empty() || id.size() >= work.name.size() ||
        extension_marker(id) != work.marker) {
        return true;
    }
    std::memcpy(work.name.data(), id.data(), id.size());
    work.name[id.size()] = '\0';
    work.found = true;
    return false;
}

/** @brief Writes the ID of the extension last active before a panic or watchdog reset to
 * `work.name`. Found again in / each time, so nothing is kept but the marker.
 * @return false when there is none or no file in / has its ID.
 */
[[nodiscard]] bool FindLastActive(ExtensionWork& work) {
    if (last_active_marker == 0U) {
        return false;
    }
    work.marker = last_active_marker;
    work.found = false;
    // The visitor stops the listing at the first match.
    (void)filesystem::list(kDirectory, VisitMarkedExtension, &work);
    return work.found;
}

/** @brief Manifest scratch, freed before the main file is compiled. */
struct ManifestScratch final {
    std::array<char, kManifestCapacity + 3U> line; ///< With CR LF and the NUL.
    std::array<support::JsonToken, kExtensionManifestTokens> tokens;
};

/** @brief Keeps the smallest ID after `previous`; one pass per extension keeps the order
 * without a list of IDs. */
bool VisitExtension(void* const context, const filesystem::DirectoryEntry& entry) {
    auto& work = *static_cast<ExtensionWork*>(context);
    const auto id = extension_id(entry.name);
    if (entry.type != filesystem::EntryType::file || id.empty()) {
        return true;
    }
    if (id.size() >= work.name.size()) {
        if (!work.listed) { // The first pass visits every entry, so this logs once.
            AddLog(LogLevel::error, "EXT: %.*s: name too long", static_cast<int>(id.size()),
                id.data());
        }
        return true;
    }
    if ((work.listed && id <= std::string_view{work.previous.data()}) ||
        (work.found && id >= std::string_view{work.name.data()})) {
        return true;
    }
    std::memcpy(work.name.data(), id.data(), id.size());
    work.name[id.size()] = '\0';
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

/** @brief Checks and starts the extension in `work.name`; a failure is logged with its ID.
 * @param skip_running Accepts an ID that runs already, without a log line, for the boot load and
 * `Ext enable`; otherwise it is an error.
 * @return nullptr when it runs as a driver, otherwise the reason.
 */
const char* LoadExtension(BerryService& berry, ExtensionWork& work, const bool skip_running) {
    const char* const id_text = work.name.data();
    const std::string_view id{id_text};
    if (skip_running && berry.extension_running(id_text)) {
        return nullptr;
    }
    const int length =
        std::snprintf(work.main.data(), work.main.size(), "/%s.next/%s.be", id_text, id_text);
    const ExtensionMarkerScope marker{extension_marker(id)};
    AddLog(LogLevel::info, "EXT: starting %s", id_text);
    if (length < 0 || static_cast<std::size_t>(length) >= work.main.size()) {
        AddLog(LogLevel::error, "EXT: %s: name too long", id_text);
        return "name too long";
    }
    if (const char* const error = CheckManifest(work, id); error != nullptr) {
        AddLog(LogLevel::error, "EXT: %s: %s", id_text, error);
        return error;
    }
    // start_extension logs its own failure.
    return berry.start_extension(id_text, work.main.data(), work.class_name.data(), work.error)
               ? nullptr
               : work.error.data();
}

/** @brief Accepts a command ID that names one entry directly in /. */
[[nodiscard]] bool valid_command_id(const std::string_view id) {
    if (id.empty() || id.size() >= kPathCapacity) {
        return false;
    }
    for (const char value : id) {
        const auto character = static_cast<unsigned char>(value);
        if (character == '/' || character < 0x20U || character == 0x7fU) {
            return false;
        }
    }
    return true;
}

/** @brief Looks for `/<id>.next`, then for the disabled `/<id>.next_`.
 * @param path Receives the one found, a view of `work.main`, which holds the disabled path.
 * @return nullptr when found, otherwise the reason.
 */
const char* FindPackage(const std::string_view id, ExtensionWork& work, std::string_view& path) {
    const int length = std::snprintf(
        work.main.data(), work.main.size(), "/%.*s.next_", static_cast<int>(id.size()), id.data());
    if (length < 0 || static_cast<std::size_t>(length) >= work.main.size()) {
        return "name too long";
    }
    const std::string_view disabled{work.main.data(), static_cast<std::size_t>(length)};
    for (const auto candidate : {disabled.substr(0U, disabled.size() - 1U), disabled}) {
        filesystem::EntryType type{};
        std::uint32_t size{};
        const auto stat = filesystem::stat(candidate, type, size);
        if (stat == filesystem::ReadResult::unavailable) {
            return "filesystem unavailable";
        }
        if (stat == filesystem::ReadResult::succeeded && type == filesystem::EntryType::file) {
            path = candidate;
            return nullptr;
        }
    }
    return "not found";
}

#define NEWMOTA_EXTENSION_VERBS(X)                                                                 \
    X(start)                                                                                       \
    X(stop)                                                                                        \
    X(enable)                                                                                      \
    X(disable)                                                                                     \
    X(remove)

NEWMOTA_COMMAND_TABLE(ExtensionVerb, kExtensionVerbs, NEWMOTA_EXTENSION_VERBS);

constexpr const char* kVerbResults[] = {"Started", "Stopped", "Enabled", "Disabled", "Removed"};

/** @brief Runs one verb of `Ext` on the extension in `work.name`. A package reads its members by
 * path while it runs, so disable and remove stop it before they touch the file.
 * @return nullptr when done, otherwise the reason.
 */
const char* RunVerb(BerryService& berry, ExtensionWork& work, const ExtensionVerb verb) {
    const std::string_view id{work.name.data()};
    if (verb != ExtensionVerb::start && verb != ExtensionVerb::enable) {
        const ExtensionMarkerScope marker{extension_marker(id)}; // unload() runs inside the stop.
        bool was_running = false;
        if (!berry.stop_extension(work.name.data(), was_running, work.error)) {
            return work.error.data();
        }
        if (verb == ExtensionVerb::stop) {
            return was_running ? nullptr : "not running";
        }
    }
    std::string_view path;
    if (const char* const error = FindPackage(id, work, path); error != nullptr) {
        return error;
    }
    const std::string_view disabled_path{work.main.data()};
    const bool disabled = path.size() == disabled_path.size();
    constexpr auto kSucceeded = filesystem::MutationResult::succeeded;
    switch (verb) {
    case ExtensionVerb::start:
        return disabled ? "disabled" : LoadExtension(berry, work, false);
    case ExtensionVerb::enable:
        if (disabled && filesystem::rename(path, path.substr(0U, path.size() - 1U)) != kSucceeded) {
            return "rename failed";
        }
        return LoadExtension(berry, work, true);
    case ExtensionVerb::disable:
        // Replaces an older disabled file.
        return disabled || filesystem::rename(path, disabled_path) == kSucceeded ? nullptr
                                                                                 : "rename failed";
    case ExtensionVerb::remove:
        do { // Both files when an enabled and a disabled one exist.
            if (filesystem::remove(path) != kSucceeded) {
                return "remove failed";
            }
        } while (FindPackage(id, work, path) == nullptr);
        return nullptr;
    case ExtensionVerb::stop:
    case ExtensionVerb::count_:
        break;
    }
    return nullptr;
}

/** @brief Writes `{"Ext":{"Id":"<id>","Result":"<result>"}}` or, with an error,
 * `"Error":"<error>"` in place of the result.
 */
[[nodiscard]] CommandStatus WriteResult(CommandOutput& output, const std::string_view id,
    const char* const result, const char* const error) {
    const bool written = output.write("{\"Ext\":{\"Id\":") && output.json_string(id) &&
                         (error == nullptr ? output.format(",\"Result\":\"%s\"}}", result)
                                           : output.write(",\"Error\":") &&
                                                 output.json_string(error) && output.write("}}"));
    return written && error == nullptr ? CommandStatus::handled : CommandStatus::failed;
}

} // namespace

std::string_view extension_id(const std::string_view name) {
    if (name.size() <= kPackageSuffix.size()) {
        return {};
    }
    const std::size_t length = name.size() - kPackageSuffix.size();
    return name.substr(length) == kPackageSuffix ? name.substr(0U, length) : std::string_view{};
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

std::uint32_t extension_marker(const std::string_view id) {
    std::uint32_t hash = 2166136261U;
    for (const char value : id) {
        hash = (hash ^ static_cast<unsigned char>(value)) * 16777619U;
    }
    return hash == 0U ? 1U : hash;
}

std::uint32_t active_extension_marker() {
    return active_marker;
}

void set_active_extension_marker(const std::uint32_t marker) {
    if (marker != active_marker) {
        active_marker = marker;
        platform::set_retained_marker(marker);
    }
}

/** @brief A normal restart or power-on shows nothing, even where the word survived it. */
void begin_extension_markers() {
    const std::uint32_t previous = platform::take_retained_marker();
    const auto reason = platform::restart_reason();
    last_active_marker =
        reason == platform::RestartReason::panic || reason == platform::RestartReason::watchdog
            ? previous
            : 0U;
    active_marker = 0U;
}

/** @brief Skipped after a boot loop, as autoexec.be; without a kept boot count it runs. */
void ExtensionService::poll() {
    if (done_) {
        return;
    }
    done_ = true;
    if (!filesystem::is_mounted()) {
        return;
    }
    // One scratch for the log and the load; FindLastActive() leaves what the load reads unset.
    const std::unique_ptr<ExtensionWork> work{new (std::nothrow) ExtensionWork{}};
    if (work && FindLastActive(*work)) {
        AddLog(LogLevel::info, "EXT: last active before %s: %s",
            platform::restart_reason_name(platform::restart_reason()), work->name.data());
    }
    if (boot_guard().reduced()) {
        AddLog(LogLevel::error, "EXT: extensions skipped after %u fast boots",
            static_cast<unsigned int>(boot_guard().restart().count));
        return;
    }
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
        (void)LoadExtension(berry_, *work, true); // Logged; the next extension continues.
    }
}

bool write_extension_list(
    CommandOutput& output, const std::string_view list, const std::string_view last_active) {
    constexpr std::string_view kPrefix = "{\"Ext\":";
    constexpr std::string_view kLastActive = ",\"LastActive\":";
    if (kPrefix.size() + list.size() + 1U > kMaximumCommandResponseLength) {
        return false;
    }
    // json_string() into a counting output measures the escaped ID. The member goes before the
    // object's closing brace; the list is written without it when it does not fit.
    CommandOutput counter{[](void*, std::string_view) { return true; }, nullptr};
    const bool member = !last_active.empty() && !list.empty() && list.back() == '}' &&
                        counter.json_string(last_active) &&
                        kPrefix.size() + list.size() + kLastActive.size() + counter.size() + 1U <=
                            kMaximumCommandResponseLength;
    return output.write(kPrefix) &&
           output.write(member ? list.substr(0U, list.size() - 1U) : list) &&
           (!member || (output.write(kLastActive) && output.json_string(last_active) &&
                           output.write("}"))) &&
           output.write("}");
}

#define NEWMOTA_EXTENSION_COMMANDS(X) X(Ext)

NEWMOTA_LISTED_COMMAND_TABLE(ExtensionCommand, kExtensionCommands, NEWMOTA_EXTENSION_COMMANDS);

CommandStatus dispatch_extensions(
    const CommandRequest& request, BerryService& berry, CommandOutput& output) {
    if (find_command<ExtensionCommand>(kExtensionCommands, request.name) != ExtensionCommand::Ext) {
        return CommandStatus::unknown;
    }
    const std::unique_ptr<ExtensionWork> work{new (std::nothrow) ExtensionWork{}};
    if (request.is_query()) {
        const bool last_active = work && FindLastActive(*work);
        if (work && berry.list_extensions(output, work->error,
                        last_active ? std::string_view{work->name.data()} : std::string_view{})) {
            return CommandStatus::handled;
        }
        (void)(output.write("{\"Ext\":{\"Error\":") &&
               output.json_string(work ? work->error.data() : "no memory") && output.write("}}"));
        return CommandStatus::failed;
    }
    const auto payload = support::trim_ascii(request.payload);
    const auto separator = payload.find_first_of(" \t");
    if (separator == std::string_view::npos) {
        return CommandStatus::invalid;
    }
    const auto verb = find_command<ExtensionVerb>(kExtensionVerbs, payload.substr(0U, separator));
    const auto id = support::trim_ascii(payload.substr(separator));
    if (verb == ExtensionVerb::count_ || !valid_command_id(id)) {
        return CommandStatus::invalid;
    }
    const char* error = "no memory";
    if (work) {
        std::memcpy(work->name.data(), id.data(), id.size());
        work->name[id.size()] = '\0';
        error = RunVerb(berry, *work, verb);
    }
    return WriteResult(output, id, kVerbResults[static_cast<std::size_t>(verb)], error);
}

} // namespace newmota
