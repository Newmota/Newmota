/*
  tfl_model.cpp - TFL's interpreter with every arena size

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file tfl_model.cpp
 * @brief Loads tfl_sine.tflite, made with tools/tfl_train/sine.py, into arenas of every size.
 *
 * TensorFlow Lite Micro itself crashes in many of the small ones. The arena class of tfl_model.cpp
 * must refuse them, also with a newer TensorFlow Lite Micro, and used_arena() must be the size from
 * which on the model runs.
 */
#include "services/berry/modules/tfl/tfl_model.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

namespace newmota::platform {
void* allocate_large(const std::size_t bytes) {
    return std::malloc(bytes);
}

void free_large(void* const pointer) {
    std::free(pointer);
}
} // namespace newmota::platform

namespace {
using namespace newmota;

int failures = 0;

void expect(const bool condition, const char* const what, const std::size_t arena) {
    if (condition)
        return;
    ++failures;
    std::printf("tfl-model: %s, arena %zu\n", what, arena);
}

/** @brief The model's sine must be near the real one. */
bool sine_is_right(tfl::Model& model, const float angle) {
    std::memcpy(model.input().data, &angle, sizeof(angle));
    float result{};
    if (!model.invoke())
        return false;
    std::memcpy(&result, model.output().data, sizeof(result));
    return std::fabs(result - std::sin(angle)) < 0.1F;
}
} // namespace

int main(const int argc, char** const argv) {
    if (argc != 2)
        return 2;
    std::ifstream file(argv[1], std::ios::binary);
    const std::vector<char> bytes{std::istreambuf_iterator<char>(file), {}};
    const auto* const data = reinterpret_cast<const std::uint8_t*>(bytes.data());
    constexpr std::size_t largest = 3000U;
    std::size_t needed = 0U;
    for (std::size_t arena = 1U; arena <= largest; ++arena) {
        tfl::LogRing log{};
        tfl::Model model{};
        const bool ready = model.allocate(arena) && model.prepare(data, bytes.size(), log);
        char line[tfl::LogRing::kLineCapacity];
        if (!ready) {
            expect(log.pop(line), "no reason for the refusal", arena);
            expect(needed == 0U, "refused after a smaller one was enough", arena);
            continue;
        }
        if (needed == 0U)
            needed = arena;
        expect(sine_is_right(model, 1.0F) && sine_is_right(model, 5.0F), "wrong sine", arena);
        // The start of the arena may need up to 15 bytes for its alignment.
        expect(model.used_arena() <= arena && model.used_arena() + 16U > needed,
            "used_arena() is wrong", arena);
    }
    expect(needed != 0U, "never loaded", largest);
    return failures == 0 ? 0 : 1;
}
