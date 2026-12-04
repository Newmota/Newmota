/*
  web_tls_server.cpp - the web TLS socket server on POSIX sockets, for test_web_tls_server.py

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file web_tls_server.cpp
 * @brief Serves one client after another, like the Beken and Bouffalo web adapters.
 *
 * A request is a 4-byte big-endian size and that many bytes, which come back unchanged. The size
 * kCloseRequest makes the server close the connection. Each connection prints one result line.
 */
#include "newmota/platform/platform.h"
#include "newmota/platform/web_tls_socket.h"
#include "services/web/web_tls_certificate.h"

#include <arpa/inet.h>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <netinet/in.h>
#include <random>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

namespace {

namespace tls = newmota::platform::web_tls_socket;

constexpr std::uint32_t kCloseRequest = 0xFFFFFFFFU;
constexpr int kSmallSendBuffer = 4096;
// The clock runs faster than real time, so that the handshake limit passes quickly.
constexpr std::int64_t kTimeScale = 8;

bool random_works = true;

/** @brief Reads the whole size; otherwise returns the result that ended the connection. */
int read_all(tls::Session& session, std::uint8_t* const data, const std::size_t size) {
    constexpr std::size_t kChunk = 1000; // Less than a record, so decrypted bytes stay behind.
    std::size_t offset = 0;
    while (offset < size) {
        const int count = tls::read_tls(session, data + offset, std::min(kChunk, size - offset));
        if (count == tls::retry_read || count == tls::retry_write)
            tls::wait_retry(session, count);
        else if (count <= 0)
            return count;
        else
            offset += static_cast<std::size_t>(count);
    }
    return 1;
}

int write_all(tls::Session& session, const std::uint8_t* const data, const std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const int count = tls::write_tls(session, data + offset, size - offset);
        if (count == tls::retry_read || count == tls::retry_write)
            tls::wait_retry(session, count);
        else if (count <= 0)
            return count;
        else
            offset += static_cast<std::size_t>(count);
    }
    return 1;
}

/** @brief Answers requests until the connection ends; returns the last result. */
int serve(tls::Session& session) {
    for (;;) {
        std::uint8_t header[4];
        int result = read_all(session, header, sizeof(header));
        if (result <= 0)
            return result;
        const std::uint32_t size = static_cast<std::uint32_t>(header[0]) << 24U |
                                   static_cast<std::uint32_t>(header[1]) << 16U |
                                   static_cast<std::uint32_t>(header[2]) << 8U | header[3];
        if (size == kCloseRequest)
            return 1;
        std::vector<std::uint8_t> body(size);
        result = read_all(session, body.data(), body.size());
        if (result > 0)
            result = write_all(session, body.data(), body.size());
        if (result <= 0)
            return result;
    }
}

void require(const bool condition, const char* const what) {
    if (condition)
        return;
    std::printf("failed: %s\n", what);
    std::exit(1);
}

void set_timeout(const int socket, const int option, const int milliseconds) {
    timeval timeout{};
    timeout.tv_usec = milliseconds * 1000;
    require(setsockopt(socket, SOL_SOCKET, option, &timeout, sizeof(timeout)) == 0, "timeout");
}

} // namespace

namespace newmota::platform {

std::uint32_t monotonic_milliseconds() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count() * kTimeScale);
}

bool web_random(void* const destination, const std::size_t size) {
    std::random_device source;
    auto* const bytes = static_cast<std::uint8_t*>(destination);
    for (std::size_t index = 0; index < size; ++index)
        bytes[index] = static_cast<std::uint8_t>(source());
    return random_works;
}

} // namespace newmota::platform

int main() {
    (void)std::signal(SIGPIPE, SIG_IGN);
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    static newmota::platform::WebTlsIdentity identity;
    require(!tls::start_server(identity), "an empty identity is refused");
    std::uint8_t seed[newmota::kWebTlsSeedSize];
    (void)newmota::platform::web_random(seed, sizeof(seed));
    require(newmota::create_web_tls_identity(seed, {"newmota-test", "127.0.0.1", ""}, identity),
        "identity");
    random_works = false;
    require(!tls::start_server(identity), "no server without random values");
    random_works = true;
    require(tls::start_server(identity), "server");

    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    require(listener >= 0 && bind(listener, reinterpret_cast<sockaddr*>(&address), length) == 0 &&
                listen(listener, 1) == 0 &&
                getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0,
        "listener");
    random_works = false;
    require(tls::accept_client(listener) == nullptr, "no session without random values");
    random_works = true;
    std::printf("port %u\n", static_cast<unsigned>(ntohs(address.sin_port)));

    for (;;) {
        const int client = accept(listener, nullptr, nullptr);
        require(client >= 0, "accept");
        // A full send buffer and short timeouts make the retry values appear.
        (void)setsockopt(
            client, SOL_SOCKET, SO_SNDBUF, &kSmallSendBuffer, sizeof(kSmallSendBuffer));
        set_timeout(client, SO_RCVTIMEO, 50);
        set_timeout(client, SO_SNDTIMEO, 50);
        auto* const session = tls::accept_client(client);
        if (session != nullptr)
            std::printf("ended %d\n", serve(*session));
        else
            std::printf("refused\n");
        tls::close_tls(session);
        (void)close(client);
    }
}
