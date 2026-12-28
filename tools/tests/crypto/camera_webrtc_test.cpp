/*
  camera_webrtc_test.cpp - host test of the camera's WebRTC session

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_webrtc_test.cpp
 * @brief Runs platform/lwip/camera_webrtc.cpp on POSIX sockets; test_camera_webrtc.py is the
 * viewer.
 *
 * Standard input has one command per line: `answer <file>` and `accept <file>` take an SDP text,
 * `offer` makes one, `send` sends one keyframe, one predicted frame and one audio packet, `session`
 * gives the session's number and `end <number>` ends it, `stop` and `start` restart the camera.
 * `congested` stops it while another thread sends a large keyframe on a slow network, and prints
 * the packets that thread sent before and after that. Each prints its result and a line with a
 * single dot.
 */
#include "newmota/log.h"
#include "newmota/platform/camera_webrtc.h"
#include "newmota/platform/crypto_random.h"
#include "newmota/platform/platform.h"

extern "C" {
#include "lwip/sockets.h"
}

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <sys/random.h>
#include <unistd.h>

namespace {
constexpr std::uint8_t kSps[]{0x67, 0x42, 0x00, 0x29, 0x8d, 0x01};
constexpr std::uint8_t kPps[]{0x68, 0xca, 0x43};
unsigned keyframes_asked{};
std::thread receiver, sender;
std::atomic<bool> slow{};
std::atomic<std::uint32_t> slow_packets{}; // sent while the network is slow
std::uint32_t last_room{};
} // namespace

ssize_t lwip_sendto(const int socket, const void* const data, const size_t size, const int flags,
    const sockaddr* const to, const socklen_t to_size) {
    // Room for one packet each 60 ms, which is less than a packet's longest wait.
    if (slow.load()) {
        const auto now = newmota::platform::monotonic_milliseconds();
        if (now - last_room < 60U) {
            errno = ENOMEM;
            return -1;
        }
        last_room = now;
        ++slow_packets;
    }
    return sendto(socket, data, size, flags, to, to_size);
}

namespace newmota {
void AddLog(LogLevel, const char* const format, ...) {
    std::va_list arguments;
    va_start(arguments, format);
    std::vfprintf(stderr, format, arguments);
    std::fputc('\n', stderr);
    va_end(arguments);
}

namespace platform {
CryptoRandomResult crypto_random(void* const destination, const std::size_t size) {
    return getentropy(destination, size) == 0 ? CryptoRandomResult::success
                                              : CryptoRandomResult::failed;
}

std::uint32_t monotonic_milliseconds() {
    return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void sleep_for_milliseconds(const std::uint32_t duration) {
    std::this_thread::sleep_for(std::chrono::milliseconds(duration));
}

bool camera_h264::parameter_sets(const std::uint8_t*& sps, std::size_t& sps_size,
    const std::uint8_t*& pps, std::size_t& pps_size) {
    sps = kSps;
    sps_size = sizeof(kSps);
    pps = kPps;
    pps_size = sizeof(kPps);
    return true;
}

void camera_h264::request_keyframe() {
    ++keyframes_asked;
}

namespace camera_webrtc::port {
void* allocate(const std::size_t size) {
    return std::calloc(1, size);
}

void release(void* const memory) {
    std::free(memory);
}

bool start_tasks(void (*const receive)()) {
    receiver = std::thread(receive);
    return true;
}

void join_tasks() {
    if (receiver.joinable())
        receiver.join();
    if (sender.joinable()) // the BK7258 has a task that sends
        sender.join();
}
} // namespace camera_webrtc::port
} // namespace platform
} // namespace newmota

namespace {
namespace webrtc = newmota::platform::camera_webrtc;

/** @brief An access unit of 00 00 00 01 and each NAL unit; a slice has @p size counting bytes. */
std::vector<std::uint8_t> access_unit(const bool key, const std::size_t size) {
    std::vector<std::uint8_t> unit;
    const auto add = [&](const std::uint8_t* const nal, const std::size_t length) {
        unit.insert(unit.end(), {0, 0, 0, 1});
        unit.insert(unit.end(), nal, nal + length);
    };
    if (key) {
        add(kSps, sizeof(kSps));
        add(kPps, sizeof(kPps));
        unit.push_back(0); // Padding, which must not be sent.
    }
    std::vector<std::uint8_t> slice(size);
    for (std::size_t i = 0; i < size; ++i)
        slice[i] = static_cast<std::uint8_t>(i % 251U + 1U);
    slice[0] = key ? 0x65 : 0x41;
    add(slice.data(), slice.size());
    return unit;
}

void send() {
    static std::uint32_t time{};
    constexpr std::uint8_t kAudio[]{0x08, 1, 2, 3};
    for (const bool key : {true, false}) {
        const auto unit = access_unit(key, key ? 3000 : 500);
        time += 4500;
        webrtc::send_video({unit.data(), unit.size(), key}, time);
    }
    std::cout << webrtc::send_audio(kAudio, sizeof(kAudio)) << ' ' << keyframes_asked << '\n';
}

void stop_congested() {
    slow.store(true);
    sender = std::thread([] {
        const auto unit = access_unit(true, 50000);
        webrtc::send_video({unit.data(), unit.size(), true}, 90000);
    });
    while (slow_packets.load() < 4U)
        newmota::platform::sleep_for_milliseconds(1);
    const auto before = slow_packets.load();
    webrtc::stop();
    std::cout << before << ' ' << slow_packets.load() - before << '\n';
    slow.store(false);
}
} // namespace

int main() {
    if (!webrtc::start())
        return 1;
    for (std::string line; std::getline(std::cin, line);) {
        const auto space = line.find(' ');
        const auto command = line.substr(0, space);
        const auto argument = space == std::string::npos ? "" : line.substr(space + 1);
        std::string sdp;
        if (command == "answer" || command == "accept") {
            std::ifstream file(argument);
            sdp.assign(std::istreambuf_iterator<char>(file), {});
        }
        std::vector<char> text(4096);
        std::size_t size{};
        std::uint32_t id{};
        if (command == "answer")
            size = webrtc::answer(
                sdp.data(), sdp.size(), 0x0100007f, text.data(), text.size(), &id); // 127.0.0.1
        else if (command == "offer")
            size = webrtc::offer(0, text.data(), text.size(), id);
        else if (command == "accept")
            std::cout << webrtc::accept_answer(sdp.data(), sdp.size()) << '\n';
        else if (command == "send")
            send();
        else if (command == "session")
            std::cout << webrtc::session() << '\n';
        else if (command == "end")
            webrtc::end_session(static_cast<std::uint32_t>(std::stoul(argument)));
        else if (command == "stop")
            webrtc::stop();
        else if (command == "congested")
            stop_congested();
        else if (command == "start")
            std::cout << webrtc::start() << '\n';
        std::cout << std::string(text.data(), size) << ".\n" << std::flush;
    }
    webrtc::stop();
}
