/*
  spi_module.h - Berry spi module for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file spi_module.h
 * @brief Declares the lifecycle of the Berry `spi` module.
 */
#pragma once

namespace newmota {
class Hardware;

/** @brief Gives `import spi` the resolved pins; the module itself is constant. */
void install_spi_module(const Hardware* hardware);

/** @brief Ends access to the pins; open devices close when the VM frees their objects. */
void remove_spi_module();

} // namespace newmota
