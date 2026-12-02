/*
  socket_core.h - lwIP core access shared by the Berry sockets

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file socket_core.h
 * @brief Core dispatch and bounded DNS for udp_socket.cpp and tcp_socket.cpp.
 */
#pragma once

extern "C" {
#include "lwip/ip_addr.h"
}

namespace newmota::platform {

/** @brief Tests that the network stack runs and on_core can be used. */
[[nodiscard]] bool sockets_ready();

/** @brief Runs a short operation with the core's ownership, without waiting for network I/O.
 *
 * Only the application task calls this, after sockets_ready() returned true.
 */
void on_core(void (*function)(void*), void* argument);

/** @brief Resolves numeric hosts immediately and bounds a hostname lookup to one second. */
[[nodiscard]] bool resolve_host(const char* host, ip_addr_t& address);

} // namespace newmota::platform
