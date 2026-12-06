/*
  tls_client_test.cpp - the TLS client with key pins on POSIX sockets, for test_tls_client.py

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file tls_client_test.cpp
 * @brief Connects once with TlsClient and prints one line per step.
 *
 * Usage: tls-client-test PORT PIN1 PIN2, each pin 64 hex digits or "-" for an empty slot.
 * PIN2 "cert" makes PIN1 a pin of the whole leaf certificate, as the Berry webclient uses.
 * After the handshake the server sends 1000 bytes; the client reads them in small pieces,
 * sends "done", reads "ok" and ends with close_notify.
 */
#include "newmota/platform/crypto_random.h"
#include "newmota/platform/tls_client.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

namespace newmota::platform {

CryptoRandomResult crypto_random(void* const destination, const std::size_t size) {
    if (size == 0U)
        return CryptoRandomResult::success;
    if (destination == nullptr)
        return CryptoRandomResult::invalid_request;
    arc4random_buf(destination, size);
    return CryptoRandomResult::success;
}

} // namespace newmota::platform

namespace {

using newmota::platform::TcpStream;
using newmota::platform::TcpStreamIoResult;
using newmota::platform::TcpStreamIoState;
using newmota::platform::TcpStreamState;
using newmota::platform::TlsClient;

int socket_fd = -1;

TcpStreamState state(void*) {
    return socket_fd < 0 ? TcpStreamState::idle : TcpStreamState::connected;
}

TcpStreamIoResult read(void*, std::uint8_t* const output, const std::size_t capacity) {
    const auto count = recv(socket_fd, output, capacity, 0);
    if (count > 0)
        return {TcpStreamIoState::progressed, static_cast<std::size_t>(count)};
    if (count == 0)
        return {TcpStreamIoState::closed, 0U};
    return {errno == EAGAIN || errno == EWOULDBLOCK ? TcpStreamIoState::would_block
                                                    : TcpStreamIoState::failed,
        0U};
}

TcpStreamIoResult write(void*, const std::uint8_t* const input, const std::size_t size) {
    const auto count = send(socket_fd, input, size, 0);
    if (count >= 0)
        return {TcpStreamIoState::progressed, static_cast<std::size_t>(count)};
    return {errno == EAGAIN || errno == EWOULDBLOCK ? TcpStreamIoState::would_block
                                                    : TcpStreamIoState::failed,
        0U};
}

/** @brief Waits up to 20 ms for input; the client blocks only on reading. */
void wait_socket() {
    pollfd entry{socket_fd, POLLIN, 0};
    (void)poll(&entry, 1, 20);
}

/** @brief Parses a pin argument; "-" leaves the slot empty. */
bool parse_pin(const char* const text, newmota::platform::TlsDigest& pin) {
    if (std::string_view{text} == "-")
        return true;
    if (std::strlen(text) != pin.size() * 2U)
        return false;
    for (std::size_t i = 0U; i < pin.size(); ++i) {
        unsigned value = 0U;
        if (std::sscanf(text + i * 2U, "%2x", &value) != 1)
            return false;
        pin[i] = static_cast<std::uint8_t>(value);
    }
    return true;
}

bool read_exactly(
    TlsClient& tls, std::uint8_t* const output, const std::size_t size, const std::size_t chunk) {
    std::size_t offset = 0U;
    for (int round = 0; offset < size && round < 500; ++round) {
        const auto result = tls.read(output + offset, std::min(chunk, size - offset));
        if (result.state == TcpStreamIoState::progressed)
            offset += result.size;
        else if (result.state == TcpStreamIoState::would_block)
            wait_socket();
        else
            return false;
    }
    return offset == size;
}

} // namespace

int main(const int argc, char** const argv) {
    newmota::platform::TlsKeyPins pins{};
    const bool certificate = argc == 4 && std::string_view{argv[3]} == "cert";
    if (argc != 4 || !parse_pin(argv[2], pins.slots[0]) ||
        (!certificate && !parse_pin(argv[3], pins.slots[1]))) {
        std::fprintf(stderr, "usage: tls-client-test PORT PIN1|- PIN2|-\n");
        return 2;
    }
    const TcpStream stream{nullptr, &state, nullptr, &read, &write, nullptr};
    TlsClient tls;
    // As the MQTT adapter does: the session exists before the TCP connection.
    const auto started = certificate ? tls.start(stream, "localhost", pins.slots[0])
                                     : tls.start(stream, "localhost", pins);
    if (started != newmota::platform::TlsStartResult::started) {
        std::puts("start failed");
        return 1;
    }
    socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    const int one = 1;
#ifdef SO_NOSIGPIPE
    (void)setsockopt(socket_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    (void)one;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(std::atoi(argv[1])));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(socket_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        std::puts("connect failed");
        return 1;
    }
    (void)fcntl(socket_fd, F_SETFL, fcntl(socket_fd, F_GETFL) | O_NONBLOCK);

    auto progress = tls.handshake();
    for (int round = 0; progress == TcpStreamIoState::would_block && round < 500; ++round) {
        wait_socket();
        progress = tls.handshake();
    }
    newmota::platform::TlsDigest key{};
    if (tls.server_key(key)) {
        std::printf("key ");
        for (const auto byte : key)
            std::printf("%02x", byte);
        std::printf("\n");
    }
    if (progress != TcpStreamIoState::progressed) {
        std::printf("failed %d\n", tls.last_error());
        return 0;
    }
    std::puts("connected");

    std::uint8_t data[1000];
    if (!read_exactly(tls, data, 100U, 100U)) {
        std::puts("read failed");
        return 1;
    }
    std::printf("pending %d\n", tls.receive_pending() ? 1 : 0);
    if (!read_exactly(tls, data + 100U, sizeof(data) - 100U, 256U)) {
        std::puts("read failed");
        return 1;
    }
    std::printf("pending %d\n", tls.receive_pending() ? 1 : 0);
    const auto sent = tls.write(reinterpret_cast<const std::uint8_t*>("done"), 4U);
    auto flushed = tls.flush();
    for (int round = 0; flushed == TcpStreamIoState::would_block && round < 500; ++round) {
        wait_socket();
        flushed = tls.flush();
    }
    std::uint8_t reply[2];
    if (sent.state != TcpStreamIoState::progressed || sent.size != 4U ||
        flushed != TcpStreamIoState::progressed || !read_exactly(tls, reply, 2U, 2U) ||
        std::memcmp(reply, "ok", 2U) != 0) {
        std::puts("exchange failed");
        return 1;
    }
    std::puts("exchanged");
    tls.close_notify();
    tls.close();
    close(socket_fd);
    return 0;
}
