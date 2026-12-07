/*
  font_tamp.c - tamp decompressor for the embedded fonts

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file font_tamp.c
 * @brief Decompresses font blocks with the shared Tamp decompressor (support/tamp.c).
 */
#include "services/berry/modules/font/font_tamp.h"

#include "support/tamp.h"

enum { FONT_WINDOW_BITS = 8 };

bool font_tamp_decompress(
    unsigned char* output, size_t size, const unsigned char* stream, size_t length) {
    unsigned char window[1U << FONT_WINDOW_BITS];
    TampDecompressor decompressor;
    size_t made = 0, used = 0;
    if (tamp_decompressor_init(&decompressor, NULL, window, FONT_WINDOW_BITS) != TAMP_OK)
        return false;
    const tamp_res result =
        tamp_decompressor_decompress(&decompressor, output, size, &made, stream, length, &used);
    return result >= 0 && made == size;
}
