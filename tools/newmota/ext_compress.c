/*
  ext_compress.c - host tool for the Tamp members of Berry extension packages

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file ext_compress.c
 * @brief Compresses one member to a complete Tamp stream, or decompresses one.
 *
 * Usage: ext_compress c|d <input> <output>. Compression uses a 10-bit window; decompression
 * rejects a larger window and a custom dictionary, as the firmware does. The build compiles this without lazy matching,
 * which corrupts streams together with extended mode.
 */
#include <stdio.h>
#include <stdlib.h>

#include "compressor.h"
#include "decompressor.h"

enum { WINDOW_BITS = 10 };

static void fail(const char* message) {
    fprintf(stderr, "ext_compress: %s\n", message);
    exit(1);
}

static unsigned char* read_all(const char* path, size_t* size) {
    FILE* input = fopen(path, "rb");
    if (!input || fseek(input, 0, SEEK_END) != 0)
        fail("cannot read the input");
    const long length = ftell(input);
    unsigned char* data = malloc((size_t)length + 1);
    rewind(input);
    if (length < 0 || !data || fread(data, 1, (size_t)length, input) != (size_t)length)
        fail("cannot read the input");
    fclose(input);
    *size = (size_t)length;
    return data;
}

int main(int argc, char** argv) {
    if (argc != 4 || (argv[1][0] != 'c' && argv[1][0] != 'd') || argv[1][1])
        fail("usage: ext_compress c|d <input> <output>");
    size_t size = 0, written = 0, consumed = 0;
    unsigned char* input = read_all(argv[2], &size);
    unsigned char window[1 << WINDOW_BITS];
    size_t capacity = size + size / 4 + 64;
    tamp_res result;
    if (argv[1][0] == 'c') {
        TampConf conf = {0};
        conf.window = WINDOW_BITS;
        conf.literal = 8;
        conf.extended = 1;
        TampCompressor compressor;
        unsigned char* output = malloc(capacity);
        if (!output || tamp_compressor_init(&compressor, &conf, window) != TAMP_OK)
            fail("compressor setup failed");
        result = tamp_compressor_compress_and_flush(
            &compressor, output, capacity, &written, input, size, &consumed, false);
        if (result != TAMP_OK || consumed != size)
            fail("compression failed");
        input = output;
    } else {
        TampConf conf = {0};
        TampDecompressor decompressor;
        unsigned char* output = NULL;
        if (tamp_decompressor_read_header(&conf, input, size, &consumed) != TAMP_OK)
            fail("invalid stream header");
        if (conf.use_custom_dictionary)
            fail("a custom dictionary is not supported");
        if (tamp_decompressor_init(&decompressor, &conf, window, WINDOW_BITS) != TAMP_OK)
            fail("a window above 10 bits");
        do { /* Grow until the whole stream is consumed; the output size is not known. */
            capacity *= 4;
            output = realloc(output, capacity);
            if (!output)
                fail("out of memory");
            size_t made = 0, used = 0;
            result = tamp_decompressor_decompress(&decompressor, output + written,
                capacity - written, &made, input + consumed, size - consumed, &used);
            written += made;
            consumed += used;
        } while (result == TAMP_OUTPUT_FULL);
        if (result < 0)
            fail("invalid stream");
        input = output;
    }
    FILE* output = fopen(argv[3], "wb");
    if (!output || fwrite(input, 1, written, output) != written || fclose(output) != 0)
        fail("cannot write the output");
    return 0;
}
