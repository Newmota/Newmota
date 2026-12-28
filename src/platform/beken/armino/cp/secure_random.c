/*
  secure_random.c - hardware random numbers for the BK7258's CP image

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file secure_random.c
 * @brief Replaces libc rand() as the source of the CP image's keys and nonces.
 *
 * The SDK seeds rand() with 31 bits, and the BLE controller seeds it again with its clock. The
 * linker (--wrap in CMakeLists.txt) sends four functions here: the WPA supplicant's
 * os_get_random(), mbedTLS's mbedtls_hardware_poll(), and the BLE controller's
 * ecc_gen_new_secret_key() and ble_aes_rand(), which make its P-256 key and the values that start
 * link encryption. All of them are called in tasks.
 *
 * Each 32 bytes are the SHA-256 of new words from two generators. The AP image uses the TRNG as well
 * and can switch it off during a read, so its words can repeat. Only the CP image uses the one in the
 * OTP block, but its driver reports no health errors. Neither has been measured by Newmota.
 *
 * The BLE controller's other calls of rand() stay, because it makes some of them in interrupts. The
 * HCI command LE Rand and resolvable private addresses are among them; Newmota uses neither.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <common/bk_assert.h>
#include <driver/otp.h>
#include <driver/trng.h>
#include <mbedtls/entropy.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>
#include <os/os.h>

enum {
    BLOCK_BYTES = 32,
    SOURCE_WORDS = 16, // of each generator for one block
    OTP_ATTEMPTS = 20,
    KEY_BYTES = 32,
    KEY_ATTEMPTS = 128, // one is enough in half of all cases
};

/** @brief The result of an AES block of the BLE controller. */
typedef void (*aes_result_t)(uint8_t status, const uint8_t* result, uint32_t source);

// From the prebuilt controller library, which has no headers. With copy it keeps its own copy of
// key and value.
void ble_aes_encrypt(
    const uint8_t* key, const uint8_t* value, bool copy, aes_result_t done, uint32_t source);

int __wrap_os_get_random(unsigned char* buffer, size_t size);
int __wrap_mbedtls_hardware_poll(void* data, unsigned char* output, size_t size, size_t* written);
void __wrap_ecc_gen_new_secret_key(uint8_t* key, bool forced);
void __wrap_ble_aes_rand(aes_result_t done, uint32_t source);

/**
 * @brief Reads one word from the generator in the OTP block.
 *
 * The OTP driver has no lock and fails while another task uses it. With interrupts off its whole
 * call is atomic for the CP image, which runs on one core. One word per call, because the driver
 * does not wait between words; a call wakes the block and waits until it is ready.
 */
static bool read_otp_word(uint32_t* const word) {
    for (int attempt = 0; attempt < OTP_ATTEMPTS; ++attempt) {
        if (attempt != 0) {
            (void)rtos_delay_milliseconds(1);
        }
        const uint32_t level = rtos_disable_int();
        const bk_err_t status = bk_otp_read_random_number(word, 1);
        rtos_enable_int(level);
        if (status == BK_OK) {
            return true;
        }
    }
    return false;
}

static bool random_block(uint8_t block[BLOCK_BYTES]) {
    uint32_t words[2 * SOURCE_WORDS];
    bool ok = bk_fill_rand(words, SOURCE_WORDS * sizeof(words[0])) == BK_OK;
    for (int i = SOURCE_WORDS; ok && i < 2 * SOURCE_WORDS; ++i) {
        ok = read_otp_word(&words[i]);
    }
    ok = ok && mbedtls_sha256((const unsigned char*)words, sizeof(words), block, 0) == 0;
    mbedtls_platform_zeroize(words, sizeof(words));
    return ok;
}

/** @brief Fills a buffer of any size and alignment; clears it and returns false on a failure. */
static bool fill_random(uint8_t* const buffer, const size_t size) {
    uint8_t block[BLOCK_BYTES];
    bool ok = true;
    for (size_t at = 0; ok && at < size; at += sizeof(block)) {
        ok = random_block(block);
        if (ok) {
            memcpy(buffer + at, block, size - at < sizeof(block) ? size - at : sizeof(block));
        }
    }
    mbedtls_platform_zeroize(block, sizeof(block));
    if (!ok) {
        memset(buffer, 0, size);
    }
    return ok;
}

/** @brief Restarts the chip: the BLE functions cannot report a failure to their caller. */
static void __attribute__((noreturn)) fail(void) {
    BK_ASSERT(false);
    while (1) {
    }
}

int __wrap_os_get_random(unsigned char* buffer, size_t size) {
    return fill_random(buffer, size) ? 0 : -1;
}

int __wrap_mbedtls_hardware_poll(void* data, unsigned char* output, size_t size, size_t* written) {
    (void)data;
    *written = 0;
    if (!fill_random(output, size)) {
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    }
    *written = size;
    return 0;
}

/** @brief Whether a key, least significant byte first, is 1 to half the order of P-256. */
static bool is_valid_key(const uint8_t key[KEY_BYTES]) {
    static const uint8_t limit[KEY_BYTES] = {0xa8, 0x92, 0x31, 0x7e, 0x61, 0xe5, 0xdc, 0x79, 0x42,
        0xcf, 0x8b, 0xd3, 0x56, 0x7d, 0x73, 0xde, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f,
        0x00, 0x00, 0x00, 0x80, 0xff, 0xff, 0xff, 0x7f};
    uint8_t any = 0;
    for (int i = 0; i < KEY_BYTES; ++i) {
        any |= key[i];
    }
    if (any == 0) {
        return false;
    }
    for (int i = KEY_BYTES - 1; i >= 0; --i) {
        if (key[i] != limit[i]) {
            return key[i] < limit[i];
        }
    }
    return true;
}

/** @brief Makes the controller's P-256 key; with @p forced the caller has set it. */
void __wrap_ecc_gen_new_secret_key(uint8_t* key, bool forced) {
    if (forced) {
        return;
    }
    for (int attempt = 0; attempt < KEY_ATTEMPTS; ++attempt) {
        if (!fill_random(key, KEY_BYTES)) {
            break;
        }
        if (is_valid_key(key)) {
            return;
        }
    }
    fail();
}

/** @brief Starts the AES block whose result is the controller's random value. */
void __wrap_ble_aes_rand(aes_result_t done, uint32_t source) {
    uint32_t words[8]; // key and value; the controller reads them as words
    if (!fill_random((uint8_t*)words, sizeof(words))) {
        fail();
    }
    ble_aes_encrypt((const uint8_t*)words, (const uint8_t*)(words + 4), true, done, source);
    mbedtls_platform_zeroize(words, sizeof(words));
}
