/*
  crypto_random_p4.cpp - ESP32-P4 cryptographic randomness

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file crypto_random_p4.cpp
 * @brief crypto_random() of the ESP32-P4: an HMAC-DRBG (SHA-256) seeded once per boot.
 *
 * The P4 has no radio to feed its random number generator. ESP-IDF's bootloader switches the
 * noise sources (SAR ADC, on revision 3 also a ring oscillator) off before the application
 * starts, and they cannot stay on because the ADC driver takes the SAR ADC over. So startup
 * switches them on for one seed, before app_main() and any use of the ADC.
 *
 * Reseeding: only by a restart. NIST SP 800-90A allows 2^48 requests per seed, which no uptime
 * reaches, and 64 KiB per request; the largest caller asks for 2 KiB.
 */

#include "newmota/platform/crypto_random.h"

#include "bearssl.h"
#include "bootloader_random.h"
#include "esp_bit_defs.h"
#include "esp_private/startup_internal.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "newmota_crypto.h"

#include <cstdint>
#include <cstring>

namespace newmota::platform {
namespace {
/** SP 800-90A needs 48 bytes (entropy and nonce) for 256-bit strength; the rest is margin, as
 * esp_fill_random() may read the first word right after the sources came on. */
constexpr std::size_t kSeedSize = 64;

br_hmac_drbg_context generator;
StaticSemaphore_t lock_storage;
SemaphoreHandle_t lock{}; // Set once the generator is seeded.

/** @brief Seeds the generator. esp_fill_random() keeps to the read rate ESP-IDF tested. */
void seed_generator() {
    std::uint8_t seed[kSeedSize];
    bootloader_random_enable();
    esp_fill_random(seed, sizeof(seed));
    bootloader_random_disable();
    br_hmac_drbg_init(&generator, &br_sha256_vtable, seed, sizeof(seed));
    nm_crypto_zero(seed, sizeof(seed));
    lock = xSemaphoreCreateMutexStatic(&lock_storage);
}
} // namespace

/**
 * Runs on core 0 before the scheduler starts. Follows the ADC driver's calibration constructor
 * and esp_security_init (103), which the hardware SHA-256 provider needs.
 */
ESP_SYSTEM_INIT_FN(newmota_crypto_random, SECONDARY, BIT(0), 210) {
    seed_generator();
    return ESP_OK;
}

CryptoRandomResult crypto_random(void* const destination, const std::size_t size) {
    if (size == 0)
        return CryptoRandomResult::success;
    if (destination == nullptr)
        return CryptoRandomResult::invalid_request;
    if (lock == nullptr) {
        std::memset(destination, 0, size);
        return CryptoRandomResult::unavailable;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    br_hmac_drbg_generate(&generator, destination, size);
    xSemaphoreGive(lock);
    return CryptoRandomResult::success;
}
} // namespace newmota::platform
