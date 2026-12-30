/*
  web_esp_server.cpp - the ESP web server on POSIX sockets, for test_web_tls_server.py

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file web_esp_server.cpp
 * @brief Runs the ESP web adapter with the real esp_http_server of an ESP-IDF version.
 *
 * The main thread is the application. It answers:
 * - POST /echo with the request body;
 * - GET /large with kLargeSize bytes;
 * - GET /pieces with kPieces full pieces and a short one;
 * - GET /broken with two pieces and no end, GET /endless with pieces until the client goes;
 * - GET /late with one piece and the second one after the adapter's time limit;
 * - GET /out-of-memory with an empty body, and lets the next TLS session allocation fail.
 *
 * The argument is the speed of the clock in comparison with real time.
 */
#include "newmota/platform/platform.h"
#include "newmota/platform/web.h"
#include "newmota/platform/web_tls_identity_der.h"
#include "services/web/web_tls_certificate.h"

#include "freertos/task.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <new>
#include <poll.h>
#include <random>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <vector>

// The HTTP server uses fixed ports. Its sources call these instead of bind() and sendto(), so
// that the system chooses the ports.
extern "C" int test_bind(int socket, const sockaddr* address, socklen_t length);
extern "C" ssize_t test_sendto(int socket, const void* data, std::size_t size, int flags,
    const sockaddr* address, socklen_t length);

namespace {

constexpr std::size_t kLargeSize = 2'000'000;
constexpr std::uint32_t kPieces = 50;
constexpr int kSmallSendBuffer = 4096;

std::int64_t time_scale = 1;
std::atomic<bool> fail_allocation{false};
int control_socket{};
sockaddr_in control{};

void require(const bool condition, const char* const what) {
    if (condition)
        return;
    std::printf("failed: %s\n", what);
    std::exit(1);
}

void answer(newmota::platform::WebExchange& exchange, const std::vector<char>& large) {
    const auto& request = exchange.request;
    auto& response = exchange.response;
    const std::string_view path{request.path.data()};
    require(request.secure, "a secure request");
    if (path == "/echo") {
        require(request.body_size <= response.body.size(), "response size");
        std::memcpy(response.body.data(), request.body.data(), request.body_size);
        response.size = request.body_size;
    } else if (path == "/large") {
        response.asset = large.data();
        response.size = large.size();
    } else if (path == "/pieces" || path == "/broken" || path == "/endless" || path == "/late") {
        using newmota::platform::WebOutcome;
        response.disposition = "attachment; filename=\"pieces\"";
        response.outcome = path == "/pieces" && request.piece == kPieces ? WebOutcome::last
                           : path == "/broken" && request.piece == 2U    ? WebOutcome::broken
                                                                         : WebOutcome::more;
        response.size = response.outcome == WebOutcome::last ? 3U : response.body.size();
        response.body.fill(static_cast<char>('a' + request.piece % 26U));
        if (path == "/late" && request.piece == 1U) {
            const auto start = newmota::platform::monotonic_milliseconds();
            while (newmota::platform::monotonic_milliseconds() - start < 14000U)
                vTaskDelay(1);
        }
    } else if (path == "/out-of-memory") {
        fail_allocation = true;
    } else {
        response.status = 404;
    }
}

} // namespace

// Only web_tls_socket.cpp uses the nothrow form.
void* operator new(const std::size_t size, const std::nothrow_t&) noexcept {
    return fail_allocation.exchange(false) ? nullptr : ::operator new(size);
}

int test_bind(const int socket, const sockaddr* const address, const socklen_t length) {
    sockaddr_in any = *reinterpret_cast<const sockaddr_in*>(address);
    any.sin_port = 0;
    any.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int result = bind(socket, reinterpret_cast<const sockaddr*>(&any), length);
    socklen_t size = sizeof(any);
    (void)getsockname(socket, reinterpret_cast<sockaddr*>(&any), &size);
    int type{};
    socklen_t type_size = sizeof(type);
    (void)getsockopt(socket, SOL_SOCKET, SO_TYPE, &type, &type_size);
    if (type == SOCK_DGRAM) {
        control_socket = socket;
        control = any;
        return result;
    }
    // Accepted sockets inherit it. A full send buffer makes the retry values appear.
    (void)setsockopt(socket, SOL_SOCKET, SO_SNDBUF, &kSmallSendBuffer, sizeof(kSmallSendBuffer));
    std::printf("port %u\n", static_cast<unsigned>(ntohs(any.sin_port)));
    return result;
}

ssize_t test_sendto(const int socket, const void* const data, const std::size_t size,
    const int flags, const sockaddr*, const socklen_t length) {
    const auto result =
        sendto(socket, data, size, flags, reinterpret_cast<const sockaddr*>(&control), length);
    // lwIP's own task delivers the message at once. Without that, httpd can see a waiting client
    // again before its order to close the oldest session, and gives the order twice.
    pollfd delivered{control_socket, POLLIN, 0};
    (void)poll(&delivered, 1, 1000);
    return result;
}

BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*const run)(void*), const char*, std::uint32_t,
    void* const context, int, TaskHandle_t*, BaseType_t, std::uint32_t) {
    std::thread{run, context}.detach();
    return pdPASS;
}

TickType_t xTaskGetTickCount() {
    return newmota::platform::monotonic_milliseconds();
}

void vTaskDelay(const TickType_t ticks) {
    std::this_thread::sleep_for(std::chrono::milliseconds{ticks});
}

void esp_fill_random(void* const destination, const std::size_t size) {
    std::random_device source;
    auto* const bytes = static_cast<std::uint8_t*>(destination);
    for (std::size_t index = 0; index < size; ++index)
        bytes[index] = static_cast<std::uint8_t>(source());
}

std::uint32_t newmota::platform::monotonic_milliseconds() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count() * time_scale);
}

int main(const int count, const char* const* const arguments) {
    (void)std::signal(SIGPIPE, SIG_IGN);
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    if (count > 1)
        time_scale = std::atoi(arguments[1]);

    namespace platform = newmota::platform;
    static platform::WebTlsIdentity identity;
    require(!platform::web_start(nullptr), "no server without an identity");
    require(!platform::web_start(&identity), "an empty identity is refused");
    std::uint8_t seed[newmota::kWebTlsSeedSize];
    esp_fill_random(seed, sizeof(seed));
    require(newmota::create_web_tls_identity(seed, {"newmota-test", "127.0.0.1", ""}, identity),
        "identity");
    std::vector<char> large(kLargeSize);
    for (std::size_t index = 0; index < large.size(); ++index)
        large[index] = static_cast<char>(index % 251U);
    require(platform::web_start(&identity), "server");

    for (;;) {
        if (auto* const exchange = platform::web_request()) {
            answer(*exchange, large);
            platform::web_complete();
        }
        vTaskDelay(1);
    }
}
