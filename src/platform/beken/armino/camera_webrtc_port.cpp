/*
  camera_webrtc_port.cpp - BK7258 memory and tasks of the WebRTC session for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_webrtc_port.cpp
 * @brief The session in internal RAM, its receiving task, and the task that sends the video.
 *
 * PSRAM is not cached here and every packet reads the session's keys, so they stay out of it. The
 * tasks share Newmota's priority, below Wi-Fi and lwIP. A running camera keeps the CPU at 480 MHz
 * (bk_yuv_buf_init() votes for it).
 */
#include "newmota/platform/camera_webrtc.h"

#include <atomic>
#include <cstdlib>

extern "C" {
#include "os/os.h"
}

namespace newmota::platform::camera_webrtc::port {
namespace {

// rtos_create_thread() takes bytes. The signature of the handshake needs about 5 KB.
constexpr std::uint32_t kReceiveStackBytes = 9216, kSendStackBytes = 4096;
constexpr std::uint32_t kIdleMs = 50;
constexpr std::uint32_t kFrameTimeoutMs = 200;

void (*receive_loop)(){};
std::atomic<bool> receiving{}, sending{}, stopping{};

void receive_task(void*) {
    receive_loop();
    receiving.store(false);
    rtos_delete_thread(nullptr);
}

/** @brief Sends each encoded frame while a viewer takes media, a new one from a keyframe on. */
void send_task(void*) {
    std::uint32_t last{};
    while (!stopping.load()) {
        if (!streaming()) {
            last = 0; // The next viewer starts with a new keyframe.
            rtos_delay_milliseconds(kIdleMs);
            continue;
        }
        camera_h264::Frame frame{};
        if (!camera_h264::take(frame, last, kFrameTimeoutMs)) {
            if (!camera_h264::capturing())
                rtos_delay_milliseconds(kIdleMs);
            continue;
        }
        last = frame.sequence;
        // Microseconds to the 90 kHz clock.
        send_video(frame.unit, static_cast<std::uint32_t>(frame.time_us * 9U / 100U));
        camera_h264::give(frame);
    }
    sending.store(false);
    rtos_delete_thread(nullptr);
}

bool start_task(std::atomic<bool>& busy, const char* const name,
    const beken_thread_function_t function, const std::uint32_t stack) {
    busy.store(true);
    if (rtos_create_thread(nullptr, BEKEN_APPLICATION_PRIORITY, name, function, stack, nullptr) ==
        kNoErr)
        return true;
    busy.store(false);
    return false;
}

} // namespace

void* allocate(const std::size_t size) {
    return std::calloc(1, size);
}

void release(void* const memory) {
    std::free(memory);
}

bool start_tasks(void (*const receive)()) {
    receive_loop = receive;
    stopping.store(false);
    return start_task(receiving, "camdtls", receive_task, kReceiveStackBytes) &&
           start_task(sending, "camrtc", send_task, kSendStackBytes);
}

void join_tasks() {
    stopping.store(true);
    while (receiving.load() || sending.load())
        rtos_delay_milliseconds(10);
}

} // namespace newmota::platform::camera_webrtc::port
