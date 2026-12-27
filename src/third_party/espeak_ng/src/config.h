#pragma once
#define USE_ASYNC 0
#define USE_KLATT 0
#define USE_LIBPCAUDIO 0
#define USE_LIBSONIC 0
#define USE_MBROLA 0
#define USE_SPEECHPLAYER 0

#ifndef ESP_PLATFORM
// The BK7258's newlib looks these up in a table of 257 bytes, unchecked. eSpeak NG passes bytes of UTF-8
// as negative numbers, and whole code points.
#include <ctype.h>
static inline int ascii_isspace(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
static inline int ascii_tolower(int c) { return c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c; }
static inline int ascii_isalpha(int c) { return ascii_tolower(c) >= 'a' && ascii_tolower(c) <= 'z'; }
#undef isspace
#undef tolower
#undef isalpha
#define isspace ascii_isspace
#define tolower ascii_tolower
#define isalpha ascii_isalpha

// The messages have nowhere to go on the BK7258 and would link newlib's file functions.
#include <stdio.h>
#define fprintf(...) ((void)(0 && fprintf(__VA_ARGS__)))
#define printf(...) ((void)(0 && printf(__VA_ARGS__)))
#endif
