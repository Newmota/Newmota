/*
  crypto_random.cpp - Hardware random numbers of the Armino AP image

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file crypto_random.cpp
 * @brief Reads the true random number generator of the chip's TE200 security engine.
 */

#include "newmota/platform/crypto_random.h"

extern "C" {
// ap/components/bk_trustengine/dubhe_driver/src/crypto/trng/dubhe_trng.c. Its header needs the
// engine's private include directories.
int arm_ce_seed_read(unsigned char* buffer, std::size_t size);
}

namespace newmota::platform {

/**
 * @brief Fills the buffer from the generator that also feeds the SDK's own mbedTLS.
 *
 * It samples ring oscillators; the engine's health tests are on and its deterministic generator is
 * bypassed (trng_config in dubhe_trng.c). driver_init() sets it up before Newmota runs. A mutex
 * serializes the callers of both cores, so the call needs a task. It waits for fresh samples
 * without a timeout and never reads the health tests' error flags, so it cannot report a generator
 * fault.
 * bk_rand() is not used: its generator can repeat its first values after each start
 * (ap/middleware/driver/trng/trng_driver.c).
 */
CryptoRandomResult crypto_random(void* const destination, const std::size_t size) {
    if (size == 0U)
        return CryptoRandomResult::success;
    if (destination == nullptr)
        return CryptoRandomResult::invalid_request;
    // The only error it returns is for a null buffer.
    return arm_ce_seed_read(static_cast<unsigned char*>(destination), size) == 0
               ? CryptoRandomResult::success
               : CryptoRandomResult::failed;
}

} // namespace newmota::platform
