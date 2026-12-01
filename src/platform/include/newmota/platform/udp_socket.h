/*
  udp_socket.h - portable UDP sockets for Berry scripts

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file udp_socket.h
 * @brief Synchronous UDP operations and one nonblocking receive slot per socket.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace newmota::platform {

struct UdpSocket;

/** @brief Largest supported nonempty UDP payload, matching Tasmota's packet buffer. */
inline constexpr std::size_t kUdpSocketPayloadSize = 1460;

/** @brief Numeric sender address and host-order port of one datagram. */
struct UdpSocketPeer {
    char address[46]{};
    std::uint16_t port{};
};

/** @brief Enables socket creation after the native network stack has initialized. */
void udp_socket_enable();

/** @brief Binds a socket, using a wildcard for an empty host and an ephemeral port for zero. */
[[nodiscard]] bool udp_socket_begin(
    UdpSocket*& socket, const char* host, std::uint16_t port, bool multicast);

/** @brief Sends one datagram. A null host selects the joined multicast group. */
[[nodiscard]] bool udp_socket_send(
    UdpSocket*& socket, const char* host, std::uint16_t port, const void* data, std::size_t size);

/** @brief Returns the pending payload length, or zero when no datagram is queued. */
[[nodiscard]] std::size_t udp_socket_available(const UdpSocket* socket);

/** @brief Copies and consumes one datagram when the destination size matches. */
[[nodiscard]] bool udp_socket_read(
    UdpSocket* socket, void* data, std::size_t size, UdpSocketPeer& peer);

/** @brief Releases the receive buffer, PCB, and multicast membership, and clears the handle. */
void udp_socket_close(UdpSocket*& socket);

} // namespace newmota::platform
