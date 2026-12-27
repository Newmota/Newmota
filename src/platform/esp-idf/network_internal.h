/*
  network_internal.h - ESP-IDF internal Wi-Fi lifecycle declaration

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file network_internal.h
 * @brief ESP-IDF internal Wi-Fi lifecycle declaration.
 */

#pragma once

#include "newmota/platform/network.h"

namespace newmota::platform {
/** @brief Reports whether the ESP-IDF Wi-Fi driver is currently running. */
bool wifi_driver_running();
/**
 * @brief Stops a running radio and keeps the driver and its interfaces.
 * @return true if it ran and start_wifi_radio() has to follow, false if it stays as it is.
 */
[[nodiscard]] bool stop_wifi_radio();
/** @brief Starts the radio again; a SoftAP that was up comes back with it. */
NetworkResult start_wifi_radio();
} // namespace newmota::platform
