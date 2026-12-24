/*
  tfl_session.h - The TFL session behind the Berry module

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file tfl_session.h
 * @brief Runs one TensorFlow Lite model on data from Berry or from the microphone.
 *
 * Every function belongs to the application task. Nothing is allocated and no task runs before
 * begin, and end() gives everything back.
 */
#pragma once

#include "newmota_features.h"

#include <cstddef>
#include <cstdint>

namespace newmota::tfl {
/** @brief Bytes of the microphone descriptor, as in Tasmota. */
inline constexpr std::size_t kMicrophoneDescriptorBytes = 10U;

enum class LoadResult : std::uint8_t { success, failed, no_memory };

/** @brief Joins the tasks, closes the microphone and frees the model's memory. */
void end();
/** @brief Ends any session and starts one that takes its input from input(). */
bool begin_buffer();
#if USE_I2S
/** @brief Ends any session and starts one that listens to the configured microphone.
 * @param descriptor kMicrophoneDescriptorBytes bytes. */
bool begin_microphone(const std::uint8_t* descriptor);
#endif
/** @brief Starts the model in its own task and waits until it accepts input.
 * @param model Must stay unchanged until end(), also after a failure. */
LoadResult load(const std::uint8_t* model, std::size_t size, std::size_t arena_bytes);
/** @brief Passes one complete input tensor to the model.
 * @param quantize Shifts unsigned bytes to int8, 0 to -128.
 * @return False while the model still works on the last input. */
bool input(const std::uint8_t* data, std::size_t size, bool quantize);
/** @brief Copies the latest result. @return False when it was read already. */
bool output(std::uint8_t* data, std::size_t size);
/** @brief Takes the oldest message of the model's task.
 * @param line At least LogRing::kLineCapacity bytes. */
bool next_message(char* line);
/** @brief Writes the statistics as JSON. @return False when no model is loaded. */
bool statistics(char* json, std::size_t size);
/** @brief Reads the microphone where that needs the main loop, on the Pico 2. */
void poll();
} // namespace newmota::tfl
