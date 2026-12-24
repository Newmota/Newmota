/*
  tfl_model.h - One TensorFlow Lite model and its interpreter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file tfl_model.h
 * @brief Hides TensorFlow Lite Micro behind the few calls that a session needs.
 */
#pragma once

#include "newmota/platform/platform.h"
#include "services/berry/modules/tfl/log_ring.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace newmota::tfl {
/** @brief TensorFlow Lite's number for int8 tensors. */
inline constexpr std::uint8_t kInt8Tensor = 9U;

/** @brief The model's input or output; the data lives in the arena. */
struct Tensor {
    std::uint8_t* data{};
    std::size_t bytes{};
    float scale{};
    std::int32_t zero_point{};
    std::uint8_t type{};
    std::uint8_t dimensions{};
    std::array<std::int32_t, 6> shape{};
};

/** @brief Converts a value to the tensor's int8 scale, rounded to nearest. */
std::int8_t quantize(const Tensor& tensor, float value);

/** @brief Owns the arena and the interpreter. Messages of both go to one LogRing, so only one
 * model can be in use at a time. */
class Model {
  public:
    Model();
    ~Model();

    /** @brief Makes every allocation, the arena in PSRAM first. */
    bool allocate(std::size_t arena_bytes);
    /** @brief Builds the interpreter and its tensors. Needs a large stack, but no heap.
     * @param model Must stay in place and unchanged until this object is destroyed.
     * @return False with the reason in @p log.
     */
    bool prepare(const std::uint8_t* model, std::size_t size, LogRing& log);
    /** @brief Runs the model once. The input's memory may be reused during the run. */
    bool invoke();

    const Tensor& input() const { return input_; }

    const Tensor& output() const { return output_; }

    std::size_t used_arena() const { return used_arena_; }

  private:
    struct Interpreter;
    std::unique_ptr<std::uint8_t, platform::DeleteLarge> arena_{};
    std::size_t arena_bytes_{}, used_arena_{};
    std::unique_ptr<Interpreter> interpreter_{};
    Tensor input_{}, output_{};
};
} // namespace newmota::tfl
