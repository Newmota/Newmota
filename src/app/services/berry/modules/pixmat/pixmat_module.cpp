/*
  pixmat_module.cpp - Berry pixel matrix and framebuffer class

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  pixmat.noise() (smooth(), lerp(), gradient(), mix_hash() and Noise()) is adapted from the
  Perlin noise functions by dedehai in WLED's wled00/util.cpp,
  https://github.com/wled/WLED, commit 47023f4:
    Copyright (c) 2016-present Christian Schwinne and individual WLED contributors
    Licensed under the EUPL v. 1.2 or later
  Modified for Newmota in 2026: one function for 1D to 3D and both widths, called from Berry.

  pixmat.blur() (blur_line() and Blur()) is adapted from Segment::blur() and blur2D() in WLED's
  wled00/FX_fcn.cpp and FX_2Dfcn.cpp, same commit, copyright and license.
  Modified for Newmota in 2026: one channel at a time, in place, for 1 to 4 bytes per pixel.

  Both are distributed here under the GPL v3 by the compatibility clause of the EUPL v. 1.2
  (Article 5).

  WLED's blur derives from blur1d() in FastLED's colorutils.cpp:
    The MIT License (MIT)

    Copyright (c) 2013 FastLED

    Permission is hereby granted, free of charge, to any person obtaining a copy of this
    software and associated documentation files (the "Software"), to deal in the Software
    without restriction, including without limitation the rights to use, copy, modify, merge,
    publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons
    to whom the Software is furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in all copies or
    substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
    INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR
    PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE
    FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
    OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
    DEALINGS IN THE SOFTWARE.
*/
/** @file pixmat_module.cpp
 *  @brief Implements the Berry pixel matrix and framebuffer class.
 */

#include "services/berry/modules/pixmat/pixmat_module.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
extern "C" {
#include "berry.h"
#include "be_byteslib.h"
}

namespace {

using Matrix = newmota::PixmatBuffer;

/* Arguments are read as Tasmota reads them, without type or range checks: scripts are assumed
 * correct. Only what keeps memory access in bounds is checked. */

/** @brief Reads an integer argument without a type check. */
int arg(bvm* vm, int at) {
    return static_cast<int>(be_toint(vm, at));
}

/** @brief Reads an 8-bit argument, keeping its low byte as Tasmota's casts do. */
int byte_arg(bvm* vm, int at) {
    return static_cast<std::uint8_t>(be_toint(vm, at));
}

/** @brief Stores an integer-valued hidden field on a pixmat instance. */
void member(bvm* vm, const char* name, bint value) {
    be_pushint(vm, value);
    be_setmember(vm, 1, name);
    be_pop(vm, 1);
}

/** @brief Validates matrix dimensions and returns the required buffer length. */
std::size_t dimensions(bvm* vm, int w, int h, int bpp) {
    if (w < 1 || h < 1 || bpp < 0 || bpp > 4)
        be_raise(vm, "value_error", "invalid pixmat dimensions or bpp (0..4)");
    const auto wide = static_cast<std::uint64_t>(w), tall = static_cast<std::uint64_t>(h);
    const auto need = bpp ? wide * tall * static_cast<unsigned>(bpp) : wide * ((tall + 7U) / 8U);
    if (need > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
        be_raise(vm, "value_error", "invalid pixmat dimensions or bpp (0..4)");
    return static_cast<std::size_t>(need);
}

/** @brief Validates a Berry bytes buffer and returns its current address.
 *
 *  Reads the bytes members as be_tobytes() does, without its second class check, and reads the
 *  size only when the caller writes.
 */
const std::uint8_t* bytes(
    bvm* vm, int at, std::size_t need, bool write, std::size_t* size = nullptr) {
    if (!be_isbytes(vm, at))
        be_raise(vm, "type_error", "expected bytes buffer");
    at = be_absindex(vm, at);
    if (write) {
        be_getmember(vm, at, ".size");
        const bool readonly = be_toint(vm, -1) == BYTES_SIZE_SOLIDIFIED;
        be_pop(vm, 1);
        if (readonly)
            be_raise(vm, "value_error", "pixmat buffer is read only");
    }
    be_getmember(vm, at, ".p");
    const auto* data = static_cast<const std::uint8_t*>(be_tocomptr(vm, -1));
    be_getmember(vm, at, ".len");
    const auto length = static_cast<std::size_t>(static_cast<std::int32_t>(be_toint(vm, -1)));
    be_pop(vm, 2);
    if (!data)
        be_raise(vm, "value_error", "operation not allowed on <null> pointer");
    if (length < need)
        be_raise(vm, "value_error", "pixmat buffer too small or closed");
    if (size)
        *size = length;
    return data;
}

/** @brief Bits of the pixel format, bpp << 1 | serpentine, kept beside one dimension. */
constexpr int kFormatBits = 4;

/** @brief Dimensions below this bound leave room for the format bits in an int. */
constexpr int kFormatRoom = 1 << (31 - kFormatBits);

/** @brief Stores the fixed layout in the two hidden fields \c .w and \c .h.
 *
 *  Berry integers are 32 bits on the devices, so width, height and format need two fields. Each
 *  dimension may reach INT_MAX, but the validated buffer bound keeps the height below 2^7 when
 *  the width reaches 2^27. The format bits go below the width when it is smaller, and a negative
 *  \c .w says they went below the height instead.
 */
void store_layout(bvm* vm, int w, int h, int bpp, int serp) {
    const int format = (bpp << 1) | serp;
    const bool beside_width = w < kFormatRoom;
    member(vm, ".w", beside_width ? (w << kFormatBits) | format : -w);
    member(vm, ".h", beside_width ? h : (h << kFormatBits) | format);
}

/** @brief Resolves matrix layout and the current backing buffer address.
 *
 *  There is no class check: whatever the value holds, the layout must pass dimensions() and
 *  \c _buf must be bytes at least that long. The buffer is resolved every call, because the
 *  bytes may be resized, closed or replaced between calls.
 */
Matrix matrix(bvm* vm, int at, bool write) {
    at = be_absindex(vm, at);
    be_getmember(vm, at, ".w");
    be_getmember(vm, at, ".h");
    const int w = arg(vm, -2), h = arg(vm, -1);
    be_pop(vm, 2);
    const bool beside_width = w >= 0;
    const int format = (beside_width ? w : h) & ((1 << kFormatBits) - 1);
    Matrix m;
    // Negated as unsigned: a foreign value may hold INT_MIN, which dimensions() then refuses.
    m.width = beside_width ? w >> kFormatBits : static_cast<int>(0U - static_cast<unsigned>(w));
    m.height = beside_width ? h : h >> kFormatBits;
    m.bpp = format >> 1;
    m.serpentine = (format & 1) != 0;
    const auto need = dimensions(vm, m.width, m.height, m.bpp);
    be_getmember(vm, at, "_buf");
    m.data = const_cast<std::uint8_t*>(bytes(vm, -1, need, write));
    be_pop(vm, 1);
    return m;
}

/** @brief Tests whether two contiguous byte ranges overlap. */
bool overlap(const Matrix& a, const Matrix& b) {
    const auto x = reinterpret_cast<std::uintptr_t>(a.data);
    const auto y = reinterpret_cast<std::uintptr_t>(b.data);
    return x <= y ? y - x < a.size() : x - y < b.size();
}

/** @brief Unpacks a packed integer into big-endian per-channel bytes. */
void unpack(std::uint32_t color, int bpp, std::uint8_t* out) {
    for (int c = bpp - 1; c >= 0; --c) {
        out[c] = static_cast<std::uint8_t>(color);
        color >>= 8;
    }
}

/** @brief Scales one channel by an 8-bit factor with rounding. */
std::uint8_t scale(std::uint8_t value, int factor) {
    return static_cast<std::uint8_t>(
        (static_cast<unsigned>(value) * static_cast<unsigned>(factor) + 127U) / 255U);
}

/** @brief Converts a hue of 0..1535 (six 256-step sectors) and saturation to RGB at value v. */
void hsv_rgb(int h, int sat, std::uint8_t v, std::uint8_t* rgb) {
    const auto low = scale(v, 255 - sat), q = scale(v, 255 - (sat * (h & 255) / 255));
    const auto t = scale(v, 255 - (sat * (255 - (h & 255)) / 255));
    const std::uint8_t table[6][3] = {
        {v, t, low}, {q, v, low}, {low, v, t}, {low, q, v}, {t, low, v}, {v, low, q}};
    std::memcpy(rgb, table[h >> 8], 3);
}

/** @brief Checks whether a logical coordinate lies inside a matrix. */
bool inside(const Matrix& m, bint x, bint y) {
    return x >= 0 && x < m.width && y >= 0 && y < m.height;
}

/** @brief Initializes owned, wrapped, or bitplane-backed matrix storage in \c _buf.
 *
 *  As in Tasmota, \c _buf holds the wrapped bytes; an owned matrix keeps its Berry bytes there too.
 */
int Init(bvm* vm) {
    const int argc = be_top(vm);
    const bool external = argc >= 2 && be_isbytes(vm, 2);
    const bool bitplane = external && argc == 3;
    int w{}, h{}, bpp{1}, serp{};
    std::size_t length{};
    if (bitplane) {
        const auto stride = be_toint(vm, 3);
        (void)be_tobytes(vm, 2, &length);
        if (stride < 1 || stride > std::numeric_limits<int>::max() / 8 ||
            length % static_cast<std::size_t>(stride))
            be_raise(vm, "value_error", "invalid bitplane dimensions");
        w = static_cast<int>(stride) * 8;
        h = static_cast<int>(length / static_cast<std::size_t>(stride));
    } else {
        const int first = external ? 3 : 2;
        w = arg(vm, first);
        h = arg(vm, first + 1);
        bpp = arg(vm, first + 2);
        serp = argc > first + 2 && be_tobool(vm, first + 3) ? 1 : 0;
    }
    const auto need = dimensions(vm, w, h, bpp);
    if (external && !bitplane) {
        (void)bytes(vm, 2, need, true);
        be_pushvalue(vm, 2);
    } else {
        be_pushbytes(vm, nullptr, need);
        auto* data = const_cast<std::uint8_t*>(bytes(vm, -1, need, false));
        if (bitplane) {
            /* Resolve source storage after the allocation, which may invoke the collector. */
            const auto* bits = static_cast<const std::uint8_t*>(be_tobytes(vm, 2, &length));
            for (std::size_t i = 0; i < need; ++i)
                data[i] = (bits[i / 8] & (0x80U >> (i & 7U))) ? 255 : 0;
        }
    }
    be_setmember(vm, 1, "_buf");
    be_pop(vm, 1);
    store_layout(vm, w, h, bpp, serp);
    be_return_nil(vm);
}

/** @brief Releases the instance's reference to its framebuffer. */
int Deinit(bvm* vm) {
    be_pushnil(vm);
    be_setmember(vm, 1, "_buf");
    be_pop(vm, 1);
    be_return_nil(vm);
}

/** @brief Returns the logical matrix width. */
int Width(bvm* vm) {
    be_pushint(vm, matrix(vm, 1, false).width);
    be_return(vm);
}

/** @brief Returns the logical matrix height. */
int Height(bvm* vm) {
    be_pushint(vm, matrix(vm, 1, false).height);
    be_return(vm);
}

/** @brief Reads a packed pixel, returning nil outside the matrix bounds. */
int Get(bvm* vm) {
    const auto x = be_toint(vm, 2), y = be_toint(vm, 3);
    const auto m = matrix(vm, 1, false);
    if (!inside(m, x, y))
        be_return_nil(vm);
    if (!m.bpp) {
        be_pushint(vm, m.bit(static_cast<int>(x), static_cast<int>(y)) ? 1 : 0);
        be_return(vm);
    }
    const auto* p = m.pixel(static_cast<int>(x), static_cast<int>(y));
    std::uint32_t color{};
    for (int c = 0; c < m.bpp; ++c)
        color = (color << 8) | p[c];
    be_pushint(vm, static_cast<bint>(static_cast<std::int32_t>(color)));
    be_return(vm);
}

/** @brief Writes a packed color or HSV value to one logical pixel. */
int Set(bvm* vm) {
    const int argc = be_top(vm);
    const auto x = be_toint(vm, 2), y = be_toint(vm, 3);
    const auto m = matrix(vm, 1, true);
    std::uint8_t p[4]{};
    const int bri = argc == 5 || argc == 7 ? byte_arg(vm, argc) : 255;
    if (!m.bpp) {
        const bool on = argc <= 5 ? be_toint(vm, 4) != 0 && bri != 0
                                  : scale(static_cast<std::uint8_t>(byte_arg(vm, 6)), bri) != 0;
        if (inside(m, x, y))
            m.put_bit(static_cast<int>(x), static_cast<int>(y), on);
        be_return_nil(vm);
    }
    if (argc <= 5)
        unpack(static_cast<std::uint32_t>(be_toint(vm, 4)), m.bpp, p);
    else {
        // Wrapped into 0..359, which keeps the sector index of hsv_rgb() in its table.
        auto hue = be_toint(vm, 4) % 360;
        if (hue < 0)
            hue += 360;
        const int sat = byte_arg(vm, 5);
        const auto v = static_cast<std::uint8_t>(byte_arg(vm, 6));
        if (m.bpp <= 2) {
            p[0] = v;
            p[1] = v;
        } else {
            // RGBW stores W R G B, as packed 0xWWRRGGBB; white stays zero.
            hsv_rgb(static_cast<int>(hue) * 1536 / 360, sat, v, p + (m.bpp == 4 ? 1 : 0));
        }
    }
    for (int c = 0; c < m.bpp; ++c)
        p[c] = scale(p[c], bri);
    if (inside(m, x, y))
        std::memcpy(
            m.pixel(static_cast<int>(x), static_cast<int>(y)), p, static_cast<std::size_t>(m.bpp));
    be_return_nil(vm);
}

/** @brief Fills every matrix byte with one value. */
int Clear(bvm* vm) {
    const int value = be_top(vm) >= 2 ? byte_arg(vm, 2) : 0;
    const auto m = matrix(vm, 1, true);
    std::memset(m.data, value, m.size());
    be_return_nil(vm);
}

/** @brief Describes clipped source and destination rectangles for a blit. */
struct Region {
    int sx{}, sy{}, dx{}, dy{}, width{}, height{};
};

/** @brief Clips a source rectangle against the destination matrix bounds. */
Region clip(const Matrix& dest, int sw, int sh, bint dx, bint dy) {
    Region r;
    // Unchecked sizes: an empty or negative source draws nothing.
    if (sw < 1 || sh < 1 || dx >= dest.width || dy >= dest.height || dx <= -static_cast<bint>(sw) ||
        dy <= -static_cast<bint>(sh))
        return r;
    r.sx = dx < 0 ? static_cast<int>(-dx) : 0;
    r.sy = dy < 0 ? static_cast<int>(-dy) : 0;
    r.dx = dx > 0 ? static_cast<int>(dx) : 0;
    r.dy = dy > 0 ? static_cast<int>(dy) : 0;
    r.width = std::min(sw - r.sx, dest.width - r.dx);
    r.height = std::min(sh - r.sy, dest.height - r.dy);
    return r;
}

/** @brief Blits a matrix or draws an MSB-first packed glyph with clipping. */
int Blit(bvm* vm) {
    const int argc = be_top(vm);
    if (argc >= 2 && be_isbytes(vm, 2)) {
        const int w = arg(vm, 3), h = arg(vm, 4);
        const int rowbytes = w / 8 + (w % 8 != 0 ? 1 : 0);
        const int stride = argc >= 8 ? arg(vm, 8) : rowbytes;
        // The glyph must fit its bytes: positive size and rows at least rowbytes apart.
        if (w < 1 || h < 1 || stride < rowbytes)
            be_raise(vm, "value_error", "invalid glyph geometry");
        const auto required = static_cast<std::uint64_t>(h - 1) * static_cast<unsigned>(stride) +
                              static_cast<unsigned>(rowbytes);
        if (required > std::numeric_limits<std::size_t>::max())
            be_raise(vm, "value_error", "glyph size overflow");
        const auto m = matrix(vm, 1, true);
        const auto* bits = bytes(vm, 2, static_cast<std::size_t>(required), false);
        newmota::pixmat_draw_glyph(m, bits, w, h, stride, be_toint(vm, 5), be_toint(vm, 6),
            static_cast<std::uint32_t>(be_toint(vm, 7)), nullptr);
        be_return_nil(vm);
    }
    const auto dx = be_toint(vm, 3), dy = be_toint(vm, 4);
    // A nil brightness or tint keeps the colors, as in Tasmota.
    const int bri = argc >= 5 && !be_isnil(vm, 5) ? byte_arg(vm, 5) : 255;
    const bool tinted = argc >= 6 && !be_isnil(vm, 6);
    const bool transparent = argc >= 7 && be_tobool(vm, 7);
    const auto color = tinted ? static_cast<std::uint32_t>(be_toint(vm, 6)) : 0U;
    const auto dest = matrix(vm, 1, true), src = matrix(vm, 2, false);
    // Other conversions would read past a source pixel, as Tasmota also refuses them.
    if (dest.bpp != src.bpp && (src.bpp > 1 || !dest.bpp))
        be_raise(vm, "value_error", "unsupported pixmat bpp conversion");
    // Shared storage is copied in a safe order; differing layouts over it give mixed pixels.
    const bool alias = overlap(dest, src);
    const auto r = clip(dest, src.width, src.height, dx, dy);
    std::uint8_t tint[4]{}, p[4]{};
    unpack(color, dest.bpp, tint);
    const bool reverse_y = alias && r.dy > r.sy;
    const bool reverse_x = alias && r.dy == r.sy && r.dx > r.sx;
    const bool bit_on = bri != 0 && (!tinted || color != 0);
    const int in_bytes = src.bpp ? src.bpp : 1;
    // Grayscale or 1-bit into RGBW leaves white zero, as set() with HSV, unless a tint sets it.
    const int first = dest.bpp == 4 && src.bpp <= 1 && !tinted ? 1 : 0;
    for (int n = 0; n < r.height; ++n) {
        const int y = reverse_y ? r.height - 1 - n : n;
        const int sy = r.sy + y, ty = r.dy + y;
        const bool source_reversed = src.serpentine && (sy & 1);
        const bool target_reversed = dest.serpentine && (ty & 1);
        if (dest.bpp && src.bpp == dest.bpp && bri == 255 && !tinted && !transparent &&
            source_reversed == target_reversed) {
            auto* out = dest.pixel(r.dx + (target_reversed ? r.width - 1 : 0), ty);
            const auto* in = src.pixel(r.sx + (source_reversed ? r.width - 1 : 0), sy);
            if (r.width) {
                const auto count = static_cast<std::size_t>(r.width) * dest.bpp;
                if (alias)
                    std::memmove(out, in, count);
                else
                    std::memcpy(out, in, count);
            }
            continue;
        }
        for (int k = 0; k < r.width; ++k) {
            const int x = reverse_x ? r.width - 1 - k : k;
            if (!dest.bpp) {
                const bool on = src.bit(r.sx + x, sy);
                if (on || !transparent)
                    dest.put_bit(r.dx + x, ty, bit_on && on);
                continue;
            }
            std::uint8_t level{};
            const std::uint8_t* in = &level;
            if (src.bpp)
                in = src.pixel(r.sx + x, sy);
            else
                level = src.bit(r.sx + x, sy) ? 255 : 0;
            // Black source pixels are transparent when asked and in grayscale or 1-bit
            // expansion. The test reads the source, before tint and brightness.
            if (transparent || (src.bpp <= 1 && dest.bpp != src.bpp)) {
                int c = 0;
                while (c < in_bytes && in[c] == 0)
                    ++c;
                if (c == in_bytes)
                    continue;
            }
            for (int c = first; c < dest.bpp; ++c) {
                p[c] = in[src.bpp <= 1 ? 0 : c];
                if (tinted)
                    p[c] = scale(p[c], tint[c]);
                p[c] = scale(p[c], bri);
            }
            std::memcpy(dest.pixel(r.dx + x, ty), p, static_cast<std::size_t>(dest.bpp));
        }
    }
    be_return_nil(vm);
}

/** @brief Scrolls one pixel, wrapping the edge or taking it from a source. */
int Scroll(bvm* vm) {
    const int dir = arg(vm, 2) & 3;
    const auto d = matrix(vm, 1, true);
    // As in Tasmota, anything but a matrix as source wraps the outgoing edge.
    bool source = false;
    if (be_top(vm) >= 3) {
        be_getmember(vm, 3, ".w");
        source = be_isint(vm, -1);
        be_pop(vm, 1);
    }
    const auto s = source ? matrix(vm, 3, false) : d;
    // A smaller source would be read past its end.
    if (d.width != s.width || d.height != s.height || d.bpp != s.bpp)
        be_raise(vm, "value_error", "scroll source dimensions and bpp must match");
    const bool alias = overlap(d, s);
    const bool vertical = dir == 0 || dir == 2;
    const bool forward = dir < 2;
    const int length = vertical ? d.height : d.width;
    const int lines = vertical ? d.width : d.height;
    const int first = forward ? 0 : length - 1;
    const int source_edge = alias ? first : length - 1 - first;
    for (int line = 0; line < lines; ++line) {
        if (!d.bpp) {
            auto read = [&](const Matrix& m, int n) {
                return vertical ? m.bit(line, n) : m.bit(n, line);
            };
            auto write = [&](int n, bool on) {
                vertical ? d.put_bit(line, n, on) : d.put_bit(n, line, on);
            };
            const bool edge = read(s, source_edge);
            for (int n = 0; n < length - 1; ++n) {
                const int at = forward ? n : length - 1 - n;
                write(at, read(d, at + (forward ? 1 : -1)));
            }
            write(length - 1 - first, edge);
            continue;
        }
        auto point = [&](const Matrix& m, int n) {
            return vertical ? m.pixel(line, n) : m.pixel(n, line);
        };
        std::uint8_t edge[4]{};
        std::memcpy(edge, point(s, source_edge), static_cast<std::size_t>(d.bpp));
        for (int n = 0; n < length - 1; ++n) {
            const int at = forward ? n : length - 1 - n;
            std::memcpy(
                point(d, at), point(d, at + (forward ? 1 : -1)), static_cast<std::size_t>(d.bpp));
        }
        std::memcpy(point(d, length - 1 - first), edge, static_cast<std::size_t>(d.bpp));
    }
    be_return_nil(vm);
}

/** @brief Divides a value of at most 255 * 255 by 255 with rounding, without a division. */
unsigned div255(unsigned x) {
    x += 128U;
    return (x + (x >> 8)) >> 8;
}

/** @brief Blends one channel from @p a (amount 0) to @p b (amount 255). */
std::uint8_t blend(unsigned a, unsigned b, unsigned amount) {
    return static_cast<std::uint8_t>(div255(a * (255U - amount) + b * amount));
}

/** @brief Tasmota's changeUIntScale() for the small ranges of palettes. */
unsigned rescale(
    unsigned num, unsigned from_min, unsigned from_max, unsigned to_min, unsigned to_max) {
    if (from_min >= from_max)
        return std::min(to_min, to_max);
    num = std::min(std::max(num, from_min), from_max);
    if (to_min > to_max) {
        num = from_max - num + from_min;
        std::swap(to_min, to_max);
    }
    if (num == from_min)
        return to_min;
    if (num == from_max)
        return to_max;
    const unsigned span = from_max - from_min, offset = num - from_min;
    const unsigned out =
        to_max - to_min > span
            ? (offset * (to_max - to_min) * 2U / span + 1U) / 2U + to_min
            : (offset * 2U + 1U) * (to_max - to_min + 1U) / ((span + 1U) * 2U) + to_min;
    return std::min(out, to_max);
}

/** @brief A palette argument: 4-byte (position, R, G, B) entries, or none for the HSV wheel. */
struct Palette {
    const std::uint8_t* data{};
    unsigned slots{};
    unsigned ticks{}; ///< Sum of the tick counts when the first position is not zero.
};

/** @brief Reads a palette argument: nil or bytes of 4-byte entries; extra bytes are ignored. */
Palette palette_arg(bvm* vm, int at) {
    Palette pal;
    if (be_isnil(vm, at))
        return pal;
    std::size_t size{};
    // At least one entry, which every lookup reads. Berry bytes stay far below the entry count
    // whose tick sums would overflow rescale()'s 32-bit products.
    pal.data = bytes(vm, at, 4, false, &size);
    pal.slots = static_cast<unsigned>(size / 4);
    // As Tasmota's rich_palette: a nonzero first position makes every position a tick count.
    for (unsigned i = 0; pal.data[0] && i + 1 < pal.slots; ++i)
        pal.ticks += pal.data[i * 4];
    return pal;
}

/** @brief Looks up palette @p value (0..255) as Tasmota's rich_palette, then scales it. */
void palette_rgb(const Palette& pal, unsigned value, unsigned bri, std::uint8_t* rgb) {
    if (!pal.data) {
        hsv_rgb(static_cast<int>(value) * 6, 255, 255, rgb);
    } else if (pal.slots == 1) {
        std::memcpy(rgb, pal.data + 1, 3);
    } else {
        // The last segment whose start is at most value; the first one below that.
        unsigned idx = 0, sum = 0;
        auto start = [&](unsigned at, unsigned ticks) {
            return pal.ticks ? rescale(ticks, 0, pal.ticks, 0, 255) : pal.data[at * 4];
        };
        unsigned t0 = start(0, 0), t1 = start(1, pal.data[0]);
        while (idx + 2 < pal.slots && t1 <= value) {
            sum += pal.data[idx * 4];
            ++idx;
            t0 = t1;
            t1 = start(idx + 1, sum + pal.data[idx * 4]);
        }
        const auto* a = pal.data + idx * 4 + 1;
        for (int c = 0; c < 3; ++c)
            rgb[c] = static_cast<std::uint8_t>(rescale(value, t0, t1, a[c], a[c + 4]));
    }
    if (bri != 255)
        for (int c = 0; c < 3; ++c)
            rgb[c] = static_cast<std::uint8_t>(rescale(rgb[c], 0, 255, 0, bri));
}

/** @brief Fills RGB(W) pixels from a palette, by index progression or per-pixel index bytes. */
int PaletteFill(bvm* vm) {
    const int argc = be_top(vm);
    const bool indexed = argc >= 3 && be_isbytes(vm, 3);
    const int bri_at = indexed ? 4 : 5;
    const auto bri = static_cast<unsigned>(argc >= bri_at ? byte_arg(vm, bri_at) : 255);
    auto index = indexed ? 0U : static_cast<unsigned>(be_toint(vm, 3));
    const auto step = indexed ? 0U : static_cast<unsigned>(be_toint(vm, 4));
    const auto m = matrix(vm, 1, true);
    const auto pal = palette_arg(vm, 2);
    const auto* indices =
        indexed ? bytes(vm, 3, static_cast<std::size_t>(m.width) * m.height, false) : nullptr;
    std::uint8_t rgb[4]{}; // RGBW is W R G B with white zero, as set() with HSV writes it
    for (int y = 0, i = 0; y < m.height; ++y)
        for (int x = 0; x < m.width; ++x, ++i, index += step) {
            palette_rgb(pal, indices ? indices[i] : index & 0xFFU, bri, rgb + (m.bpp == 4 ? 1 : 0));
            std::memcpy(m.pixel(x, y), rgb, static_cast<std::size_t>(m.bpp));
        }
    be_return_nil(vm);
}

/** @brief Returns the packed 0xRRGGBB palette color of one index; a static method. */
int PaletteColor(bvm* vm) {
    // pixmat.color() passes no receiver; an instance call passes it first.
    const int base = be_isinstance(vm, 1) && !be_isbytes(vm, 1) ? 2 : 1;
    const int argc = be_top(vm) - base + 1;
    const auto pal = palette_arg(vm, base);
    std::uint8_t rgb[3];
    // The index keeps its low byte, which also bounds the HSV wheel's sector table.
    palette_rgb(pal, static_cast<unsigned>(byte_arg(vm, base + 1)),
        static_cast<unsigned>(argc >= 3 ? byte_arg(vm, base + 2) : 255), rgb);
    be_pushint(vm, static_cast<bint>(rgb[0] << 16 | rgb[1] << 8 | rgb[2]));
    be_return(vm);
}

/** @brief WLED's smoothstep of a 16-bit fraction, scaled to 14 bits. */
std::uint32_t smooth(std::uint32_t t) {
    return ((t * t >> 16) * ((3U << 16) - (t << 1))) >> 18;
}

/** @brief WLED's lerpPerlin(): interpolates with a 14-bit weight. */
std::int32_t lerp(std::int32_t a, std::int32_t b, std::int32_t t) {
    return a + (((b - a) * t) >> 14);
}

/** @brief WLED's hashToGradient(): -2..1 from the low two bits. */
std::int32_t gradient(std::uint32_t h) {
    return static_cast<std::int32_t>(h & 3U) - 2;
}

/** @brief WLED's corner hash finish shared by all dimensions. */
std::uint32_t mix_hash(std::uint32_t h) {
    h ^= h >> 15;
    h *= 0x92C3412BU;
    return h ^ (h >> 13);
}

/** @brief WLED's perlin8() or, with `wide`, perlin16() of one to three coordinates; static.
 *
 *  Fixed-point Perlin noise; origin and license are in the file header. A nil or omitted coordinate
 *  selects fewer dimensions. perlin8 reads 16-bit coordinates and returns 0..255; perlin16
 *  reads 32-bit coordinates and returns 16 bits. Only perlin8 wraps the lattice at 256.
 */
int Noise(bvm* vm) {
    const int argc = be_top(vm), base = argc && be_isinstance(vm, 1) ? 2 : 1;
    const bool wide = argc >= base + 3 && be_tobool(vm, base + 3);
    std::uint32_t at[3]{};
    int dims = 0;
    while (dims < 3 && argc >= base + dims && !be_isnil(vm, base + dims)) {
        const auto value = static_cast<std::uint32_t>(be_toint(vm, base + dims));
        at[dims++] = wide ? value : (value & 0xFFFFU) << 8;
    }
    dims = dims ? dims : 1; // no coordinate reads as x 0
    const std::uint32_t wrap = wide ? ~0U : 0xFFU;
    std::uint32_t low[3]{}, high[3]{};
    std::int32_t near[3]{}, far[3]{};
    for (int d = 0; d < dims; ++d) {
        low[d] = at[d] >> 16;
        high[d] = (low[d] + 1U) & wrap;
        near[d] = static_cast<std::int32_t>(at[d] & 0xFFFFU);
        far[d] = near[d] - 0x10000;
    }
    std::int32_t raw;
    if (dims == 1) {
        auto corner = [](std::uint32_t c, std::int32_t d) {
            const auto h = mix_hash(c * 0x27D4EB2DU);
            return (gradient(h ^ (h >> 7)) * d) >> 1;
        };
        raw = lerp(corner(low[0], near[0]), corner(high[0], far[0]),
            static_cast<std::int32_t>(smooth(static_cast<std::uint32_t>(near[0]))));
    } else {
        // The four XY corner hashes, then one Z plane for 2D or two for 3D.
        const bool solid = dims == 3;
        const std::uint32_t hx[2] = {low[0] * 0x27D4EB2DU, high[0] * 0x27D4EB2DU};
        const std::uint32_t hy[2] = {low[1] * 0xB5297A4DU, high[1] * 0xB5297A4DU};
        const auto tx = static_cast<std::int32_t>(smooth(static_cast<std::uint32_t>(near[0])));
        const auto ty = static_cast<std::int32_t>(smooth(static_cast<std::uint32_t>(near[1])));
        std::int32_t plane[2]{};
        for (int p = 0; p < (solid ? 2 : 1); ++p) {
            const std::uint32_t hz = solid ? (p ? high[2] : low[2]) * 0x1B56C4E9U : 0U;
            const std::int32_t dz = p ? far[2] : near[2];
            std::int32_t row[2];
            for (int j = 0; j < 2; ++j) {
                const std::int32_t dy = j ? far[1] : near[1];
                std::int32_t g[2];
                for (int i = 0; i < 2; ++i) {
                    const auto h = mix_hash(hx[i] ^ hy[j] ^ hz);
                    const std::int32_t sx = gradient(h) * (i ? far[0] : near[0]);
                    g[i] = solid ? ((sx + gradient(h >> 2) * dy + gradient(h >> 3) * dz) * 85) >> 9
                                 : (sx + gradient(h >> 1) * dy) >> 2;
                }
                row[j] = lerp(g[0], g[1], tx);
            }
            plane[p] = lerp(row[0], row[1], ty);
        }
        raw = solid ? lerp(plane[0], plane[1],
                          static_cast<std::int32_t>(smooth(static_cast<std::uint32_t>(near[2]))))
                    : plane[0];
    }
    // WLED's scaling per dimension: perlin16 factor and offset, then perlin8's.
    static constexpr std::int32_t scaling[2][3][2] = {{{1353, 32769}, {1620, 32771}, {2015, 33168}},
        {{1159, 32803}, {1537, 32725}, {1731, 33147}}};
    const auto& s = scaling[wide][dims - 1];
    const auto value = static_cast<std::uint16_t>(((raw * s[0]) >> 10) + s[1]);
    be_pushint(vm, wide ? value : value >> 8);
    be_return(vm);
}

/** @brief Repeats the first @p unit bytes of @p out over @p total bytes. */
void repeat(std::uint8_t* out, std::size_t total, std::size_t unit) {
    for (std::size_t done = unit; done < total;) {
        const auto n = std::min(done, total - done);
        std::memcpy(out + done, out, n);
        done += n;
    }
}

/** @brief Fills the whole matrix or a clipped rectangle with a packed color. */
int Fill(bvm* vm) {
    const auto color = static_cast<std::uint32_t>(be_toint(vm, 2));
    const auto m = matrix(vm, 1, true);
    const auto r = be_top(vm) >= 6
                       ? clip(m, arg(vm, 5), arg(vm, 6), be_toint(vm, 3), be_toint(vm, 4))
                       : clip(m, m.width, m.height, 0, 0);
    if (!r.width || !r.height)
        be_return_nil(vm);
    if (!m.bpp) {
        for (int y = r.dy; y < r.dy + r.height; ++y)
            for (int x = r.dx; x < r.dx + r.width; ++x)
                m.put_bit(x, y, color != 0);
        be_return_nil(vm);
    }
    const auto bpp = static_cast<std::size_t>(m.bpp);
    // Full-width rows form one span; a serpentine row segment is contiguous either way round.
    const bool whole = r.width == m.width;
    for (int y = r.dy; y < r.dy + (whole ? 1 : r.height); ++y) {
        auto* out = std::min(m.pixel(r.dx, y), m.pixel(r.dx + r.width - 1, y));
        unpack(color, m.bpp, out);
        const auto rows = static_cast<std::size_t>(whole ? r.height : 1);
        repeat(out, bpp * static_cast<std::size_t>(r.width) * rows, bpp);
    }
    be_return_nil(vm);
}

/** @brief Moves every pixel toward black or toward a packed color, as WLED's color_fade().
 *
 *  Each channel keeps (256-amount)/256 of its distance to the target, rounded toward the target,
 *  so repeated fades reach it and 255 reaches it at once. Toward black this is WLED's
 *  color_fade(c, 255-amount). WLED's fadeToBlackBy(f) scales by 255-f, which is amount f+1 for
 *  f from 1 to 254; f 0 and 255 are amount 0 and 255.
 */
int Fade(bvm* vm) {
    const int amount = byte_arg(vm, 2);
    const auto color = be_top(vm) >= 3 ? static_cast<std::uint32_t>(be_toint(vm, 3)) : 0U;
    const auto m = matrix(vm, 1, true);
    std::uint8_t target[4]{};
    unpack(color, m.bpp, target);
    // A 1-bit matrix has no whole bytes per pixel and stays unchanged.
    const auto size = amount && m.bpp ? m.size() : 0;
    // One pass per channel; toward black all bytes are alike and one pass covers them.
    const auto step = static_cast<std::size_t>(color ? m.bpp : 1);
    const int keep = 256 - amount;
    for (std::size_t c = 0; c < step; ++c) {
        const int t = target[c];
        for (auto* p = m.data + c; p < m.data + size; p += step) {
            const int rest = (*p - t) * keep;
            // rest / 256 without a division instruction: rounds toward the target.
            *p = static_cast<std::uint8_t>(t + ((rest < 0 ? rest + 255 : rest) >> 8));
        }
    }
    be_return_nil(vm);
}

/** @brief Runs WLED's blur kernel along one channel of a row or column, in place.
 *
 *  The distance to the next pixel alternates between \p step and \p turn - \p step, as down a
 *  serpentine column. A result stays below 255, because keep + 2 * seep is at most 255.
 */
void blur_line(
    std::uint8_t* p, int count, std::size_t step, std::size_t turn, unsigned keep, unsigned seep) {
    unsigned sum = *p * keep >> 8, part = *p * seep >> 8;
    while (--count) {
        auto* next = p + step;
        step = turn - step;
        const unsigned v = *next, before = part;
        part = v * seep >> 8;
        *p = static_cast<std::uint8_t>(sum + part);
        sum = (v * keep >> 8) + before;
        p = next;
    }
    *p = static_cast<std::uint8_t>(sum);
}

/** @brief Blurs rows, then columns when there are several rows, as WLED's blur2D. */
int Blur(bvm* vm) {
    const auto amount = static_cast<unsigned>(byte_arg(vm, 2));
    const auto m = matrix(vm, 1, true);
    const unsigned keep = 255U - amount, seep = amount >> 1;
    const auto bpp = static_cast<std::size_t>(m.bpp), row = bpp * m.width;
    // The kernel is symmetric, so a serpentine row needs no reversal.
    for (int y = 0; amount && y < m.height; ++y)
        for (std::size_t c = 0; c < bpp; ++c)
            blur_line(m.data + y * row + c, m.width, bpp, 2 * bpp, keep, seep);
    for (std::size_t x = 0; amount && m.height > 1 && x < row; x += bpp)
        for (std::size_t c = 0; c < bpp; ++c)
            blur_line(m.data + x + c, m.height, m.serpentine ? 2 * (row - x) - bpp : row, 2 * row,
                keep, seep);
    be_return_nil(vm);
}

/** @brief Blends or adds a same-format matrix, clipped to the common top-left area. */
int Mix(bvm* vm) {
    const auto alpha = static_cast<unsigned>(byte_arg(vm, 3));
    const bool add = be_top(vm) >= 4 && be_tobool(vm, 4);
    const auto dest = matrix(vm, 1, true), src = matrix(vm, 2, false);
    // A source with fewer bytes per pixel would be read past its end.
    if (dest.bpp != src.bpp)
        be_raise(vm, "value_error", "unsupported pixmat bpp conversion");
    const int width = std::min(dest.width, src.width), height = std::min(dest.height, src.height);
    auto mix = [&](std::uint8_t* out, const std::uint8_t* in, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i)
            out[i] = add ? static_cast<std::uint8_t>(std::min(out[i] + div255(in[i] * alpha), 255U))
                         : blend(out[i], in[i], alpha);
    };
    const auto bpp = static_cast<std::size_t>(dest.bpp);
    if (dest.width == src.width && dest.serpentine == src.serpentine)
        mix(dest.data, src.data,
            bpp * static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    else
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                mix(dest.pixel(x, y), src.pixel(x, y), bpp);
    be_return_nil(vm);
}

/** @brief Copies each destination pixel from the source pixel that a 16-bit table entry names.
 *
 *  Destination pixel i, counted row by row in logical order, reads source pixel
 *  `table[2i] | table[2i+1] << 8`, also counted row by row; an entry past the source leaves
 *  the pixel unchanged. Shared storage gives mixed pixels.
 */
int Remap(bvm* vm) {
    const int bri = be_top(vm) >= 4 && !be_isnil(vm, 4) ? byte_arg(vm, 4) : 255;
    const auto dest = matrix(vm, 1, true), src = matrix(vm, 2, false);
    // A source with fewer bytes per pixel would be read past its end.
    if (!dest.bpp || dest.bpp != src.bpp)
        be_raise(vm, "value_error", "unsupported pixmat bpp conversion");
    const auto* table = bytes(vm, 3,
        static_cast<std::size_t>(dest.width) * static_cast<std::size_t>(dest.height) * 2U, false);
    const auto pixels = static_cast<std::size_t>(src.width) * static_cast<std::size_t>(src.height);
    for (int y = 0; y < dest.height; ++y)
        for (int x = 0; x < dest.width; ++x, table += 2) {
            const unsigned at = table[0] | static_cast<unsigned>(table[1]) << 8;
            if (at >= pixels)
                continue;
            const auto* in = src.pixel(static_cast<int>(at % static_cast<unsigned>(src.width)),
                static_cast<int>(at / static_cast<unsigned>(src.width)));
            auto* out = dest.pixel(x, y);
            for (int c = 0; c < dest.bpp; ++c)
                out[c] = scale(in[c], bri);
        }
    be_return_nil(vm);
}

const bnfuncinfo methods[] = {{"_buf", nullptr}, {".w", nullptr}, {".h", nullptr}, {"init", Init},
    {"deinit", Deinit}, {"width", Width}, {"height", Height}, {"get", Get}, {"set", Set},
    {"clear", Clear}, {"blit", Blit}, {"scroll", Scroll}, {"palette", PaletteFill},
    {"color", PaletteColor}, {"noise", Noise}, {"fill", Fill}, {"fade", Fade}, {"blur", Blur},
    {"mix", Mix}, {"remap", Remap}, {nullptr, nullptr}};
} // namespace

namespace newmota {

PixmatBuffer pixmat_buffer(bvm* vm, int index, bool write) {
    return matrix(vm, index, write);
}

void pixmat_draw_glyph(const PixmatBuffer& target, const std::uint8_t* bits, int width, int height,
    int stride, std::int64_t x, std::int64_t y, std::uint32_t color,
    const std::uint32_t* background) {
    const auto r = clip(target, width, height, static_cast<bint>(x), static_cast<bint>(y));
    std::uint8_t on[4]{}, off[4]{};
    unpack(color, target.bpp, on);
    if (background)
        unpack(*background, target.bpp, off);
    for (int row = 0; row < r.height; ++row) {
        const auto* line = bits + static_cast<std::size_t>(r.sy + row) * stride;
        for (int column = 0; column < r.width; ++column) {
            const int sx = r.sx + column;
            const bool set = line[sx / 8] & (0x80U >> (sx & 7));
            if (!set && !background)
                continue;
            const int px = r.dx + column, py = r.dy + row;
            if (target.bpp)
                std::memcpy(
                    target.pixel(px, py), set ? on : off, static_cast<std::size_t>(target.bpp));
            else
                target.put_bit(px, py, (set ? color : *background) != 0);
        }
    }
}

/** @brief Registers the global Berry pixel matrix class. */
bool install_pixmat_module(bvm* vm) {
    be_pushclass(vm, "pixmat", methods);
    be_setglobal(vm, "pixmat");
    be_pop(vm, 1);
    return true;
}
} // namespace newmota
