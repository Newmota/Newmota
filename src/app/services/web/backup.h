/*
  backup.h - records of the device as a tar archive

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file backup.h
 * @brief Packs the settings and driver records for `/dl`; the page restores the archive.
 */

#pragma once

#include <cstddef>
#include <memory>

namespace newmota::web {

/** @brief Packs all records; null without memory for them or when one could not be read. */
[[nodiscard]] std::unique_ptr<char[]> pack_records(std::size_t& size);

} // namespace newmota::web
