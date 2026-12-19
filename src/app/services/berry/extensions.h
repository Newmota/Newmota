/*
  extensions.h - Berry extensions started at boot

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include "core/command/command.h"
#include "support/json.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace newmota {

class BerryService;

/** @brief The manifest `api` this firmware runs. */
inline constexpr std::int32_t kExtensionApi = 1;
/** @brief JSON tokens for one manifest: room for about 60 members. */
inline constexpr std::size_t kExtensionManifestTokens = 128U;

enum class ExtensionManifestResult : std::uint8_t {
    valid,
    missing,      ///< The first line is no `#@ extension:` line.
    invalid,      ///< Not a JSON object, or `id`, `api` or `class` is missing or of the wrong type.
    id_mismatch,  ///< `id` differs from the file name.
    api_mismatch, ///< `api` is not kExtensionApi.
};

/**
 * @brief Returns the ID of the root directory entry `<id>.next`.
 * @return Empty for disabled files (trailing `_`) and every other name.
 */
[[nodiscard]] std::string_view extension_id(std::string_view name);

/**
 * @brief Checks the first line of a main file, `#@ extension:{...}`, against the file's ID.
 * @param line The line without its line end.
 * @param class_name Receives the NUL-terminated `class` of a valid manifest.
 * @param tokens Caller-owned scratch of kExtensionManifestTokens tokens.
 */
[[nodiscard]] ExtensionManifestResult parse_extension_manifest(std::string_view line,
    std::string_view id, char* class_name, std::size_t capacity, support::JsonToken* tokens);

/**
 * @brief Handles `Ext`: without a payload it lists the running, stopped and disabled IDs;
 * `Ext start|stop|enable|disable|remove <id>` acts on one, live and without a restart. start runs
 * `/<id>.next` as at boot; enable and disable also rename it from and to `/<id>.next_`.
 * @return unknown for another command, otherwise the command status.
 */
[[nodiscard]] CommandStatus dispatch_extensions(
    const CommandRequest& request, BerryService& berry, CommandOutput& output);

/**
 * @brief Writes `{"Ext":<list>}`, the answer of `Ext` with the JSON object @p list; a non-empty
 * @p last_active adds `"LastActive":"<id>"` as the object's last member, left out when only the
 * list fits.
 * @return false, having written nothing, when the list alone would exceed
 * kMaximumCommandResponseLength; also false when the output fails.
 */
[[nodiscard]] bool write_extension_list(
    CommandOutput& output, std::string_view list, std::string_view last_active = {});

/**
 * @brief Retained crash marker. While an extension loads, stops or runs one of its driver methods,
 * its marker is held in RAM that a panic or watchdog reset keeps (platform::set_retained_marker);
 * 0 means none. After such a reset the extension is named as last active, never as the cause.
 * @return The FNV-1a hash of @p id, 1 in place of 0.
 */
[[nodiscard]] std::uint32_t extension_marker(std::string_view id);
/** @brief Returns the marker held now, 0 outside every extension call. */
[[nodiscard]] std::uint32_t active_extension_marker();
/** @brief Holds @p marker; the platform word is written only when it changes. */
void set_active_extension_marker(std::uint32_t marker);
/**
 * @brief Takes the previous run's marker, before any extension runs. It is kept for `Ext`, the
 * web page and the boot log only after a panic or watchdog reset; otherwise there is none.
 */
void begin_extension_markers();

/** @brief Holds a marker for one native call and restores the outer one. A Berry error ends in
 * the call's own protected call, so the destructor always runs. */
class ExtensionMarkerScope final {
  public:
    explicit ExtensionMarkerScope(const std::uint32_t marker) : outer_(active_extension_marker()) {
        set_active_extension_marker(marker);
    }

    ~ExtensionMarkerScope() { set_active_extension_marker(outer_); }

    ExtensionMarkerScope(const ExtensionMarkerScope&) = delete;
    ExtensionMarkerScope& operator=(const ExtensionMarkerScope&) = delete;

  private:
    std::uint32_t outer_;
};

class ExtensionService final {
  public:
    /** @brief Binds extension starts to the persistent Berry VM. */
    constexpr explicit ExtensionService(BerryService& berry) : berry_(berry) {}

    /**
     * @brief Starts every `/<id>.next` once, in the order of their IDs, each in its own protected
     * call; runs before autoexec.be, as Tasmota loads its `.tapp` files. Skipped, as
     * autoexec.be, when the boot guard reports a boot loop. First logs the extension that was
     * last active before a panic or watchdog reset.
     */
    void poll();

  private:
    BerryService& berry_;
    bool done_{};
};

} // namespace newmota
