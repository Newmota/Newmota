/*
  libc_runtime.cpp - Process functions of newlib for the Armino AP image

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file libc_runtime.cpp
 * @brief Process functions of newlib, for an image without processes and files.
 */

#include <cerrno>

#include <sys/time.h>

extern "C" {
#include <components/log.h>
#include <components/system.h>
}

extern "C" {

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
