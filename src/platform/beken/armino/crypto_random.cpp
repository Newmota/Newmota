/*
  crypto_random.cpp - Hardware random numbers of the Armino AP image

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file crypto_random.cpp
 * @brief Reads the chip's true random number generator.
 */

#include "newmota/platform/crypto_random.h"
#include "spinlock_guard.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

extern "C" {
#include <driver/trng.h>
}

namespace newmota::platform {
namespace {

SPINLOCK_SECTION volatile spinlock_t random_lock = SPIN_LOCK_INIT;

} // namespace

/**
 * @brief Fills the buffer from bk_fill_rand(), which keeps all 32 bits of a word; bk_rand() masks
 * the top one.
 *
 * Every SDK call switches the generator on and off again without a lock
 * (ap/middleware/driver/trng/trng_driver.c), so an SDK task on the other core can stop it during a
 * read. A stopped generator repeats its word, and a repeated word therefore fails the request.
 */
CryptoRandomResult crypto_random(void* const destination, const std::size_t size) {
    if (size == 0U)
        return CryptoRandomResult::success;
    if (destination == nullptr)
        return CryptoRandomResult::invalid_request;

    auto* const output = static_cast<unsigned char*>(destination);
    bool valid = true;
    std::uint32_t previous = 0U;
    for (std::size_t offset = 0U; valid && offset < size;) {
        // One short sample per critical section.
        std::uint32_t words[8];
        {
            armino::SpinlockGuard guard{random_lock};
            valid = bk_fill_rand(words, sizeof words) == 0;
        }
        for (const auto word : words) {
            valid = valid && word != previous;
            previous = word;
        }
        const auto count = std::min(sizeof words, size - offset);
        std::memcpy(output + offset, words, count);
        offset += count;
    }
    if (valid)
        return CryptoRandomResult::success;
    auto* const clear = static_cast<volatile unsigned char*>(destination);
    for (std::size_t index = 0U; index < size; ++index)
        clear[index] = 0U;
    return CryptoRandomResult::failed;
}

} // namespace newmota::platform
