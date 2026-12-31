/*
  restore.h - records of a backup that wait for the next start

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file restore.h
 * @brief Moves the records of an uploaded backup into place before the settings load.
 */

#pragma once

#include <cstdint>

namespace newmota {

/** @brief Holds the uploaded records until the next start; the upload ends with its creation. */
inline constexpr char kRestorePath[] = "/.restore";

enum class RestoreState : std::uint8_t {
    none,   /**< No restore waits. */
    moved,  /**< All records are in place. The folder stays until its owner removes it. */
    failed, /**< A file could not be moved; the next start continues. */
};

/** @brief Moves all waiting records into place. A power cut or an error only repeats the rest. */
[[nodiscard]] RestoreState move_restored_records();

} // namespace newmota
