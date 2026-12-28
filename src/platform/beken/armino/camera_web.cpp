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
 *
 * Every start of the camera starts the server anew, so one server serves either JPEG or H.264. In
 * H.264 the only stream is /clip.h264; pictures answer that there is no frame. In a WebRTC session
 * the page posts its offer to /webrtc/offer and takes the media from camera_webrtc.cpp.
 */
#include "newmota/platform/camera.h"
#include "newmota/platform/camera_h264.h"
#include "newmota/platform/camera_web.h"
#include "newmota/platform/camera_webrtc.h"
#include "newmota/platform/web_http.h"
#include "support/number.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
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
// rtos_create_thread() takes bytes. The server's stack also holds the SDP answer's work.
constexpr std::uint32_t kServerStackBytes = 8192, kSenderStackBytes = 4096;
constexpr std::uint32_t kPollMs = 100; // How soon the server sees a stop or a returned session.
constexpr timeval kSocketTimeout{5, 0};
constexpr int kNoSocket = -1;
constexpr char kText[] = "text/html";
constexpr char kLastChunk[] = "0\r\n\r\n";
constexpr char kClipPath[] = "/clip.h264";
constexpr char kClipType[] = "video/h264";
constexpr char kOfferPath[] = "/webrtc/offer";
constexpr std::uint32_t kMaximumClipSeconds = 3600;

/** @brief The page of "/" in H.264: browsers do not play the raw stream, but they save it. */
constexpr char kClipPage[] = R"html(<!doctype html><html><head>
<meta name=viewport content="width=device-width"><title>Camera</title></head>
<body style="font:16px sans-serif"><p>H.264 stream for a video player:
<a href="/clip.h264">/clip.h264</a></p><p><a href="/clip.h264?s=10" download>Save 10 seconds</a></p>
</body></html>)html";

/** @brief A client. While streaming is set it belongs to the sender, otherwise to the server. */
struct Session final {
    std::atomic<bool> streaming{};
    int socket{kNoSocket};
    std::uint32_t used{};     // The lowest is the least recently used.
    std::uint32_t seconds{};  // Length of an H.264 clip; 0 for one without an end.
    std::uint64_t first_us{}; // Time of its first frame, a keyframe; 0 before it.
};

struct Server final {
    std::atomic<bool> stopping{};
    std::atomic<std::uint32_t> tasks{};
    int listener{kNoSocket};
    std::uint32_t uses{};
    const bool h264{camera_h264::capturing()};
    const char* const page{
        camera_webrtc::active() ? web::kWebRtcPage : (h264 ? kClipPage : web::kIndex)};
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

/**
 * @brief Answers a stream request and passes the session to the sender.
 * @param seconds Length of an H.264 clip, or 0.
 */
bool begin_stream(Session& session, const std::uint32_t seconds) {
    if (viewers() == web::kMaxStreams)
        return respond(session.socket, "503 Service Unavailable", web::kTooManyViewers);
    char head[160];
    const int length = std::snprintf(head, sizeof(head),
        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nTransfer-Encoding: chunked\r\n"
        "Cache-Control: no-store\r\n\r\n",
        server->h264 ? kClipType : web::kStreamType);
    if (!send_all(session.socket, head, static_cast<std::size_t>(length), 0))
        return false;
    session.seconds = seconds;
    session.first_us = 0;
    if (server->h264)
        camera_h264::request_keyframe();
    session.streaming.store(true);
    return true;
}

/** @brief Reads the length of a clip from the query `s=<seconds>`; without one it has no end. */
bool clip_seconds(const string_view query, std::uint32_t& seconds) {
    seconds = 0;
    return query.empty() ||
           (query.substr(0, 2) == "s=" &&
               support::parse_unsigned_decimal(query.substr(2), kMaximumClipSeconds, seconds));
}

/** @brief Returns the Content-Length of a request, or 0. */
std::size_t content_length(const string_view headers) {
    for (auto start = headers.find("\r\n"); start != string_view::npos;) {
        start += 2U;
        const auto end = headers.find("\r\n", start);
        const auto line = headers.substr(start, end == string_view::npos ? end : end - start);
        const auto colon = line.find(':');
        std::size_t length{};
        if (colon != string_view::npos &&
            web_http::ascii_iequals(line.substr(0, colon), "Content-Length"))
            return web_http::decimal(web_http::trim_ows(line.substr(colon + 1U)), length) ? length
                                                                                          : 0U;
        start = end;
    }
    return 0;
}

/**
 * @brief Answers a WebRTC offer in the request body with the device's SDP, then ends the
 * connection.
 * @param received The part of the body that came with the headers.
 */
void answer_offer(const int socket, const string_view headers, const string_view received) {
    const auto length = content_length(headers);
    if (length == 0U || length > web::kMaxOffer) {
        (void)respond(socket, "400 Bad Request", web::kBadOffer);
        return;
    }
    const std::unique_ptr<char[]> offer(new (std::nothrow) char[length]);
    const std::unique_ptr<char[]> answer(new (std::nothrow) char[web::kMaxAnswer]);
    std::size_t size{};
    if (offer && answer) {
        size = received.copy(offer.get(), length);
        while (size < length) {
            const auto part = recv(socket, offer.get() + size, length - size, 0);
            if (part <= 0)
                return;
            size += static_cast<std::size_t>(part);
        }
        sockaddr_in local{};
        socklen_t local_size = sizeof(local);
        (void)getsockname(socket, reinterpret_cast<sockaddr*>(&local), &local_size);
        size = camera_webrtc::answer(
            offer.get(), length, local.sin_addr.s_addr, answer.get(), web::kMaxAnswer);
    }
    if (size == 0U)
        (void)respond(socket, "500 Internal Server Error", web::kNoSession);
    else
        (void)respond(socket, "200 OK", web::kSdpType, "", answer.get(), size);
}

/**
 * @brief Answers one request.
 * @param rest What came after its headers.
 * @return false when the connection has to be closed.
 */
bool answer(Session& session, const string_view headers, const string_view rest) {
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
    const auto mark = path.find('?');
    const auto query = mark == string_view::npos ? string_view{} : path.substr(mark + 1U);
    path = path.substr(0, mark);
    const bool index = path == "/";
    const bool snapshot = path == "/snapshot.jpg" || path == "/cam.jpg";
    const bool clip = path == kClipPath;
    const bool offer = path == kOfferPath;
    if (!index && !snapshot && !clip && !offer && path != "/stream" && path != "/cam.mjpeg") {
        (void)respond(socket, "404 Not Found", "Nothing matches the given URI");
        return false;
    }
    if (line.substr(0, method_end) != (offer ? "POST" : "GET")) {
        (void)respond(
            socket, "405 Method Not Allowed", "Specified method is invalid for this resource");
        return false;
    }
    if (offer) {
        answer_offer(socket, headers, rest);
        return false;
    }
    if (index)
        return respond(socket, "200 OK", server->page);
    if (snapshot)
        return send_snapshot(socket);
    if (clip != server->h264)
        return respond(socket, "503 Service Unavailable", web::kNoFrame);
    std::uint32_t seconds{};
    if (clip && !clip_seconds(query, seconds))
        return respond(socket, "400 Bad Request", "Use s=1 to s=3600");
    return begin_stream(session, seconds);
}

/** @brief Reads and answers what a client sent. @return false when the session has to be closed. */
bool serve_client(Session& session) {
    auto& request = server->request;
    std::size_t size{};
    while (!server->stopping.load()) {
        if (const auto end = web_http::header_end(request.data(), size)) {
            if (!answer(session, {request.data(), end}, {request.data() + end, size - end}))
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

/** @brief Writes one H.264 frame as a chunk. */
bool send_unit(const int socket, const camera_h264::Encoded& unit) {
    char head[16];
    const int length = std::snprintf(head, sizeof(head), "%x\r\n", unsigned(unit.size));
    return send_all(socket, head, static_cast<std::size_t>(length), MSG_MORE) &&
           send_all(socket, unit.data, unit.size, MSG_MORE) && send_all(socket, "\r\n", 2U, 0);
}

/** @brief Ends every stream in order, as its source has stopped. */
void end_streams() {
    for (auto& session : server->sessions)
        if (session.streaming.load())
            end_stream(session, send_all(session.socket, kLastChunk, sizeof(kLastChunk) - 1U, 0));
}

/** @brief Writes the JPEG after @p last to every viewer and moves @p last on. */
void send_next_picture(std::uint32_t& last) {
    Frame frame{};
    if (!take(frame, last, web::kFrameTimeoutMs)) {
        if (!statistics().capturing)
            end_streams();
        return;
    }
    last = frame.sequence;
    for (auto& session : server->sessions)
        if (session.streaming.load() && !server->stopping.load() &&
            !send_frame(session.socket, frame))
            end_stream(session, false);
    give(frame);
}

/** @brief Writes the H.264 frame after @p last to every viewer, a new one from a keyframe on. */
void send_next_unit(std::uint32_t& last) {
    camera_h264::Frame frame{};
    if (!camera_h264::take(frame, last, web::kFrameTimeoutMs)) {
        if (!camera_h264::capturing())
            end_streams();
        return;
    }
    last = frame.sequence;
    for (auto& session : server->sessions) {
        if (!session.streaming.load() || server->stopping.load())
            continue;
        if (session.first_us == 0U) {
            if (!frame.unit.key)
                continue;
            session.first_us = frame.time_us;
        }
        if (session.seconds != 0U &&
            frame.time_us - session.first_us >= std::uint64_t{session.seconds} * 1000000U)
            end_stream(session, send_all(session.socket, kLastChunk, sizeof(kLastChunk) - 1U, 0));
        else if (!send_unit(session.socket, frame.unit))
            end_stream(session, false);
    }
    camera_h264::give(frame);
}

/** @brief Writes each new frame to every viewer until the endpoint stops. */
void sender_task(void*) {
    auto& sessions = server->sessions;
    std::uint32_t last{};
    while (!server->stopping.load()) {
        if (viewers() == 0U) {
            last = 0; // The next viewer starts with the newest frame.
            rtos_delay_milliseconds(50);
        } else if (server->h264) {
            send_next_unit(last);
        } else {
            send_next_picture(last);
        }
    }
    for (auto& session : sessions)
        if (session.streaming.load())
            (void)send_all(session.socket, kLastChunk, sizeof(kLastChunk) - 1U, MSG_DONTWAIT);
    finish_task();
}

bool start_task(const char* const name, const beken_thread_function_t function,
    const std::uint32_t stack_bytes) {
    server->tasks.fetch_add(1U);
    if (rtos_create_thread(
            nullptr, BEKEN_APPLICATION_PRIORITY, name, function, stack_bytes, nullptr) == kNoErr)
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
    if (!open_listener(port) || !start_task("camstream", sender_task, kSenderStackBytes) ||
        !start_task("camweb", server_task, kServerStackBytes)) {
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
