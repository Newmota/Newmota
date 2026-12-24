/*
  jpeg_fill_bytes.cpp - Host check for JPEG fill bytes in the vendored JPEGDEC

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file jpeg_fill_bytes.cpp
 * @brief Checks Newmota's one change to JPEGDEC, so that an update cannot lose it unnoticed.
 *
 * Any number of FF fill bytes may precede a marker (ITU T.81, B.1.1.2). BK7258's hardware
 * encoder writes two before SOS.
 */
#include "JPEGDEC.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <vector>

namespace {
constexpr int kWidth = 16, kHeight = 8;

struct Picture final {
    std::uint8_t pixels[kWidth * kHeight]{};
    int drawn{};
};

/** @brief Builds a grayscale JPEG of two flat blocks, 168 and 108, with @p fill fill bytes. */
std::vector<std::uint8_t> make_jpeg(const std::size_t fill) {
    std::vector<std::uint8_t> jpeg{0xff, 0xd8};
    const auto add = [&jpeg](const std::initializer_list<std::uint8_t> data) {
        jpeg.insert(jpeg.end(), data);
    };
    jpeg.insert(jpeg.end(), fill, 0xff);
    add({0xff, 0xdb, 0, 67, 0}); // DQT, every step 8: a DC value is the block's gray level - 128
    jpeg.insert(jpeg.end(), 64, 8);
    add({0xff, 0xc0, 0, 11, 8, 0, kHeight, 0, kWidth, 1, 1, 0x11, 0}); // SOF0
    // DHT with one code each, "0": a six-bit difference for DC, end of block for AC.
    add({0xff, 0xc4, 0, 20, 0x00, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 6});
    add({0xff, 0xc4, 0, 20, 0x10, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    add({0xff, 0xfe, 0, 130}); // COM, as JPEGDEC refuses files below 256 bytes
    jpeg.insert(jpeg.end(), 128, 0);
    jpeg.insert(jpeg.end(), fill, 0xff);
    add({0xff, 0xda, 0, 8, 1, 1, 0x00, 0, 63, 0}); // SOS
    add({0x50, 0x06, 0xff, 0xd9});                 // DC +40, then -60, and EOI
    return jpeg;
}

int draw(JPEGDRAW* block) {
    auto& picture = *static_cast<Picture*>(block->pUser);
    const auto* const pixels = reinterpret_cast<const std::uint8_t*>(block->pPixels);
    for (int y = 0; y < block->iHeight; ++y) {
        for (int x = 0; x < block->iWidthUsed; ++x) {
            const int column = block->x + x, row = block->y + y;
            if (column < 0 || column >= kWidth || row < 0 || row >= kHeight)
                return 0;
            picture.pixels[row * kWidth + column] = pixels[y * block->iWidth + x];
            ++picture.drawn;
        }
    }
    return 1;
}

/** @brief Tests whether the JPEG with @p fill fill bytes opens and gives every pixel. */
bool decodes(const std::size_t fill) {
    static JPEGDEC decoder;
    auto jpeg = make_jpeg(fill);
    Picture picture;
    if (!decoder.openRAM(jpeg.data(), static_cast<int>(jpeg.size()), draw) ||
        decoder.getWidth() != kWidth || decoder.getHeight() != kHeight)
        return false;
    decoder.setUserPointer(&picture);
    decoder.setPixelType(EIGHT_BIT_GRAYSCALE);
    if (decoder.decode(0, 0, 0) != 1 || picture.drawn != kWidth * kHeight)
        return false;
    for (int i = 0; i < kWidth * kHeight; ++i) {
        if (std::abs(picture.pixels[i] - (i % kWidth < 8 ? 168 : 108)) > 1)
            return false;
    }
    return true;
}
} // namespace

int main() {
    int failures{};
    for (std::size_t fill = 0; fill <= 3; ++fill) {
        if (!decodes(fill)) {
            std::fprintf(stderr, "JPEG fill bytes: %zu before DQT and SOS do not decode\n", fill);
            ++failures;
        }
    }
    return failures ? 1 : 0;
}
