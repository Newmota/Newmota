/*
  tcp_socket.h - portable TCP sockets for Berry scripts

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file tcp_socket.h
 * @brief Nonblocking TCP connections and listeners with bounded buffers.
 *
 * Every function belongs to the application task. A null handle is a closed socket.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace newmota::platform {

struct TcpSocket;
struct TcpListener;

/** @brief One consistent view of a connection. */
struct TcpSocketStatus {
    bool connecting{};
    bool connected{}; ///< Stays set after the remote end closed while received bytes are unread.
    bool open{};      ///< Can still send, also after the remote end closed its own direction.
    bool writable{};  ///< A write can accept at least one byte now.
    std::size_t available{};
};

/** @brief Numeric addresses and host-order ports of a connection. */
struct TcpSocketAddresses {
    char local[46]{};
    char remote[46]{};
    std::uint16_t local_port{};
    std::uint16_t remote_port{};
};

/** @brief Closes a previous connection and starts a new one; DNS waits up to one second. */
[[nodiscard]] bool tcp_socket_connect(TcpSocket*& socket, const char* host, std::uint16_t port);

/** @brief Reports the current state. */
[[nodiscard]] TcpSocketStatus tcp_socket_status(const TcpSocket* socket);

/** @brief Queues as many bytes as the send limits allow and returns their number. */
[[nodiscard]] std::size_t tcp_socket_write(TcpSocket* socket, const void* data, std::size_t size);

/** @brief Copies and consumes up to size received bytes and returns their number. */
[[nodiscard]] std::size_t tcp_socket_read(TcpSocket* socket, void* data, std::size_t size);

/** @brief Turns Nagle's algorithm off or on. */
void tcp_socket_set_nodelay(TcpSocket* socket, bool nodelay);

/** @brief Copies both addresses; false when the connection no longer exists. */
[[nodiscard]] bool tcp_socket_addresses(const TcpSocket* socket, TcpSocketAddresses& addresses);

/** @brief Closes the connection, delivers queued output, and clears the handle. */
void tcp_socket_close(TcpSocket*& socket);

/** @brief Resets the connection, drops queued output, and clears the handle. */
void tcp_socket_abort(TcpSocket*& socket);

/** @brief Listens on all local addresses; null when the port or a listener is unavailable. */
[[nodiscard]] TcpListener* tcp_listener_open(std::uint16_t port);

/** @brief Takes the longest waiting client; null when none waits or no connection is free. */
[[nodiscard]] TcpSocket* tcp_listener_accept(TcpListener* listener);

/** @brief Stops listening and resets waiting clients. Accepted connections stay open. */
void tcp_listener_close(TcpListener*& listener);

} // namespace newmota::platform
