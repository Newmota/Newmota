/*
  camera_web.cpp - Snapshot and MJPEG endpoint of the BK7258 for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_web.cpp
 * @brief The port-81 server of esp-idf/camera_web.cpp on sockets, with the same answers.
 *
 * One task accepts clients and answers pages and snapshots. A stream request passes its session to
 * a second task, which writes each frame to every viewer. All memory exists only while the endpoint
 * is on. lwIP copies what it sends into internal RAM, up to TCP_SND_BUF per client.
 */
#include "newmota/platform/camera.h"
#include "newmota/platform/camera_web.h"
#include "newmota/platform/web_http.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <new>
#include <string_view>

extern "C" {
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "os/os.h"
}

namespace newmota::platform::camera {
namespace {

using std::string_view;

constexpr std::size_t kSessions = web::kMaxStreams + 1U; // the streams plus a page or snapshot
constexpr int kBacklog = 5;
constexpr std::uint32_t kStackBytes = 4096; // rtos_create_thread() takes bytes.
constexpr std::uint32_t kPollMs = 100; // How soon the server sees a stop or a returned session.
constexpr timeval kSocketTimeout{5, 0};
constexpr int kNoSocket = -1;
constexpr char kText[] = "text/html";
constexpr char kLastChunk[] = "0\r\n\r\n";

/** @brief A client. While streaming is set it belongs to the sender, otherwise to the server. */
struct Session final {
    std::atomic<bool> streaming{};
    int socket{kNoSocket};
    std::uint32_t used{}; // The lowest is the least recently used.
};

struct Server final {
    std::atomic<bool> stopping{};
    std::atomic<std::uint32_t> tasks{};
    int listener{kNoSocket};
    std::uint32_t uses{};
    std::array<Session, kSessions> sessions{};
    std::array<char, web_http::header_limit> request;
};

Server* server{}; // Of the application task, like started.
std::uint32_t started{};

std::size_t viewers() {
    std::size_t count{};
    for (const auto& session : server->sessions)
        count += session.streaming.load() ? 1U : 0U;
    return count;
}

void close_socket(int& socket) {
    if (socket != kNoSocket)
        (void)close(socket);
    socket = kNoSocket;
}

/** @brief Sends everything, or fails when the client takes nothing for the socket timeout. */
bool send_all(const int socket, const void* const data, const std::size_t size, const int flags) {
    const auto* const bytes = static_cast<const char*>(data);
    std::size_t offset{};
    while (offset < size) {
        const auto sent = send(socket, bytes + offset, size - offset, flags);
        if (sent <= 0 || (server->stopping.load() && offset + std::size_t(sent) < size)) {
            // lwIP would keep the unsent data for minutes, and all sockets share its send memory.
            const linger reset{1, 0};
            (void)setsockopt(socket, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
            return false;
        }
        offset += static_cast<std::size_t>(sent);
    }
    return true;
}

/** @brief Sends a complete response. @param headers More header lines, each with its CRLF. */
bool respond(const int socket, const char* const status, const char* const type,
    const char* const headers, const void* const body, const std::size_t size) {
    char head[224];
    const int length = std::snprintf(head, sizeof(head),
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n%s\r\n", status, type,
        unsigned(size), headers);
    return send_all(socket, head, static_cast<std::size_t>(length), MSG_MORE) &&
           send_all(socket, body, size, 0);
}

bool respond(const int socket, const char* const status, const char* const text) {
    return respond(socket, status, kText, "", text, std::strlen(text));
}

bool send_snapshot(const int socket) {
    Frame frame{};
    if (!take(frame, 0U, web::kFrameTimeoutMs))
        return respond(socket, "503 Service Unavailable", web::kNoFrame);
    char headers[96];
    (void)std::snprintf(headers, sizeof(headers),
        "Content-Disposition: %s\r\nCache-Control: no-store\r\n", web::kSnapshotDisposition);
    const bool sent = respond(socket, "200 OK", "image/jpeg", headers, frame.data, frame.size);
    give(frame);
    return sent;
}

/** @brief Answers a stream request and passes the session to the sender. */
bool begin_stream(Session& session) {
    if (viewers() == web::kMaxStreams)
        return respond(session.socket, "503 Service Unavailable", web::kTooManyViewers);
    char head[160];
    const int length = std::snprintf(head, sizeof(head),
        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nTransfer-Encoding: chunked\r\n"
        "Cache-Control: no-store\r\n\r\n",
        web::kStreamType);
    if (!send_all(session.socket, head, static_cast<std::size_t>(length), 0))
        return false;
    session.streaming.store(true);
    return true;
}

/** @brief Answers one request. @return false when the connection has to be closed. */
bool answer(Session& session, const string_view headers) {
    const int socket = session.socket;
    const auto line = headers.substr(0, headers.find("\r\n"));
    const auto method_end = line.find(' ');
    const auto target_end = line.rfind(" HTTP/1.");
    if (method_end == string_view::npos || target_end == string_view::npos ||
        target_end <= method_end) {
        (void)respond(socket, "400 Bad Request", "Bad request syntax");
        return false;
    }
    auto path = line.substr(method_end + 1U, target_end - method_end - 1U);
    path = path.substr(0, path.find('?'));
    const bool index = path == "/";
    const bool snapshot = path == "/snapshot.jpg" || path == "/cam.jpg";
    if (!index && !snapshot && path != "/stream" && path != "/cam.mjpeg") {
        (void)respond(socket, "404 Not Found", "Nothing matches the given URI");
        return false;
    }
    if (line.substr(0, method_end) != "GET") {
        (void)respond(
            socket, "405 Method Not Allowed", "Specified method is invalid for this resource");
        return false;
    }
    if (index)
        return respond(socket, "200 OK", web::kIndex);
    return snapshot ? send_snapshot(socket) : begin_stream(session);
}

/** @brief Reads and answers what a client sent. @return false when the session has to be closed. */
bool serve_client(Session& session) {
    auto& request = server->request;
    std::size_t size{};
    while (!server->stopping.load()) {
        if (const auto end = web_http::header_end(request.data(), size)) {
            if (!answer(session, {request.data(), end}))
                return false;
            size -= end;
            if (size == 0U || session.streaming.load())
                return true;
            std::memmove(request.data(), request.data() + end, size);
            continue;
        }
        if (size == request.size()) {
            (void)respond(session.socket, "431 Request Header Fields Too Large",
                "Header fields are too long");
            return false;
        }
        const auto received = recv(session.socket, request.data() + size, request.size() - size, 0);
        if (received <= 0) {
            if (received < 0 && size != 0U && (errno == EAGAIN || errno == EWOULDBLOCK))
                (void)respond(
                    session.socket, "408 Request Timeout", "Server closed this connection");
            return false;
        }
        size += static_cast<std::size_t>(received);
    }
    return false;
}

/** @brief Accepts a client in place of the least recently used one when all sessions are taken. */
void accept_client() {
    Session* chosen{};
    for (auto& session : server->sessions) {
        if (session.streaming.load())
            continue;
        if (session.socket == kNoSocket) {
            chosen = &session;
            break;
        }
        if (chosen == nullptr || session.used < chosen->used)
            chosen = &session;
    }
    // Never null: there is one session more than streams.
    close_socket(chosen->socket);
    const int client = accept(server->listener, nullptr, nullptr);
    if (client < 0)
        return;
    (void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &kSocketTimeout, sizeof(kSocketTimeout));
    (void)setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &kSocketTimeout, sizeof(kSocketTimeout));
    chosen->socket = client;
    chosen->used = ++server->uses;
}

/** @brief Ends a task; stop_tasks() frees the server after the last one. */
void finish_task() {
    server->tasks.fetch_sub(1U);
    rtos_delete_thread(nullptr);
}

void server_task(void*) {
    while (!server->stopping.load()) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(server->listener, &readable);
        int highest = server->listener;
        std::array<bool, kSessions> waiting{};
        for (std::size_t i = 0; i < kSessions; ++i) {
            const auto& session = server->sessions[i];
            if (session.streaming.load() || session.socket == kNoSocket)
                continue;
            waiting[i] = true;
            FD_SET(session.socket, &readable);
            highest = session.socket > highest ? session.socket : highest;
        }
        timeval timeout{0, kPollMs * 1000};
        const int ready = select(highest + 1, &readable, nullptr, nullptr, &timeout);
        if (ready < 0)
            rtos_delay_milliseconds(kPollMs);
        if (ready <= 0)
            continue;
        for (std::size_t i = 0; i < kSessions; ++i) {
            auto& session = server->sessions[i];
            if (!waiting[i] || !FD_ISSET(session.socket, &readable))
                continue;
            session.used = ++server->uses;
            if (!serve_client(session))
                close_socket(session.socket);
        }
        if (FD_ISSET(server->listener, &readable))
            accept_client();
    }
    finish_task();
}

/** @brief Ends a viewer's stream: the server gets the session back, without a socket on error. */
void end_stream(Session& session, const bool sent) {
    if (!sent)
        close_socket(session.socket);
    session.streaming.store(false);
}

/** @brief Writes one frame as three chunks: its header, the JPEG and a line end. */
bool send_frame(const int socket, const Frame& frame) {
    char part[96];
    const int part_size = std::snprintf(part, sizeof(part), web::kPartFormat, unsigned(frame.size));
    char head[128];
    const int length = std::snprintf(
        head, sizeof(head), "%x\r\n%s\r\n%x\r\n", unsigned(part_size), part, unsigned(frame.size));
    constexpr char kTail[] = "\r\n2\r\n\r\n\r\n";
    return send_all(socket, head, static_cast<std::size_t>(length), MSG_MORE) &&
           send_all(socket, frame.data, frame.size, MSG_MORE) &&
           send_all(socket, kTail, sizeof(kTail) - 1U, 0);
}

/** @brief Writes each new frame to every viewer until the endpoint stops. */
void sender_task(void*) {
    auto& sessions = server->sessions;
    std::uint32_t last{};
    while (!server->stopping.load()) {
        if (viewers() == 0U) {
            rtos_delay_milliseconds(50);
            continue;
        }
        Frame frame{};
        if (!take(frame, last, web::kFrameTimeoutMs)) {
            if (!statistics().capturing)
                for (auto& session : sessions)
                    if (session.streaming.load())
                        end_stream(session,
                            send_all(session.socket, kLastChunk, sizeof(kLastChunk) - 1U, 0));
            continue;
        }
        last = frame.sequence;
        for (auto& session : sessions)
            if (session.streaming.load() && !server->stopping.load() &&
                !send_frame(session.socket, frame))
                end_stream(session, false);
        give(frame);
    }
    for (auto& session : sessions)
        if (session.streaming.load())
            (void)send_all(session.socket, kLastChunk, sizeof(kLastChunk) - 1U, MSG_DONTWAIT);
    finish_task();
}

bool start_task(const char* const name, const beken_thread_function_t function) {
    server->tasks.fetch_add(1U);
    if (rtos_create_thread(
            nullptr, BEKEN_APPLICATION_PRIORITY, name, function, kStackBytes, nullptr) == kNoErr)
        return true;
    server->tasks.fetch_sub(1U);
    return false;
}

bool open_listener(const std::uint16_t port) {
    server->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server->listener < 0)
        return false;
    const int reuse = 1;
    (void)setsockopt(server->listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    return bind(server->listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ==
               0 &&
           listen(server->listener, kBacklog) == 0;
}

/** @brief Ends both tasks, which takes up to a frame wait or a socket timeout, then frees all. */
void stop_server() {
    server->stopping.store(true);
    while (server->tasks.load() != 0U)
        rtos_delay_milliseconds(10);
    for (auto& session : server->sessions)
        close_socket(session.socket);
    close_socket(server->listener);
    delete server;
    server = nullptr;
}

} // namespace

bool serve(const bool enable, const std::uint16_t port) {
    if (!enable) {
        if (server != nullptr)
            stop_server();
        return true;
    }
    if (server != nullptr)
        return true;
    server = new (std::nothrow) Server;
    if (server == nullptr)
        return false;
    if (!open_listener(port) || !start_task("camstream", sender_task) ||
        !start_task("camweb", server_task)) {
        stop_server();
        return false;
    }
    ++started;
    return true;
}

bool serving() {
    return server != nullptr;
}

bool watched() {
    return server != nullptr && viewers() != 0U;
}

std::uint32_t serves() {
    return started;
}

} // namespace newmota::platform::camera
