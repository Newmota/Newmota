# WS2812 RGB and RGBW strips

Optional `USE_WS2812` builds select a portable strip owner and native waveform
adapter. It is on by default in Standard and Extended builds where the platform has an adapter
(not Beken, and on Bouffalo only BL602), and off in Compact. Enable it in a personal
environment, for example:

```yaml
name: strip-pico
inherit: pico2-w
features:
  USE_WS2812: true
```

Build with `make build ENV=strip-pico`. Assign the `WS2812` GPIO function to
an eligible output pad to create the configured Light. It shares power, color,
brightness, gamma, fade, palette, wakeup, MQTT, browser, and Berry `light.get()` /
`light.set()` state with the Light service. A configured strip takes precedence
over PWM Light; configured PWM outputs then remain available to raw PWM commands.
SetOption37 bit 128 selects separate RGB/white endpoints for RGBW after restart.
SetOption68 selects independent component endpoints after restart and takes
precedence over split grouping. Endpoint power gates steady, Scheme 14 and
animated strip output; switching an endpoint off clears its channels in the Scheme 14 pixels.
RGB strips have no physical color-temperature channels.

The configured Light accepts `Pixels 1..512[,reverse,height,alternate]`,
`PixelType`, `Led<n>`, `Rotation`, `Width` / `Width1..4`, and `StepPixels`.
As in Tasmota, height and alternate are saved and reported as layout hints for scripts such as
WLED; the Light itself drives a plain strip.
`PixelType` selects GRB (0/default or 1), RGB (2), RBG (3), BRG (4), BGR (5), or
GBR (6); add 8 for RGBW and 16 for white first. Changing RGB/RGBW channel count
requires restart. Buffers follow the configured pixel count and channel count, on ESP-IDF RMT
6 bytes per pixel, 8 for RGBW, as its encoder reads the wire bytes directly, plus the Light's
4-byte frame per pixel. Raising `Pixels` above the highest count since the start
restarts the strip and reallocates, and the command fails without changing anything if the memory
is not there. Other changes keep the buffers, including during animation. `Led<n>` uses one-based pixel indices and accepts
successive blank-separated colors; as in Tasmota, the end of the strip or the first color that
does not parse ends the list, and the reply is the indexed pixel. `Pixels` count changes clear
the strip; as in Tasmota, power stays as it was. Tasmota clears on every `Pixels` command. Pixel buffers and effect samples are not persisted.

A power limiter, WLED's automatic brightness limiter, covers every strip: the Light, Berry
`led_strip` and extensions. `PixelsLimit <mA>` sets the supply budget (default 850, `0` turns
it off; as in WLED, a nonzero value below 250 becomes 250) and `PixelCurrent <mA>` the current of
one LED at full white (1–100, default 55 for WS2812B). Both are saved with the Light settings, need
no configured Light, and reply like the other scalar commands (`{"PixelsLimit":850}`). As WLED's
global limit, each frame's current is estimated as the sum of its channel bytes times
`PixelCurrent / (channels * 255)` plus 1 mA standby per LED; the controller's own 120 mA (WLED's
`MA_FOR_ESP` for ESP32, one value for every platform) comes off the limit, and the rest is shared
by all strips from the newest estimate of each. Over budget, the frame is scaled by
`budget * 255 / estimate + 1` while it is encoded into the wire buffer; the work buffer, which
Berry reads back, is never changed. Each new frame then sends the other strips' last frames again
at the new scale, rescaled on the wire bytes alone, so a buffer a script is still drawing is never
sent; only new frames estimate current and trigger these resends, so they settle at once.
`PixelsLimit` and `PixelCurrent` changes resend every strip the same way. In a reduced boot after a boot loop every strip stays dark: frames are
sent black, because a strip that draws the supply down restarts the device early in every boot.

Schemes 0–4 retain the common Light behavior. Strip schemes are clock (5),
incandescent (6), RGB (7), Christmas (8), Hanukkah (9), Kwanzaa (10), rainbow (11),
fire (12), stairs (13), and clear/manual (14). Width, Fade, Speed and StepPixels
control the pattern. The clock uses Color3–Color6 for seconds, minutes, hours,
and markers, and SetOption16 for direction; it stays black until time is valid.
SetOption17 selects decimal color responses. Clear/manual clears on entry and then
leaves the strip to `Led<n>`. As in Tasmota, `Led<n>` writes pixels at their strip position
(`Pixels` reverse applies) and sends them at once, in any scheme and
also with the Light off. Dimmer, gamma (`LedTable`) and Fade do not apply, and power, scheme and
Dimmer stay as they are; nothing is saved. The Light's next frame overwrites the pixels: in
animated schemes their next step, in schemes 0–4 the next Light change. In Scheme 14 switching
the Light off (also by `Dimmer 0`) clears them, and so does any Light change while it is off, so
the strip stays dark after power on until new pixels arrive. Dimmer still switches power as in
Tasmota: `Scheme 14` and a nonzero `Dimmer` switch the Light on, even with a dark strip.
`Led<n>` reads the pixel currently sent, in any scheme. Network schemes and
L1MusicSync are deferred.

With Berry, `USE_BERRY_LED_STRIP` adds the global class
`led_strip([pin, count, order, reverse])`. It needs `USE_BERRY_PIXMAT` and is on wherever
`USE_WS2812` and `pixmat` are built. Pins are physical GPIO numbers, counts
are 1–512, order defaults to `"GRB"`, and reverse defaults to `false`; `nil` counts as
omitted. Accepted orders are `"RGB"`, `"GRB"`, `"RBG"`, `"GBR"`, `"BRG"`, and `"BGR"`.
Append `W` to a color order for RGBW, or prepend it for white-first wire order
(for example `"GRBW"` or `"WGRB"`). A strip on a pin of its own needs pin and count; without a
pin, or on the configured `WS2812` pin, it is the Light's strip (see below). The methods are
`buffer()`, `show()`, `busy()`, and, as in Tasmota's `Leds`, `pixel_count()` and
`pixel_size()` (3, or 4 for RGBW).

As in Tasmota, the pixels live in a work buffer of 3 bytes per pixel, R G B, or 4 bytes
W R G B on RGBW strips, in logical order. `show()` applies the wire order and reverse.
`buffer()` maps that buffer into a `bytes` object without copying, the kind a `pixmat`
keeps in `_buf`, and a `pixmat` draws into it:

```berry
strip = led_strip(4, 64)
m = pixmat(strip.buffer(), 8, 8, 3, true)  # 8x8, serpentine; bpp 4 for RGBW strips
m.clear()
m.set(2, 3, 0x00FF00)                       # x, y, 0xRRGGBB
strip.show()
```

A `pixmat` with bpp 4 packs colors as `0xWWRRGGBB`, matching the RGBW strip buffer.
`show()` starts native transmission and returns immediately. `busy()` includes the final
bit and reset interval. The buffer may be changed at any time, because a frame is sent from a
separate wire buffer. While busy, another `show()` raises an error; retry after a timer or a
later application iteration. Standalone strips have no queued frame or implicit refresh.
Initial pixels are black; construction does not transmit.

As in Tasmota, a strip is never freed. Calling `led_strip` again on a pin Berry already drives
returns the same strip with the new count, order and reverse, so a script or extension can run
again; the strip grows its buffers when the new count or RGBW layout needs more room. Each strip
keeps a single `bytes` object, and `buffer()` always returns it. When the buffer moves or the
count changes, that object is pointed at the new buffer and length, so every `pixmat` wrapping
it follows with no stale window. Uncertain hardware failures raise a hardware error from
`busy()`, `show()` and a new `led_strip` on that pin, and retain buffers, peripheral
ownership, and pad reservations until restart.

An available, unassigned pad can be opened directly. `led_strip()` without a pin, or on the
configured `WS2812` pad, borrows the Light's strip as Tasmota's `Leds()` does with no GPIO or
the WS2812 GPIO: the strip keeps the Light's `Pixels` count, reverse and `PixelType` order and
RGBW layout, and the script's count, order and reverse are ignored, so `led_strip(nil, 0)`
borrows it as `Leds(0)` does. `pixel_count()` and
`pixel_size()` read them and follow `Pixels`. Without a configured Light strip, `led_strip` needs a pin
and a count. Its buffer is the Light's own work buffer: `show()` sends what the script drew, and the Light overwrites it with
its next frame. `Pixels` changes the length of the mapped `bytes`, and raising it above the
highest count since the start moves the buffer, as in Tasmota, where the `Pixels` command also
reallocates it; the `bytes` follows both. Light frames coalesce while hardware is busy: the
latest complete frame is sent after the current transfer drains. Every unrelated configured
pad, inactive/invalid binding, console pad, and active script GPIO or serial pad remains
reserved. Only one strip may own a physical pad. The portable owner has four strip slots;
native resource availability may impose a smaller limit.

| Platform | Native waveform and GPIO routes |
| --- | --- |
| ESP-IDF | RMT on chips that expose RMT; DMA SPI2 on chips such as ESP32-C2 with no RMT. One strip; any available output pad. An occupied peripheral is rejected. |
| Pico SDK | Claimed PIO state machine, program storage, and DMA channel; available output GPIOs below 32. Multiple strips require available PIO/DMA resources. |
| BL602 | Continuous SPI0 with DMA channel 0; unswapped MOSI GPIO0/4/8/12/16/20, subject to board exposure and reservations. One strip. |
| AmebaD | SSI/GDMA on SPI0 MOSI PA16/PB18 (GPIO16/50) or SPI1 MOSI PA12/PB4 (GPIO12/36), subject to board exposure. One strip per SSI controller. Only MOSI is muxed. |
| Beken | `USE_WS2812` is rejected by feature resolution pending a verified continuous waveform. The pinned BDK DMA drain calculation includes an inter-word interval that could exceed the selected WS2812B-V6 LOW limit; no board waveform measurement confirms otherwise. CB2S also lacks the exposed GPIO16 MOSI route. |

Waveforms target WS2812B-V6: 4-bit `1000`/`1100` symbols at approximately
3.2 MHz, with an adapter rate between 3.0 and 3.25 MHz where an integer native
divider is used. Leading and trailing zero bytes provide at least 300 µs LOW
reset. SPI adapters must keep the pixel frame continuous; BL602 explicitly
enables continuous master mode and clears the SDK's interframe delay. PIO emits
the same symbol timing; RMT encodes the same timing from the plain wire bytes, with
one reset symbol of the same LOW length at each end. Buffers are bounded and retained until hardware
drains; no waveform uses application bit-banging.

Native compilation establishes SDK compatibility. Actual pulse timing,
DMA behavior under network load, electrical operation, and the selected strip
revision still require board qualification. The configured Light supports RGB and
RGBW wire formats. The standalone Berry constructor also accepts RGBW color
orders.
