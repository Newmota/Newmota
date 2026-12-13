/*
  crypto_random.cpp - AmebaD randomness for Matter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file crypto_random.cpp
 * @brief Supplies the SDK's own random generator to Matter builds.
 *
 * AmebaD has no hardware entropy source. Matter accepts each platform's own generator even where
 * it is not a cryptographic one, as the Realtek Matter port does; builds without Matter keep the
 * unavailable backend.
 */

#include "newmota/platform/crypto_random.h"

#include <cstdint>

extern "C" {
#include "osdep_service.h"
}

namespace newmota::platform {

CryptoRandomResult crypto_random(void* const destination, const std::size_t size) {
    if (size == 0U)
        return CryptoRandomResult::success;
    if (destination == nullptr)
        return CryptoRandomResult::invalid_request;
    // The SDK stores whole words through the pointer, so it only ever gets an aligned word here.
    auto* const output = static_cast<unsigned char*>(destination);
    for (std::size_t offset = 0U; offset < size;) {
        std::uint32_t word = 0U;
        if (rtw_get_random_bytes(&word, sizeof(word)) != 0) {
            auto* const clear = static_cast<volatile unsigned char*>(destination);
            for (std::size_t index = 0U; index < size; ++index)
                clear[index] = 0U;
            return CryptoRandomResult::failed;
        }
        for (unsigned index = 0U; index < sizeof(word) && offset < size; ++index)
            output[offset++] = static_cast<unsigned char>(word >> (index * 8U));
    }
    return CryptoRandomResult::success;
}

} // namespace newmota::platform
