/*
  libc_runtime.cpp - Process functions and heap of newlib for the Armino AP image

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file libc_runtime.cpp
 * @brief Process functions of newlib, for an image without processes and files, and its heap.
 *
 * The SDK's own malloc() takes everything from PSRAM. Here small blocks stay in internal RAM,
 * among them all data that interrupts touch; large ones and Berry's go to PSRAM.
 */

#include <cerrno>
#include <cstddef>
#include <cstring>

#include <sys/time.h>

extern "C" {
#include <components/log.h>
#include <components/system.h>
#include <os/os.h>
#include <os/mem.h>

// Size of a block of either heap, from the SDK's heap_4.c; no header declares it.
size_t xPortPointerSize(void* block);
}

namespace {

/** @brief malloc() uses PSRAM from this size on, as ESP-IDF does by default. */
constexpr std::size_t kLargeBytes = 16384U;

/** @brief realloc() for both heaps. The SDK's versions read the new size from the old block. */
void* resize(void* const block, const std::size_t size, void* (*const allocate)(std::size_t)) {
    if (block == nullptr) {
        return allocate(size);
    }
    if (size == 0U) {
        os_free(block);
        return nullptr;
    }
    const auto old_size = xPortPointerSize(block);
    if (size <= old_size) {
        return block;
    }
    void* const replacement = allocate(size);
    if (replacement != nullptr) {
        std::memcpy(replacement, block, old_size);
        os_free(block);
    }
    return replacement;
}

} // namespace

extern "C" {

// These replace the SDK's weak versions in ap/components/bk_rtos/platform_stub.c, whose calloc()
// and free() call them or work for both heaps.
void* __wrap_malloc(const size_t size) {
    return size < kLargeBytes ? os_malloc(size) : psram_malloc(size);
}

void* __wrap__malloc_r(void*, const size_t size) {
    return __wrap_malloc(size);
}

void* __wrap_zalloc(const size_t size) {
    void* const block = __wrap_malloc(size);
    if (block != nullptr) {
        std::memset(block, 0, size);
    }
    return block;
}

void* __wrap_realloc(void* const block, const size_t size) {
    return resize(block, size, __wrap_malloc);
}

/** @brief Berry's allocator with USE_BERRY_PSRAM. */
void* berry_malloc(const size_t size) {
    return psram_malloc(size);
}

void* berry_realloc(void* const block, const size_t size) {
    return resize(block, size, psram_malloc);
}

void berry_free(void* const block) {
    os_free(block);
}

// The SDK links without the compiler's crtbegin.o, which defines it.
void* __dso_handle = &__dso_handle;

/** @brief Accepts the destructor of a static object and drops it: the image never exits. */
int __aeabi_atexit(void*, void (*)(void*), void*) {
    return 0;
}

/** @brief Resets the chip and records an assertion; newlib's own version would only stop. */
[[noreturn]] void abort() {
    BK_LOG_RAW("RTM: abort\r\n");
    bk_reboot_ex(RESET_SOURCE_CRASH_ASSERT);
    while (true) {}
}

/** @brief Berry's end after an error that no handler takes. */
[[noreturn]] void exit(int) {
    abort();
}

// Newlib's stdio keeps these linked. The SDK replaces printf() and its relatives, LittleFS does
// not use stdio, and no other caller exists.
int _close(int) {
    errno = ENOSYS;
    return -1;
}

int _lseek(int, int, int) {
    errno = ENOSYS;
    return -1;
}

// BearSSL links time(); TLS gives the validator Newmota's own clock instead.
int _gettimeofday(timeval*, void*) {
    errno = ENOSYS;
    return -1;
}

int _read(int, char*, int) {
    errno = ENOSYS;
    return -1;
}

int _write(int, const char*, int) {
    errno = ENOSYS;
    return -1;
}

} // extern "C"
