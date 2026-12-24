/*
  tfl_stream.cpp - Host test of the TFL sample window, slice ring and log ring

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
#include "services/berry/modules/tfl/log_ring.h"
#include "services/berry/modules/tfl/sample_window.h"
#include "services/berry/modules/tfl/slice_ring.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace newmota::tfl;

void check(const bool condition, const char* const what) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        std::exit(1);
    }
}

/** @brief Feeds the samples 1, 2, 3, ... in blocks and checks where every frame starts. */
void check_window(const std::size_t frame, const std::size_t stride, const std::size_t block) {
    SampleWindow window;
    check(window.begin(frame, stride), "window memory");
    std::size_t next = 1U, frames = 0U;
    while (frames < 20U) {
        // The microphone delivers blocks that do not match the frames.
        for (std::size_t left = block; left != 0U;) {
            std::size_t room{};
            auto* const samples = window.space(room);
            const auto count = std::min(room, left);
            check(count != 0U, "window has room");
            for (std::size_t i = 0; i < count; ++i)
                samples[i] = static_cast<std::int16_t>(next++);
            window.commit(count);
            left -= count;
            if (!window.ready())
                continue;
            const auto start = frames * stride;
            check(window.previous() == static_cast<std::int16_t>(start), "sample before the frame");
            for (std::size_t i = 0; i < frame; ++i)
                check(window.frame()[i] == static_cast<std::int16_t>(start + i + 1U), "frame");
            window.advance();
            ++frames;
        }
    }
}

void check_ring_order() {
    SliceRing ring;
    check(ring.begin(2U, 3U), "ring memory");
    std::uint8_t out[6]{};
    std::uint32_t copied{};
    for (std::uint8_t slice = 1U; slice <= 20U; ++slice) {
        std::memset(ring.next(), slice, 2U);
        ring.publish();
        check(ring.copy(out, sizeof(out), copied) && copied == slice, "ring copy");
        for (std::uint8_t i = 0; i < 6U; ++i) {
            const int expected = slice - 2 + i / 2;
            check(out[i] == std::max(expected, 0), "oldest slice first");
        }
    }
    std::uint8_t few[3]{};
    check(ring.copy(few, sizeof(few), copied), "short copy");
    check(few[0] == 18U && few[1] == 18U && few[2] == 19U, "short copy keeps the start");
}

/** @brief A copy that succeeds never mixes slices and reports the newest one it has, however fast
 * the producer is. */
void check_ring_threads() {
    constexpr std::size_t kWords = 16U, kSlices = 8U;
    SliceRing ring;
    check(ring.begin(kWords * sizeof(std::uint32_t), kSlices), "ring memory");
    std::atomic<bool> done{false};
    std::thread producer([&] {
        for (std::uint32_t slice = 1U; slice <= 300000U; ++slice) {
            std::uint32_t words[kWords];
            std::fill_n(words, kWords, slice);
            std::memcpy(ring.next(), words, sizeof(words));
            ring.publish();
            if (slice % 64U == 0U)
                std::this_thread::yield();
        }
        done.store(true);
    });
    std::vector<std::uint32_t> out(kWords * kSlices);
    std::size_t copies = 0U;
    std::uint32_t copied{};
    while (!done.load()) {
        if (!ring.copy(reinterpret_cast<std::uint8_t*>(out.data()), out.size() * 4U, copied))
            continue;
        ++copies;
        const auto last = out.back();
        check(copied == last, "count of the copied slices");
        for (std::size_t i = 0; i < out.size() && last >= kSlices; ++i)
            check(out[i] == last - (kSlices - 1U) + i / kWords, "consistent slices");
    }
    producer.join();
    check(copies != 0U, "copies succeed");
}

void check_log() {
    LogRing log;
    char line[LogRing::kLineCapacity];
    check(!log.pop(line), "empty log");
    for (int round = 0; round < 500; ++round) {
        const std::string text = "message " + std::to_string(round);
        log.push(text.data(), text.size());
        log.push("", 0U);
        check(log.pop(line) && text == line, "log line");
        check(log.pop(line) && line[0] == '\0', "empty line");
    }
    const std::string full(100U, 'x');
    int kept = 0;
    for (int i = 0; i < 20; ++i)
        log.push(full.data(), full.size());
    while (log.pop(line)) {
        check(full == line, "whole lines only");
        ++kept;
    }
    check(kept == 10, "a full log drops new lines");
}
} // namespace

int main() {
    for (const std::size_t frame : {320U, 512U, 640U}) {
        for (const std::size_t stride : {160U, 320U, 330U, 512U, 640U, 641U, 1000U, 2000U}) {
            for (const std::size_t block : {1U, 128U, 333U, 1024U})
                check_window(frame, stride, block);
        }
    }
    check_ring_order();
    check_ring_threads();
    check_log();
    return 0;
}
