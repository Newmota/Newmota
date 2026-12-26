# Berry SPI

`USE_BERRY_SPI` provides Tasmota's `spi` module for devices on the chip's SPI controllers. It is on
in Standard and Extended builds and off in Compact. The Beken BDK chips (BK7231N, BK7238, BK7252)
do not have it. Nothing has run on hardware yet.

```berry
import spi
var chip = spi.device(5, 1000000, 0)          # CS on GPIO5, 1 MHz, mode 0
chip.write(bytes("0F00"))                     # sends, drops the reply
var id = chip.read(bytes("9F"), 3)            # sends 9F, returns the next 3 bytes
var reply = chip.transfer(bytes("80FF"))      # returns as many bytes as it sent
chip.close()
```

| Call | Result |
| --- | --- |
| `spi.device(cs [, hz [, mode]])` | Opens a device on bus 1 with 1 MHz and mode 0 |
| `spi.device(map)` | The same with the names `bus`, `cs`, `hz`, `mode`, `lsb_first`, `ready_pin`, `ready_level` and `ready_timeout_us` |
| `transfer(tx)` | Sends `tx` and returns a reply of the same length |
| `transfer(tx, rx)` | Fills the existing `rx` of the same length and returns it. `rx` may be `tx` |
| `write(data [, more])` | Sends one or two buffers under one chip select and returns `nil` |
| `read(command, count)` | Sends `command`, then clocks `count` zero bytes and returns what came back during them |
| `close()` | Leaves the bus. CS stays high. Calling it again does nothing |

`read`, `write`, the second argument of `transfer` and bus 2 are Newmota's additions. A transfer keeps
CS low from its first to its last byte, waits for its end and has no length limit but the memory for
the `bytes`. Newmota allocates nothing per transfer except the reply of `read` and `transfer(tx)`.

## Pins

- Give the wires `SPI CLK`, `SPI MOSI` and `SPI MISO` in the template; the index is `bus`. MISO is
  optional. MOSI is optional on ESP only. Without MISO a reply has no meaning, but there is no error.
- CS is an `Output Hi` pin or a pin without a function. Only `Output Hi` keeps the device deselected
  from power-on; an unassigned CS needs a pull-up. A pin that a script set up through `gpio` passes to
  the device. Two open devices cannot share a CS.
- Displays, SD cards, Ethernet and Berry share a bus when their pins are the same. Each device has
  its own rate and mode, and the clock takes the idle level of the mode before CS goes low. A panel
  without CS cannot share its wires.
- Open devices in `autoexec.be`, not in `preinit.be`, which runs before SD card and display.
- A template with the ADE7953 of a Shelly Pro on SPI refuses `spi.device`, because that driver uses
  the same pins without the controller.

## Options

`hz` is an upper limit; the chip takes the next rate below it. A value below its slowest rate raises
`value_error`: 153 Hz on ESP32 and ESP32-S2, 39,063 Hz on ESP32-C2, 46,875 Hz on ESP32-H2 and
78,125 Hz on the other ESP chips. On the classic ESP32, replies above about 26 MHz are unreliable
unless the pins are the controller's own.

`ready_pin` makes each transfer wait, with CS low, until the pin has `ready_level` (0 by default), at
most `ready_timeout_us` (2000). It is an `Input` pin or MISO, for chips that signal on it. MISO is not
possible on BK7258 and untested on AmebaD. The wait blocks the other devices of the bus. The clock behind the
timeout has steps of about 31 us on AmebaD and BK7258.

## Limits

- ESP chips take six devices per controller. When the SDK refuses one more, that bus stays reserved until a restart.
- An open device on ESP holds a 256-byte DMA buffer. A script that does not import `spi` costs no heap.

## Errors

| Exception | Reason |
| --- | --- |
| `type_error` | Wrong argument or option type |
| `value_error` | An option outside its range, `hz` below the slowest rate, `rx` read-only or of another length |
| `configuration_error` | No SPI pins for the bus, pins the chip cannot use, bus in use with other pins, CS or `ready_pin` not usable |
| `memory_error` | No memory for the device or the reply |
| `timeout_error` | `ready_pin` did not reach its level |
| `io_error` | The SDK reported an error, or the device is closed |

Drivers: [`max31855.be`, `max31865.be`, `mfrc522.be`, `mcp41u83_spi.be`, `sx127x.be`, `sx126x.be`,
`cc1101.be`, `cc1101_packet.be`](../../../../../../berry/drivers/spi/) and
[`max7219.be`](../../../../../../berry/drivers/segment_display/max7219.be).
