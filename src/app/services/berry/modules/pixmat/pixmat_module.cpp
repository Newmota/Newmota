/*
  pixmat_module.cpp - Berry pixel matrix and framebuffer class

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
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

/** @brief Reads an integer argument or raises a Berry type error. */
bint integer(bvm* vm, int at) {
    if (!be_isint(vm, at))
        be_raise(vm, "type_error", "pixmat expects integer arguments");
    return be_toint(vm, at);
}

/** @brief Reads and bounds an integer argument. */
int bounded(bvm* vm, int at, int low, int high) {
    const auto value = integer(vm, at);
    if (value < low || value > high)
        be_raise(vm, "value_error", "pixmat argument out of range");
    return static_cast<int>(value);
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

/** @brief Confirms that a Berry value is an instance of the pixmat class. */
void class_check(bvm* vm, int at) {
    if (!be_isinstance(vm, at))
        be_raise(vm, "type_error", "expected pixmat instance");
    be_getglobal(vm, "pixmat");
    const bool valid = be_isderived(vm, at);
    be_pop(vm, 1);
    if (!valid)
        be_raise(vm, "type_error", "expected pixmat instance");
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
 *  Other matrix arguments are checked by class first. A receiver is checked by class only when its
 *  layout fields are not both integers, which the hot path skips. Both resolve the buffer every
 *  call, because the retained bytes may be resized, closed or re-pointed between calls.
 */
Matrix matrix(bvm* vm, int at, bool write, bool receiver = false) {
    at = be_absindex(vm, at);
    if (!receiver || !be_isinstance(vm, at))
        class_check(vm, at);
    be_getmember(vm, at, ".w");
    be_getmember(vm, at, ".h");
    /* Missing fields name a foreign receiver, nil ones a matrix whose init did not complete. */
    if (receiver && !(be_isint(vm, -2) && be_isint(vm, -1)))
        class_check(vm, at);
    const int limit = std::numeric_limits<int>::max();
    const int w = bounded(vm, -2, -limit, limit);
    const int h = bounded(vm, -1, 0, limit);
    be_pop(vm, 2);
    const bool beside_width = w >= 0;
    const int format = (beside_width ? w : h) & ((1 << kFormatBits) - 1);
    Matrix m;
    m.width = beside_width ? w >> kFormatBits : -w;
    m.height = beside_width ? h : h >> kFormatBits;
    m.bpp = format >> 1;
    m.serpentine = (format & 1) != 0;
    const auto need = dimensions(vm, m.width, m.height, m.bpp);
    be_getmember(vm, at, ".buf");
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

/** @brief Initializes owned, wrapped, or bitplane-backed matrix storage. */
int Init(bvm* vm) {
    const int argc = be_top(vm);
    be_getmember(vm, 1, ".buf");
    const bool initialized = !be_isnil(vm, -1);
    be_pop(vm, 1);
    if (initialized)
        be_raise(vm, "runtime_error", "deinit pixmat before reinitializing");
    const bool external = argc >= 2 && be_isbytes(vm, 2);
    const bool bitplane = external && argc == 3;
    int w{}, h{}, bpp{}, serp{};
    std::size_t length{};
    const std::uint8_t* bits{};
    int stride{};
    if (bitplane) {
        stride = bounded(vm, 3, 1, std::numeric_limits<int>::max() / 8);
        bits = static_cast<const std::uint8_t*>(be_tobytes(vm, 2, &length));
        if (!length || length % static_cast<unsigned>(stride) ||
            length / static_cast<unsigned>(stride) >
                static_cast<unsigned>(std::numeric_limits<int>::max()))
            be_raise(vm, "value_error", "invalid bitplane dimensions");
        w = stride * 8;
        h = static_cast<int>(length / static_cast<unsigned>(stride));
        bpp = 1;
    } else {
        const int first = external ? 3 : 2;
        if (argc != first + 2 && argc != first + 3)
            be_raise(vm, "type_error", "pixmat([bytes,]width,height,bpp[,serpentine])");
        w = bounded(vm, first, 1, std::numeric_limits<int>::max());
        h = bounded(vm, first + 1, 1, std::numeric_limits<int>::max());
        bpp = bounded(vm, first + 2, 0, 4);
        if (argc == first + 3) {
            if (!be_isbool(vm, argc))
                be_raise(vm, "type_error", "serpentine expects bool");
            serp = be_tobool(vm, argc) ? 1 : 0;
            if (serp && !bpp)
                be_raise(vm, "value_error", "1-bit pixmat cannot be serpentine");
        }
    }
    const auto need = dimensions(vm, w, h, bpp);
    if (external && !bitplane) {
        (void)bytes(vm, 2, need, true);
        be_pushvalue(vm, 2);
    } else {
        be_pushbytes(vm, nullptr, need);
        auto* data = const_cast<std::uint8_t*>(bytes(vm, -1, need, true));
        if (bitplane) {
            /* Re-resolve source storage because allocation may invoke the collector. */
            bits = static_cast<const std::uint8_t*>(be_tobytes(vm, 2, &length));
            for (std::size_t i = 0; i < need; ++i)
                data[i] = (bits[i / 8] & (0x80U >> (i & 7U))) ? 255 : 0;
        }
    }
    be_setmember(vm, 1, ".buf");
    be_pop(vm, 1);
    store_layout(vm, w, h, bpp, serp);
    be_return_nil(vm);
}

/** @brief Releases the instance's reference to its framebuffer. */
int Deinit(bvm* vm) {
    be_pushnil(vm);
    be_setmember(vm, 1, ".buf");
    be_pop(vm, 1);
    be_return_nil(vm);
}

/** @brief Returns the retained Berry bytes object without copying it. */
int Buffer(bvm* vm) {
    if (be_top(vm) != 1)
        be_raise(vm, "type_error", "buffer()");
    be_getmember(vm, 1, ".buf");
    be_return(vm);
}

/** @brief Returns the logical matrix width. */
int Width(bvm* vm) {
    be_pushint(vm, matrix(vm, 1, false, true).width);
    be_return(vm);
}

/** @brief Returns the logical matrix height. */
int Height(bvm* vm) {
    be_pushint(vm, matrix(vm, 1, false, true).height);
    be_return(vm);
}

/** @brief Reads a packed pixel, returning nil outside the matrix bounds. */
int Get(bvm* vm) {
    if (be_top(vm) != 3)
        be_raise(vm, "type_error", "get(x,y)");
    const auto x = integer(vm, 2), y = integer(vm, 3);
    const auto m = matrix(vm, 1, false, true);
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
    if (argc < 4 || argc > 7)
        be_raise(vm, "type_error", "set(x,y,color[,brightness]) or set(x,y,h,s,v[,brightness])");
    const auto x = integer(vm, 2), y = integer(vm, 3);
    const auto m = matrix(vm, 1, true, true);
    std::uint8_t p[4]{};
    const int bri = argc == 5 || argc == 7 ? bounded(vm, argc, 0, 255) : 255;
    if (!m.bpp) {
        bool on{};
        if (argc <= 5) {
            on = integer(vm, 4) != 0 && bri != 0;
        } else {
            (void)integer(vm, 4);
            (void)bounded(vm, 5, 0, 255);
            on = scale(static_cast<std::uint8_t>(bounded(vm, 6, 0, 255)), bri) != 0;
        }
        if (inside(m, x, y))
            m.put_bit(static_cast<int>(x), static_cast<int>(y), on);
        be_return_nil(vm);
    }
    if (argc <= 5)
        unpack(static_cast<std::uint32_t>(integer(vm, 4)), m.bpp, p);
    else {
        auto hue = integer(vm, 4) % 360;
        if (hue < 0)
            hue += 360;
        const int sat = bounded(vm, 5, 0, 255), val = bounded(vm, 6, 0, 255);
        const auto v = static_cast<std::uint8_t>(val);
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
    if (be_top(vm) > 2)
        be_raise(vm, "type_error", "clear([byte])");
    const int value = be_top(vm) == 2 ? bounded(vm, 2, 0, 255) : 0;
    const auto m = matrix(vm, 1, true, true);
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
    if (dx >= dest.width || dy >= dest.height || dx <= -static_cast<bint>(sw) ||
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
    const bool glyph = argc >= 2 && be_isbytes(vm, 2);
    if (glyph) {
        if (argc != 7 && argc != 8)
            be_raise(vm, "type_error", "blit(bytes,width,height,dx,dy,color[,stride])");
        const int w = bounded(vm, 3, 1, std::numeric_limits<int>::max());
        const int h = bounded(vm, 4, 1, std::numeric_limits<int>::max());
        const auto dx = integer(vm, 5), dy = integer(vm, 6);
        const auto color = static_cast<std::uint32_t>(integer(vm, 7));
        const int rowbytes = w / 8 + (w % 8 != 0 ? 1 : 0);
        const int stride =
            argc == 8 ? bounded(vm, 8, rowbytes, std::numeric_limits<int>::max()) : rowbytes;
        const auto required = static_cast<std::uint64_t>(h - 1) * static_cast<unsigned>(stride) +
                              static_cast<unsigned>(rowbytes);
        if (required > std::numeric_limits<std::size_t>::max())
            be_raise(vm, "value_error", "glyph size overflow");
        const auto m = matrix(vm, 1, true, true);
        const auto* bits = bytes(vm, 2, static_cast<std::size_t>(required), false);
        const auto a = reinterpret_cast<std::uintptr_t>(m.data),
                   b = reinterpret_cast<std::uintptr_t>(bits);
        if (a <= b ? b - a < m.size() : a - b < required)
            be_raise(vm, "value_error", "glyph and destination buffers overlap");
        newmota::pixmat_draw_glyph(m, bits, w, h, stride, dx, dy, color, nullptr);
        be_return_nil(vm);
    }
    if (argc < 4 || argc > 7 || (argc == 7 && !be_isbool(vm, 7)))
        be_raise(vm, "type_error", "blit(pixmat,dx,dy[,brightness[,tint[,transparent]]])");
    const auto dx = integer(vm, 3), dy = integer(vm, 4);
    // A nil brightness or tint keeps the colors, as in Tasmota.
    const int bri = argc >= 5 && !be_isnil(vm, 5) ? bounded(vm, 5, 0, 255) : 255;
    const bool tinted = argc >= 6 && !be_isnil(vm, 6);
    const bool transparent = argc == 7 && be_tobool(vm, 7);
    const auto color = tinted ? static_cast<std::uint32_t>(integer(vm, 6)) : 0U;
    const auto dest = matrix(vm, 1, true, true), src = matrix(vm, 2, false);
    if (dest.bpp != src.bpp && (src.bpp > 1 || !dest.bpp))
        be_raise(vm, "value_error", "unsupported pixmat bpp conversion");
    const bool alias = overlap(dest, src);
    if (alias && (dest.data != src.data || dest.width != src.width || dest.height != src.height ||
                     dest.bpp != src.bpp || dest.serpentine != src.serpentine))
        be_raise(vm, "value_error", "overlapping pixmat views require identical layouts");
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
    const int argc = be_top(vm);
    if (argc < 2 || argc > 3)
        be_raise(vm, "type_error", "scroll(direction[,source])");
    const int dir = bounded(vm, 2, 0, 3);
    const auto d = matrix(vm, 1, true, true);
    const auto s = argc == 3 && !be_isnil(vm, 3) ? matrix(vm, 3, false) : d;
    if (d.width != s.width || d.height != s.height || d.bpp != s.bpp)
        be_raise(vm, "value_error", "scroll source dimensions and bpp must match");
    const bool alias = overlap(d, s);
    if (alias && (d.data != s.data || d.serpentine != s.serpentine))
        be_raise(vm, "value_error", "overlapping scroll views require identical layouts");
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

/** @brief Raises unless the matrix stores whole bytes per pixel. */
void byte_format(bvm* vm, const Matrix& m) {
    if (!m.bpp)
        be_raise(vm, "value_error", "operation needs a pixmat with bpp 1..4");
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

/** @brief Reads a palette argument: nil or bytes holding whole 4-byte entries. */
Palette palette_arg(bvm* vm, int at) {
    Palette pal;
    if (be_isnil(vm, at))
        return pal;
    std::size_t size{};
    pal.data = bytes(vm, at, 0, false, &size);
    // 256 entries cover every position and keep tick sums within rescale()'s 32-bit products.
    if (!size || size % 4 || size > 256 * 4)
        be_raise(vm, "value_error", "palette needs 1..256 4-byte (position,R,G,B) entries");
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
    if (indexed ? argc > 4 : argc != 4 && argc != 5)
        be_raise(vm, "type_error",
            "palette(pal,start,step[,brightness]) or "
            "palette(pal,index_bytes[,brightness])");
    const int bri_at = indexed ? 4 : 5;
    const auto bri = static_cast<unsigned>(argc == bri_at ? bounded(vm, bri_at, 0, 255) : 255);
    auto index = indexed ? 0U : static_cast<unsigned>(integer(vm, 3));
    const auto step = indexed ? 0U : static_cast<unsigned>(integer(vm, 4));
    const auto m = matrix(vm, 1, true, true);
    if (m.bpp < 3)
        be_raise(vm, "value_error", "palette needs a pixmat with bpp 3 or 4");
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
    if (argc != 2 && argc != 3)
        be_raise(vm, "type_error", "color(pal,index[,brightness])");
    const auto pal = palette_arg(vm, base);
    std::uint8_t rgb[3];
    palette_rgb(pal, static_cast<unsigned>(bounded(vm, base + 1, 0, 255)),
        static_cast<unsigned>(argc == 3 ? bounded(vm, base + 2, 0, 255) : 255), rgb);
    be_pushint(vm, static_cast<bint>(rgb[0] << 16 | rgb[1] << 8 | rgb[2]));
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
    const int argc = be_top(vm);
    if (argc != 2 && argc != 6)
        be_raise(vm, "type_error", "fill(color[,x,y,width,height])");
    const auto color = static_cast<std::uint32_t>(integer(vm, 2));
    const auto m = matrix(vm, 1, true, true);
    const auto r = argc == 6 ? clip(m, bounded(vm, 5, 0, std::numeric_limits<int>::max()),
                                   bounded(vm, 6, 0, std::numeric_limits<int>::max()),
                                   integer(vm, 3), integer(vm, 4))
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
    const int argc = be_top(vm);
    if (argc != 2 && argc != 3)
        be_raise(vm, "type_error", "fade(amount[,color])");
    const auto amount = static_cast<unsigned>(bounded(vm, 2, 0, 255));
    const auto color = argc == 3 ? static_cast<std::uint32_t>(integer(vm, 3)) : 0U;
    const auto m = matrix(vm, 1, true, true);
    byte_format(vm, m);
    std::uint8_t target[4]{};
    unpack(color, m.bpp, target);
    const auto bpp = static_cast<std::size_t>(m.bpp), size = m.size();
    const unsigned keep = 256U - amount;
    for (std::size_t i = 0; amount && i < size; i += bpp)
        for (std::size_t c = 0; c < bpp; ++c) {
            const unsigned v = m.data[i + c], t = target[c];
            m.data[i + c] = static_cast<std::uint8_t>(
                v > t ? t + ((v - t) * keep >> 8) : t - ((t - v) * keep >> 8));
        }
    be_return_nil(vm);
}

/** @brief Runs WLED's blur kernel along one row or column, in place. */
template <typename At> void blur_line(int count, int bpp, unsigned keep, unsigned seep, At at) {
    unsigned carry[4]{};
    std::uint8_t* previous{};
    for (int n = 0; n < count; ++n) {
        auto* p = at(n);
        for (int c = 0; c < bpp; ++c) {
            const unsigned part = p[c] * seep >> 8;
            const unsigned cur = (p[c] * keep >> 8) + carry[c];
            if (previous)
                previous[c] = static_cast<std::uint8_t>(std::min(previous[c] + part, 255U));
            p[c] = static_cast<std::uint8_t>(std::min(cur, 255U));
            carry[c] = part;
        }
        previous = p;
    }
}

/** @brief Blurs rows, then columns when there are several rows, as WLED's blur2D. */
int Blur(bvm* vm) {
    if (be_top(vm) != 2)
        be_raise(vm, "type_error", "blur(amount)");
    const auto amount = static_cast<unsigned>(bounded(vm, 2, 0, 255));
    const auto m = matrix(vm, 1, true, true);
    byte_format(vm, m);
    const unsigned keep = 255U - amount, seep = amount >> 1;
    for (int y = 0; amount && y < m.height; ++y)
        blur_line(m.width, m.bpp, keep, seep, [&](int x) { return m.pixel(x, y); });
    for (int x = 0; amount && m.height > 1 && x < m.width; ++x)
        blur_line(m.height, m.bpp, keep, seep, [&](int y) { return m.pixel(x, y); });
    be_return_nil(vm);
}

/** @brief Blends or adds a same-format matrix, clipped to the common top-left area. */
int Mix(bvm* vm) {
    const int argc = be_top(vm);
    if ((argc != 3 && argc != 4) || (argc == 4 && !be_isbool(vm, 4)))
        be_raise(vm, "type_error", "mix(pixmat,alpha[,add])");
    const auto alpha = static_cast<unsigned>(bounded(vm, 3, 0, 255));
    const bool add = argc == 4 && be_tobool(vm, 4);
    const auto dest = matrix(vm, 1, true, true), src = matrix(vm, 2, false);
    byte_format(vm, dest);
    if (dest.bpp != src.bpp)
        be_raise(vm, "value_error", "unsupported pixmat bpp conversion");
    if (overlap(dest, src) && (dest.data != src.data || dest.width != src.width ||
                                  dest.height != src.height || dest.serpentine != src.serpentine))
        be_raise(vm, "value_error", "overlapping pixmat views require identical layouts");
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

const bnfuncinfo methods[] = {{".buf", nullptr}, {".w", nullptr}, {".h", nullptr}, {"init", Init},
    {"deinit", Deinit}, {"width", Width}, {"height", Height}, {"get", Get}, {"set", Set},
    {"clear", Clear}, {"blit", Blit}, {"scroll", Scroll}, {"buffer", Buffer},
    {"palette", PaletteFill}, {"color", PaletteColor}, {"fill", Fill}, {"fade", Fade},
    {"blur", Blur}, {"mix", Mix}, {nullptr, nullptr}};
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
