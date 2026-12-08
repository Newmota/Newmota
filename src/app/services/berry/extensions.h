/*
  extensions.h - Berry extensions started from /ext at boot

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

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
 * @brief Returns the ID of an `/ext` entry: `<id>.be` or `<id>.next`.
 * @return Empty for disabled files (trailing `_`), settings (`.json`) and every other name.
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

class ExtensionService final {
  public:
    /** @brief Binds extension starts to the persistent Berry VM. */
    constexpr explicit ExtensionService(BerryService& berry) : berry_(berry) {}

    /**
     * @brief Starts every extension in `/ext` once, in name order, each in its own protected
     * call; runs before autoexec.be, as Tasmota loads its `.tapp` files. Skipped, as
     * autoexec.be, when the boot guard reports a boot loop.
     */
    void poll();

  private:
    BerryService& berry_;
    bool done_{};
};

} // namespace newmota
