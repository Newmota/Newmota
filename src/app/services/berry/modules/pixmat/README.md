# Berry pixel matrices

The global `pixmat` class is available with Berry and `USE_BERRY_PIXMAT`. The build turns it on
with `USE_WS2812`, `USE_DISPLAY` (which `USE_LVGL` selects), `USE_DISPLAY_DRAW` or `USE_DISPLAY_FONTS`; setting `USE_BERRY_PIXMAT` explicitly
overrides that either way. The class works without the strip or display hardware.
It edits a retained framebuffer in native code. It does not transmit pixels or
claim hardware. Coordinates are zero based; serpentine matrices reverse odd rows
in storage while all drawing methods use logical coordinates.

```berry
frame = pixmat(16, 8, 3)
frame.clear()
# Eight rows of an MSB-first 5-pixel-wide A; unused low bits are ignored.
a = bytes("708888F888888800")
frame.blit(a, 5, 8, 2, 0, 0xFF8000)
```

Constructors:

- `pixmat(width,height,bpp[,serpentine])` allocates a zero-filled framebuffer.
- `pixmat(buffer,width,height,bpp[,serpentine])` wraps mutable Berry bytes without
  copying. The object retains the bytes; each operation resolves their current
  address and checks their length. Shrinking or closing the bytes makes operations
  fail until a sufficiently large valid buffer is restored.
- `pixmat(bitplane_bytes,bytes_per_line)` expands an MSB-first bitplane into a
  mutable grayscale matrix: width is `bytes_per_line*8`, height is the byte length
  divided by `bytes_per_line`, and pixels are 0 or 255.

Dimensions must be positive, `bpp` is bytes per pixel from 1 through 4 or 0 for one
bit per pixel, and `serpentine` is a boolean (default false). Allocations obey the
Berry VM bytes limit and available heap.

As in Tasmota, the public member `_buf` holds the Berry `bytes` behind the matrix: the
wrapped bytes, or the matrix's own bytes when it allocated them (Tasmota leaves `_buf` nil
then). It is the storage itself, not a copy, in physical order, so serpentine matrices show
reversed odd rows. `deinit()` sets it to nil.

Arguments are not type checked, as in Tasmota: scripts must pass integers where the methods
take numbers. Numbers are read as Berry integers without conversion, so a real such as `120.0`
gives a wrong value instead of an error. Brightness, saturation, value, tint channels, alpha,
fade and blur amounts, palette indices and `clear` bytes keep their low byte; `scroll` takes
the direction modulo 4. Only what keeps memory access in bounds raises an error: dimensions and
`bpp` at construction, a matrix whose `_buf` is not bytes of the required length, a read-only
destination, an unsupported `blit` conversion, `mix` or `remap` between different `bpp` or a `remap` of 1-bit matrices, a `remap` table that does not cover the destination, a `scroll`
source of another size, glyph geometry that does not fit, and a palette shorter than one entry. Formats are 1-bit (0), grayscale (1), packed
two-channel (2), RGB `0xRRGGBB` (3), and RGBW `0xWWRRGGBB` (4). Packed colors are stored
big-endian, so an RGBW pixel holds W R G B, the layout of an RGBW `led_strip` buffer, of
Tasmota's `Leds` and of WLED's 32-bit colors. An RGB color `0xRRGGBB` is the same color with
white 0 in an RGBW matrix.

The 1-bit format uses the layout of monochrome panels, so a 128x64 frame takes 1 KB and
a matrix can wrap `display.framebuffer()`. Each byte is a column of eight rows with the
top row in bit 0, and pages of `width` bytes follow each other. A nonzero color sets a
pixel and `get` returns 0 or 1. A serpentine flag is ignored. `clear(byte)` writes whole
storage bytes, so 255 sets every pixel.
Calling `init(...)` again replaces the storage and layout.

Methods:

| Method | Behavior |
| --- | --- |
| `width()`, `height()` | Returns the matrix size in pixels. |
| `get(x,y)` | Returns packed pixel integer; outside the matrix returns nil. Four-channel integers may be signed. |
| `set(x,y,color[,brightness])` | Writes a packed color; outside the matrix does nothing. |
| `set(x,y,h,s,v[,brightness])` | Writes HSV, with hue wrapped in degrees and saturation/value 0–255; white is zero for RGBW. One/two-channel matrices receive value in each channel. |
| `clear([byte])` | Fills every stored byte with 0–255, default 0. |
| `blit(source,dx,dy[,brightness[,tint[,transparent]]])` | Copies a matrix with clipping. Matching formats copy every pixel, including zero, unless `transparent` is true: then source pixels whose stored bytes are all zero leave the destination unchanged, which suits colour icons on a black background. A nil `brightness` or `tint` keeps the colours, so `blit(icon,x,y,nil,nil,true)` draws an icon unchanged. Grayscale or 1-bit to a different format skips zero pixels and expands nonzero luminance into every destination channel before tint/brightness, except that white stays zero in RGBW without a tint; a set 1-bit pixel counts as 255. Between 1-bit matrices, brightness 0 or tint 0 clears the copied pixels. Other conversions, including anything into 1-bit from another format, raise an error. |
| `blit(bits,width,height,dx,dy,color[,stride])` | Draws a packed MSB-first glyph with clipping; set bits write color and zero bits leave the destination unchanged. Default stride is `ceil(width/8)` bytes. Explicit stride must be at least this large. Only the bytes through the last used byte of the final row are required. No expanded glyph buffer is allocated. |
| `scroll(direction[,source])` | Moves by one pixel: 0 up, 1 left, 2 down, 3 right (direction modulo 4). Without source, or with anything but a matrix as source, wraps the outgoing edge, as in Tasmota. With a separate matrix, takes its opposite edge; dimensions and bpp must match. |
| `fill(color[,x,y,width,height])` | Writes a packed color into every pixel, or into a rectangle clipped to the matrix. A 1-bit matrix sets pixels for a nonzero color. |
| `palette(pal,start,step[,brightness])` | For RGB and RGBW. Pixel `i`, counted row by row in logical order, gets palette index `(start + i*step) & 0xFF`. |
| `palette(pal,index_bytes[,brightness])` | As above, with one index byte per pixel in the same order; the bytes must cover every pixel. |
| `fade(amount[,color])` | Moves every stored byte toward black, or toward the packed color, as WLED's `color_fade`: each keeps `(256-amount)/256` of its distance, rounded toward the target, so repeated fades reach it. 0 keeps the matrix, 255 reaches the target. WLED's `fadeToBlackBy(f)` is `fade(f+1)` for f 1–254; f 0 and 255 are `fade(f)`. |
| `blur(amount)` | WLED's blur: each pixel keeps `255-amount` and passes `amount/2` (in 256ths) to each neighbour, along rows and then, with more than one row, along columns. As in WLED, amounts above about 215 make alternating patterns. |
| `mix(source,alpha[,add])` | Blends a matrix of the same bpp into this one, `alpha` 0–255 being the source share, over the common top-left area. With `add` true it adds the source scaled by `alpha`, saturating at 255. Overlapping views follow the `blit` rule. |
| `remap(source,table[,brightness])` | Copies source pixels through a lookup table: destination pixel `i`, counted row by row in logical order, takes source pixel `table.get(2*i,2)` (16 bits, little-endian, as `bytes.set(2*i,j,2)` writes it), also counted row by row in logical order, scaled by brightness; nil keeps the colours. The table must cover every destination pixel; an entry past the last source pixel leaves its pixel unchanged. Both matrices need the same byte format (1 to 4 bytes per pixel). Source and destination sharing storage give mixed pixels. Suits layouts that no blit expresses, such as mirrored, transposed or radial LED mappings. |
| `deinit()` | Sets `_buf` to nil. Repeated calls are harmless; drawing raises an error until reinitialized. |

`fade`, `blur` and `mix` work on every stored byte of matrices with 1 to 4 bytes per pixel and
leave a 1-bit matrix unchanged.

Palettes use the format of Tasmota's `rich_palette` and WLED's gradient palettes: 4-byte
entries of position, red, green and blue; trailing bytes short of an entry are ignored, and
positions only reach 255. A single entry gives that colour everywhere. Positions run from 0 to 255;
when the first position is not zero, each position byte is instead the length of its segment
in ticks, scaled to 0–255, as in Tasmota. Colors between two entries are interpolated linearly
with Tasmota's rounding; indices are not wrapped between the last and first entry. A nil
palette selects the HSV wheel (index 0 red, 85 green, 170 blue) at full saturation. Brightness
scales the result. RGBW matrices receive the color with white 0, as `set` with HSV does.
`pixmat.color(pal,index[,brightness])` returns the same color as a packed `0xRRGGBB`, which
an RGBW matrix also takes as that color with white 0.

`pixmat.noise(x[,y[,z[,wide]]])` is WLED's fixed-point Perlin noise (util.cpp by dedehai): the
number of coordinates up to the first nil selects 1D, 2D or 3D. Without `wide` it is `perlin8`:
coordinates keep their low 16 bits, each lattice unit is 256 steps, the lattice wraps at 256
units and the result is 0–255. With `wide` true it is `perlin16`: 32-bit coordinates, 65536 steps
per unit, no wrap, a 16-bit result. Results equal WLED's for the same arguments. The code is
adapted from WLED, Copyright (c) 2016-present Christian Schwinne and individual WLED contributors,
licensed under the EUPL v. 1.2 or later, and is distributed here under the GPL v3 by that
license's compatibility clause (Article 5).

```berry
fire = bytes("00000000" "40800000" "80FF4000" "C0FFC000" "FFFFFFFF")
frame.palette(fire, offset, 4)   # a moving gradient, offset advanced by the caller
frame.blur(64)
frame.fade(32)
```

Brightness and tint multiply each channel on a 0–255 scale; 255 preserves the
channel exactly. Matrix self-blits preserve the source pixels across overlapping
moves. Overlapping wrapped views with different dimensions, format, storage start or
serpentine layout stay in bounds but give mixed pixels, as do glyph bytes that overlap
the destination. Read-only bytes cannot be wrapped as mutable framebuffers. Native drawing loops allocate no temporary frame or
per-pixel Berry objects.
