/*
  camera_h264.cpp - host tests for H.264 frame parsing and the ordered frame queue

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "newmota/platform/camera_h264_queue.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

namespace h264 = newmota::platform::camera_h264;

std::uint32_t clock_ms{};
unsigned requests{};
int failures{};

struct Port final {
    struct Guard final {
        Guard() {}
    };

    static void wait(const std::uint32_t timeout_ms) { clock_ms += timeout_ms; }

    static void wake() {}

    static void request_keyframe() { ++requests; }
};

using Queue = h264::FrameQueue<Port>;

void expect(const bool condition, const char* const message) {
    if (!condition) {
        std::fprintf(stderr, "camera h264: %s\n", message);
        ++failures;
    }
}

void open(Queue& queue) {
    std::uint8_t* buffers[Queue::kSlots]{};
    for (auto*& buffer : buffers)
        buffer = static_cast<std::uint8_t*>(std::malloc(16));
    queue.open(buffers, 16);
}

/** @brief Fills and publishes a frame whose first byte is @p tag. */
bool publish(Queue& queue, const std::uint8_t tag, const bool key) {
    queue.filling()[0] = tag;
    return queue.publish(1U, key, 1000U * tag);
}

/** @brief Takes a frame without waiting and returns its tag, or 0 for none. */
unsigned next(Queue& queue, std::uint32_t& last) {
    h264::Frame frame{};
    if (!queue.take(frame, last, 0U))
        return 0U;
    last = frame.sequence;
    const unsigned tag = frame.unit.data[0];
    expect(frame.time_us == 1000U * tag, "time of the frame");
    queue.give(frame);
    return tag;
}

void test_parsing() {
    // SPS with a padding zero, PPS, IDR; four-byte and three-byte start codes.
    const std::array<std::uint8_t, 22> unit{
        0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 0, 1, 0x68, 0xce, 0, 0, 1, 0x65, 0x88, 0, 7, 0, 0};
    std::vector<std::vector<std::uint8_t>> nals;
    h264::for_each_nal(unit.data(), unit.size(), [&](const std::uint8_t* nal, std::size_t size) {
        nals.emplace_back(nal, nal + h264::trimmed_size(nal, size));
    });
    const std::vector<std::vector<std::uint8_t>> expected{
        {0x67, 0x42}, {0x68, 0xce}, {0x65, 0x88, 0, 7}};
    expect(nals == expected, "NAL units without start codes and padding");
    expect(h264::is_keyframe(unit.data(), unit.size()), "SPS and IDR are a keyframe");
    const std::array<std::uint8_t, 6> predicted{0, 0, 0, 1, 0x41, 0x9a};
    expect(!h264::is_keyframe(predicted.data(), predicted.size()), "a P frame is no keyframe");
}

void test_order() {
    Queue queue;
    open(queue);
    std::uint32_t fast{}, slow{};
    expect(!publish(queue, 1, false) && queue.needs_key(), "nothing before the first keyframe");
    expect(next(queue, fast) == 0U && requests == 1U, "a new reader asks for a keyframe");
    expect(publish(queue, 2, true) && publish(queue, 3, false), "key and P frame");
    expect(next(queue, fast) == 2U && next(queue, fast) == 3U && next(queue, fast) == 0U,
        "frames in order, each once");
    expect(next(queue, slow) == 2U && requests == 1U, "a second reader starts at the keyframe");

    // A lost frame hides every P frame up to the next keyframe.
    queue.lose();
    expect(!publish(queue, 4, false) && next(queue, fast) == 0U, "no P frame after a loss");
    expect(publish(queue, 5, true) && next(queue, fast) == 5U, "the keyframe ends the gap");

    // The slow reader still gets its successor, then goes on at the keyframe.
    expect(next(queue, slow) == 3U && next(queue, slow) == 5U, "successor before keyframe");

    // Overwritten: a reader never gets a P frame without its predecessor.
    for (std::uint8_t tag = 10; tag < 20; ++tag)
        expect(publish(queue, tag, false), "the producer overwrites frames nobody holds");
    expect(next(queue, slow) == 0U, "no P frame after an overwritten one");
    expect(publish(queue, 20, true) && next(queue, slow) == 20U, "on again at a keyframe");
    expect(requests == 1U, "only a new reader asks for a keyframe");
    queue.close();
    expect(!queue.attached(), "close frees every buffer");
}

void test_held_frames() {
    Queue queue;
    open(queue);
    expect(publish(queue, 1, true), "keyframe");
    h264::Frame held{};
    expect(queue.take(held, 0U, 0U), "take");
    for (std::uint8_t tag = 2; tag < 20; ++tag)
        expect(publish(queue, tag, false), "publish around a held frame");
    expect(held.unit.data[0] == 1U, "a held frame stays");

    // With every other buffer held the producer keeps its own and counts a loss.
    std::array<h264::Frame, Queue::kSlots - 2U> others{};
    std::uint32_t last = queue.info().frames - others.size();
    for (auto& frame : others) {
        expect(queue.take(frame, last, 0U), "take in order");
        last = frame.sequence;
    }
    expect(!publish(queue, 30, false) && queue.needs_key() && queue.info().lost == 1U,
        "no free buffer is a loss");

    // A restart waits for the last reader, whose sequence stays valid.
    queue.close();
    expect(queue.attached(), "held buffers outlive close");
    h264::Frame none{};
    expect(!queue.take(none, 0U, 1000U), "take ends after close");
    for (auto& frame : others)
        queue.give(frame);
    queue.give(held);
    expect(!queue.attached(), "the last give frees the buffer");
    open(queue);
    expect(
        publish(queue, 40, true) && next(queue, last) == 40U, "a reader goes on after a restart");
    queue.close();
}

} // namespace

std::uint32_t newmota::platform::monotonic_milliseconds() {
    return clock_ms;
}

int main() {
    test_parsing();
    test_order();
    test_held_frames();
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
