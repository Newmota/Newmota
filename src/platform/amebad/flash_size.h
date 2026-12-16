/*
  flash_size.h - proven AmebaD flash size

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <cstdint>

namespace newmota::platform::amebad_detail {

/**
 * @brief Returns the flash size proven by the JEDEC ID and the mirror probe, resolved once.
 *
 * Never less than the catalog size the partition layout describes.
 */
[[nodiscard]] std::uint32_t flash_capacity();

} // namespace newmota::platform::amebad_detail
