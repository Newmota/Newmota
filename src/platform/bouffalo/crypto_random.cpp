/*
  crypto_random.cpp - Bouffalo cryptographic randomness adapter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file crypto_random.cpp
 * @brief Supplies hardware entropy through the SDK Wi-Fi platform adapter.
 */

#include "newmota/platform/crypto_random.h"

#include <algorithm>

/** @brief Reads the native TRNG in a FreeRTOS critical section and reports failures. */
extern "C" int platform_get_random(unsigned char* destination, std::size_t size);

namespace newmota::platform {

CryptoRandomResult crypto_random(void* const destination, const std::size_t size) {
    if (size == 0U)
        return CryptoRandomResult::success;
    if (destination == nullptr)
        return CryptoRandomResult::invalid_request;

    // Keep each critical section to one hardware sample, even for large requests.
    constexpr std::size_t kSampleBytes = 32U;
    auto* const output = static_cast<unsigned char*>(destination);
    for (std::size_t offset = 0U; offset < size;) {
        const auto count = std::min(kSampleBytes, size - offset);
        if (platform_get_random(output + offset, count) != 0) {
            auto* const clear = static_cast<volatile unsigned char*>(destination);
            for (std::size_t index = 0U; index < size; ++index)
                clear[index] = 0U;
            return CryptoRandomResult::failed;
        }
        offset += count;
    }
    return CryptoRandomResult::success;
}

} // namespace newmota::platform
