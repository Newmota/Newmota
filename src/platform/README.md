# Platform adapters

Each directory here connects the portable application to one native SDK. The adapter owns
SDK initialization, native entry points, task/callback handoff, storage geometry, network
and GPIO calls, console details, boot/update operations, and the SDK-specific web/MQTT
transport. The portable application sees only the interfaces under `include/newmota/platform/`.

## Current families

| Directory | Native SDK and current target | Current evidence |
| --- | --- | --- |
| `esp-idf/` | Espressif ESP-IDF; ESP32 reference environments | ESP32-S3 web and console smoke testing; optional descriptor-driven SPI, I2C, EPD, I80, RGB and DSI display transports compile on supported chips; display hardware qualification remains open |
| `beken/` | Pinned Beken BDK profiles; BK7231N, BK7231T, BK7238, BK7252 and BK7252N | XH-CB3S/BK7238 hardware check now passes: console `WiFiScan` and `WifiTest` work, and the setup SoftAP starts and is operational. Shared scan/AP recovery changes pass the native test matrix but need device qualification; browser onboarding submission and OTA qualification remain open. BK7231T (WB2S), BK7252 and BK7252N have native builds only; bk7231tools 2.1.2 cannot identify BK7252N, so `newmota flash` refuses it |
| `beken/armino/` | Beken Armino AVDK SMP 3.1; BK7258 | Runs on a NiceMCU T5-E1 board; network updates, SD card writes, microphones and external I2S are not tested yet. Newmota runs in the SDK's AP image on two cores, with [PSRAM](#bk7258-memory); the CP image, which owns the radio, flash and UART0, is the SDK's own apart from its entry file and a few settings. [BLE](#bk7258-ble) and Matter build, but are not tested on hardware. No LED strip adapter yet. It shares `filesystem.cpp`, `update_writer.cpp`, `web.cpp` and `pwm_timing.h` with the BDK adapters in `beken/` |
| `bouffalo/` | BouffaloSDK; BL602, BL616, BL618DG | Native build/package and initial hardware smoke: factory write/read-back and boot to setup AP/HTTP listener; LittleFS/settings were unavailable in this trial, and browser UI, recovery, and application-update qualification remain open; BL616/BL618DG application/Safeboot pairs are compile-tested |
| `amebad/` | Realtek AmebaD; RTL8720DN/BW16 | Latest BW16 log confirms STA/AP, `192.168.4.1`, DHCP, and scan results; onboarding routes and AP restart mode need hardware retest, and MCC scan warnings/client stability remain open |
| `pico-sdk/` | Raspberry Pi Pico SDK; RP2040/Pico W and RP2350/Pico 2 W | Both targets have positive hardware smoke tests; update and recovery qualification remain open |
| `lwip/` | Shared raw-lwIP transport helpers | Used by the current network-capable adapters where the SDK exposes lwIP |

Pico W/RP2040 uses cached LittleFS reads with normal filesystem/settings writes
enabled. Routine boot and stack diagnostics are disabled.

On AmebaD and RP2040, where LittleFS is the last region of the catalog layout, the filesystem
extends to the end of a larger physical flash chip. The JEDEC capacity only nominates a size;
it is accepted when no smaller power of two reads back as a mirror of offset 0, up to the 16 MiB
that 3-byte flash commands reach. The next mount grows the volume and keeps its files.
Application and Safeboot images resolve the same size. The reported device flash size stays the
catalog size. On ESP-IDF and Bouffalo, the Newmota factory flasher instead writes partition
tables whose final filesystem entry reaches the probed flash end. Bouffalo firmware accepts a
larger `lfs` entry only at its build offset, ending at a power-of-two flash end that the same
mirror probe proves. RP2350 keeps its partition-table size. Beken keeps LittleFS in its own region outside the update
area, placed per chip and bootloader map (see [partition layouts](../../config/README.md#partition-layouts)),
so updates keep files and settings.

Every platform now reserves at least 8 KiB for the main Newmota runtime task or thread.
Worker tasks retain separate platform-specific stack sizes.

AmebaD counts quick application restarts in SDK user backup register 3, with a magic
and inverse count in the same word. Software and watchdog resets continue a valid count;
power-on, brownout, deep-sleep wakes, unknown reset causes and invalid records start at 1.
The count saturates at 255 and clears after ten seconds of runtime or before the automatic
Safeboot handoff. Safeboot does not count boots. This enables the shared boot-loop fallback
without flash writes. Backup registers 1, 4 and 5 remain
owned by deep sleep; register 2 remains available to the SDK's factory tests. Retention and
boot-loop recovery still need hardware qualification.

Beken maintains a diagnostic quick-restart count in a no-init SRAM word containing
magic, inverse count and count. The generated linker script keeps it outside BSS
initialization and before the SDK heap. Software, watchdog and panic resets continue a
valid count; other reset causes and invalid records start at 1. It saturates at 255 and
clears after ten seconds of runtime. Counts above 1 appear in the existing startup log.
This is a retention candidate for BK7231N and BK7238: bootloader SRAM preservation,
warm-reset paths, cold starts and stable-window clearing still need hardware checks.
The boot guard continues to report retention unavailable, so Beken does not reduce a
boot. The diagnostic count makes no flash writes.

BK7258 keeps the same record in the AP image's no-init SRAM and also reports retention
unavailable, because nothing shows yet that the bootloader and the CP image leave it alone.

Bouffalo maintains the same diagnostic record in the SDK's no-init SRAM region on
BL602, BL616 and BL618DG. Unknown resets continue a valid count; deep-sleep wakes
and invalid records start at 1. The count saturates at 255 and clears after ten
seconds, before the existing `FW` boot confirmation. No-init placement excludes
BSS initialization and heap use; it does not establish reset retention or a fresh
count after power cycling. Those checks remain open on every target. The boot
guard reports retention unavailable, so the count does not reduce a boot. The diagnostic record adds no flash writes.

The common platform contracts cover clocks and sleep, GPIO, filesystem block access,
networking, web request handoff, MQTT streams, critical settings, and platform identity.
Native types stop at the adapter boundary. A platform reports an explicit unsupported result
when a physical capability is absent; it does not substitute a host implementation.

Wi-Fi application Ping uses one fixed raw-lwIP ICMP slot shared across the five adapters.
DNS and socket operations run on the lwIP core (under the CYW43 lock on Pico), with no
additional worker task. DNS cancellation keeps the slot reserved until its callback drains.
The adapter checks the selected source, IPv4 header length, complete ICMP length, checksum,
type/code, identifier, sequence, and payload token before consuming a reply pbuf. ICMP owns
its socket independently of the NTP UDP exchange and outbound TCP stream.

Optional `USE_NTP_SERVER` owns a separate raw-lwIP IPv4 UDP123 listener across all five
families. Copied clock publications cross to the lwIP core
(Pico CYW43 lock); arrival/departure timestamps and replies stay in that context.
Replies preserve the receiving interface and local address. See
[source quality and traffic limits](../app/services/time/README.md).

Optional `USE_WS2812` selects native RMT/SPI, PIO/DMA, BL602 continuous SPI/DMA,
or AmebaD SSI/GDMA. The Beken BDK chips reject the feature pending a verified
continuous waveform: the pinned BDK's DMA drain calculation includes an inter-word
interval that could exceed the selected WS2812B-V6 LOW limit. BK7258 has no LED
strip adapter yet. See the
[strip contract and routes](../app/drivers/led_strip/README.md).

Optional `USE_DEEPSLEEP` gives each family a timed deep sleep that ends in a fresh boot
reported as `Deep Sleep`:

| Family | Entry and wake | Kept across the sleep | Longest single sleep |
| --- | --- | --- | --- |
| ESP-IDF | `esp_deep_sleep_start` with the RTC timer; `USE_BERRY_ULP` adds the ULP wake | No-init RTC memory; nothing on the C2, which has none | Unlimited |
| Beken | The BDK's deep sleep with its RTC wake from the internal 32 kHz oscillator | Nothing: the only retention register holds the SDK's reset source | 0x1ffff s, about 36 hours |
| Beken BK7258 | The CP image's forced deep sleep with its RTC wake, requested from the AP image | Nothing | 32-bit milliseconds, about 49 days |
| Bouffalo | HBN level 0 with the RC 32 kHz RTC; the HBN entry flag marks the wake | Nothing: the HBN registers belong to the SDK and boot ROM | 32-bit ticks, about 36 hours, on BL602/BL702; BL616/BL618DG much longer |
| AmebaD | KM4 asks the KM0 firmware for deep sleep on the AON timer over IPC | AON backup registers 1, 4 and 5, which the SDK leaves to users | 32-bit milliseconds, about 49 days |
| Pico | RP2350: POWMAN powers every domain down until its LPOSC alarm. RP2040: all clocks but the RTC's stop until the RTC alarm, then a watchdog reboot | RP2350: POWMAN scratch 0–4. RP2040: uninitialized RAM | Unlimited |

Pico switches the CYW43 radio off first. None of this has been measured on hardware yet.

When `USE_I2C` is selected, two shared software I2C buses use each native GPIO adapter
and its microsecond delay. Assign SCL/SDA with GPIO/Template and provide external pull-ups.
Berry and selected sensor drivers use the same bus owner. Hardware timing qualification
remains open.

`USE_DEVICE_SPI` uses each family's GPIO and microsecond-delay API for general
bounded SPI reads, writes and duplex transactions. This is a shared GPIO transport,
not a general native SPI-controller adapter. Existing display transports remain
separate, and their reserved pads cannot be reused by the device owner. See the
[device SPI contract](../app/drivers/spi/README.md) for timing and cleanup limits.

`USE_BERRY_SPI` uses `spi_device.h`: devices with their own CS, rate and mode on the controllers
that displays, SD cards and Ethernet use. On ESP-IDF it is an adapter over the SPI master driver and
`spi_host`, on Bouffalo, AmebaD, Pico and BK7258 over the shared SPI controller owner. The Beken BDK
chips have no controller adapter and reject the feature. See the
[Berry module](../app/services/berry/modules/spi/README.md) for limits.

Optional `USE_DISPLAY` loads `/display.ini` across all five families. Shared GPIO
SPI, I2C and EPD work on each family; non-ESP I80 uses GPIO writes where the board
exposes enough pads. Bouffalo (BL602, BL616, BL618DG, BL702), AmebaD, Pico and BK7258
also provide native SPI through the shared SPI controller owner.
ESP-IDF retains native I80, RGB and DSI where the chip has those controllers.
Explicit `USE_DISPLAY_QSPI` adds four-line native QSPI on ESP-IDF, BL616/BL618DG
DBI and RP2040/RP2350 PIO/DMA; ordinary display/LVGL selections omit it.
BL618DG uses a provisional inferred signal order requiring confirmation.
Unsupported native routes and controllers are rejected before configuration.
`USE_LVGL` selects this feature automatically on every platform. See the
[transport table and pin routes](../app/drivers/display/README.md#transport-support).
Optional `USE_UNIVERSAL_TOUCH` adds a bounded descriptor compiler and I2C executor
using the shared bus, with cooperative samples for Berry and LVGL pointer input.

### BK7258 console

The CP image owns UART0 on GPIO10 and GPIO11, the port that also flashes the chip, at 115200 baud.
Newmota runs in the AP image, so its text and its input pass through mailbox channels between the
images:

- Commands work as on every other platform: `Status 0`. The CP image passes each received byte on
  unchanged, so line length, line ends and backspace are Newmota's. Nothing echoes the input, as on the
  other Beken chips.
- The SDK's own log lines appear between Newmota's output.
- The SDK's command line and AT commands are not in the build. Beken's tools for register access and
  RF tests need them, so they do not work while Newmota runs.

A template that uses GPIO10 or GPIO11 turns the console off and takes the pads from the CP image.

### BK7258 memory

Every BK7258 has PSRAM in its package, so Newmota always uses it. The build splits the first 8 MB in
`config/build/beken/bk7258/ram_regions.csv`: a small heap for the CP image, the rest for the AP image.

- PSRAM holds the buffers from `allocate_large()`, `malloc()` blocks of 16 KiB or more, and Berry's
  heap. Smaller blocks, stacks and the audio DMA buffers stay in internal RAM.
- Neither image caches PSRAM, so both images and the DMA see the same data.
- Objects in PSRAM must not use atomic read-modify-write operations: the SDK describes exclusive
  access only for SRAM. Atomic loads and stores are fine.

### BK7258 peripherals

- **PWM:** six outputs at most. Each hardware timer drives two pads, GPIO18/19, 8/9, 24/25, 32/33,
  34/35, and 36/37, and the SDK gives both the same duty, so only one pad of a pair can be used.
- **Serial:** GPIO0 (Tx) with GPIO1 (Rx), or GPIO31 (Tx) with GPIO30 (Rx). The SDK connects both
  pads of a UART, so both must be assigned. After an overflow, parity or stop bit error the SDK
  empties the whole receive FIFO, so good bytes are lost as well.
- **ADC:** GPIO0, 1, 8, 12, 13, 21 to 25, and 28, with the factory calibration. A conversion blocks
  the main loop while the two images exchange a few messages.
- **Edge capture:** one edge polarity per pin, with timestamps in steps of about 31 us.
- **Display:** SPI panels on the two SPI controllers at up to 26 MHz, and every GPIO transport; see the
  [routes](../app/drivers/display/README.md#transport-support). A transfer keeps the main loop busy
  until its last bit is out. The chip's RGB, 8080 and QSPI display controllers have no adapter. The
  Standard profile leaves displays out and Extended contains them, as on every platform. `USE_LVGL`
  fits in the Compact profile, but not in Standard.
- **Audio:** the chip's own DAC and two microphone inputs, and external I2S; see the
  [limits](#optional-i2s-audio). Audio is off in the Standard profile. Extended contains it with all
  codecs, next to displays and touch, and nearly fills the application and OTA regions of the default
  layout. The [large layout](../../config/README.md#partition-layouts) has more room.
- **SD card:** SPI or SDIO, in the Standard profile; see the [limits](#sd-cards-in-spi-mode).
- **Flash:** the CP image carries out every access and refuses regions that its partition table
  does not mark as writable.

### BK7258 network

The CP image runs the radio, the WPA supplicant and the DHCP client and server. The AP image has its
own lwIP and sends Wi-Fi requests to the CP image; each one blocks the main loop until the answer
arrives, at most two seconds.

- The CP image keeps scan results and the supplicant's network list in its PSRAM heap.
- The MAC address stored in the `net` region is used as it is. Newmota turns off the SDK's check
  that replaces every address without Beken's prefix by a random one. A missing address
  (all `00` or `FF`) is restored from the backup in the `rf` region; without a backup, or when the stored
  address is a multicast one, the SDK stores a random address.
- The CP image keeps incoming IPv4 TCP and UDP packets for the ports 53, 67, 68 and 4096 to 4112, so
  Newmota sockets on these ports receive nothing.
- The setup access point starts on the channel of the joined station, otherwise on channel 11, and
  moves to the station's channel when the station joins a network later. The CP image keeps
  trying a network that it could not join; a lost connection is Newmota's to restore.
- The router sees the SDK's fixed DHCP name, because no request to the CP image changes it.
  `Hostname` applies only to Newmota's own reports.
- WPA2 and WPA3 run in the CP image's supplicant, which does not use Newmota's BearSSL. In the SDK its
  random numbers, including the WPA3 secrets, come from the C library's `rand()` with a 31-bit seed.
  `beken/armino/cp/secure_random.c` replaces them with a hash over the chip's two hardware generators
  that the CP image can read. Not tested on hardware yet.
- Two devices can join the setup access point at the same time.
- An update in RBL format holds both images. Newmota writes it to the `ota` region, checks it and
  restarts; the bootloader then installs it. Newmota puts a tag for the chip and flash map into the
  header, so the SDK's own `app_pack.rbl` is refused.
- TLS and web sessions read the random number generator of the TE200 security engine.
- The CP image also configures IPv6 addresses. It passes IPv6 TCP and UDP, including the multicast
  that Matter's discovery needs, to the AP image. Matter is built, but not tested on hardware.

### BK7258 BLE

The BLE controller is part of the CP image and always in the build. `USE_BLE` adds the SDK's host
library to the AP image; `beken/armino/ble.cpp` drives it. Not tested on hardware yet.

- The host library reserves about 19 KB of internal RAM for its own data, also while BLE is off. The
  adapter allocates its state and task when BLE starts and frees them when it stops.
- The host accepts one command at a time and does not lock that slot. The `ble_job` task therefore
  issues every command and runs the client and server jobs. The host's own task calls back, possibly on
  the other core: callbacks copy their data under a mutex, and the main loop polls for it.
- The host makes its pairing keys from the C library's `rand()`. The linker sends these calls to the
  hardware random number generator; `math.rand()` in Berry keeps the C library's generator. The
  controller's P-256 key and the random values that start link encryption come from
  `cp/secure_random.c`.
- The host would answer some pairing requests and use stored keys by itself. Feature flags, set at every
  start, and the linker, which sends the host's internal messages through `ble.cpp`, make it use the
  script's PIN and bonds, as on ESP.
- `bk_bluetooth_deinit()` does not wait for the host's task. The adapter does, before it frees its state.
- No BLE code of the AP image writes to flash. The CP image arbitrates between Wi-Fi and BLE.
- With `USE_BLE` the application task has a stack of 16 KiB instead of 12 KiB, as on ESP.

See the [BLE limits](../app/services/berry/modules/ble/README.md#bk7258-backend).

### ESP32-P4 random numbers

The P4 has no radio to feed its random number generator, and ESP-IDF's bootloader switches the other
noise sources (SAR ADC, on revision 3 also a ring oscillator) off before the application starts.
`esp-idf/crypto_random_p4.cpp`, which only P4 and P4X builds compile, therefore switches them on once
during startup, before anything uses the ADC, and seeds a SHA-256 HMAC-DRBG with 64 bytes.
`crypto_random()` and `web_random()` read that generator. It is seeded again only by a restart: NIST
SP 800-90A allows 2^48 requests per seed. Without a seed both calls fail. Other ESP chips keep
`esp-idf/crypto_random.cpp`, which needs a running Wi-Fi driver.

### ESP-IDF SPI hosts

`esp-idf/spi_host.cpp` alone initializes and frees the GPSPI controllers. Display SPI and
SPI Ethernet controllers take shared leases: with identical clock, MOSI and MISO pins they
attach their own devices and CS lines to one bus, initialized for 4096-byte transfers
whichever user starts first. Different pins on a leased host are rejected. Ethernet and Berry
devices take their clock from `ceiling_rate()`, which never exceeds the request. The display
reserves the bus while its GPIO CS is low, so Ethernet transactions from the driver task
cannot interleave with a display command. QSPI panels and the SPI-encoded LED strip
(chips without RMT) lease their host exclusively. Bus sharing has no hardware
qualification yet.

### Native SPI controllers

`newmota/platform/spi_controller.h` owns the hardware SPI controllers on Bouffalo (SPI0),
AmebaD (SSI0/SSI1), Pico (SPI0/SPI1) and BK7258 (SPI0/SPI1); ESP-IDF uses its own SPI
host owner. Devices with identical clock, MOSI and MISO pins share a controller and drive
their own GPIO CS. Each transfer names its clock, mode and frame size; the owner reprograms the controller only
when that format changes, and returns after the wire has drained. Display SPI and SD cards
use it through `display/native_spi.cpp` and `sd_card_spi.cpp`. 9-bit frames exist on
AmebaD and Pico only. None of this is hardware-qualified yet.

### SD cards in SPI mode

`sd_card_spi.cpp` speaks the SD SPI-mode protocol for `USE_SDCARD` on Bouffalo, AmebaD, Pico
and BK7258: identification at 400 kHz in mode 0, then data at up to 20 MHz, single-block reads
and writes, CRC off, SDSC byte addressing and SDHC/SDXC block addressing. BK7258 clocks data at
13 MHz, the next step of its 26 MHz crystal. MMC cards are not supported. The BDK Beken chips have
no SD card support.

SDIO cards use `bouffalo/sd_card_sdh.cpp` on BL616 and BL618DG. It runs BouffaloSDK's `sdh_sd` driver in polling mode (`CONFIG_BSP_SDH_SD`,
`CONFIG_BSP_SDH_OSAL_POLLING_MODE`) and caps the clock at 20 MHz after the driver's
initialization. SDH owns six fixed pads, GPIO10–15 on BL616 and GPIO43–48 on BL618DG, which
carry D2, D3, CMD, CLK, D0 and D1 in that order; other SDIO pins are rejected. Only the clock
position comes from the SDK; the rest follows the BL616 pinout and, like the whole BL618DG
group, needs hardware confirmation. The driver switches to four data lines whenever the card
supports them, so one-bit wiring is rejected. On BL616 the same pads also serve the DBI QSPI
display.

On BK7258 `beken/armino/sd_card_sdio.cpp` polls the registers of the SD host. It leaves out the
SDK's drivers, which report a block that the card rejected as written. CLK, CMD and D0 to D3 are
GPIO14 to 19 in this order, or GPIO2, 3, 4, 5, 10 and 11; the second group's D2 and D3 are the
console's pads. Without D1 to D3 the card runs with one data line and these pads stay free. The
clock is at most 20 MHz. A transfer keeps the main loop busy until it ends.

Other targets report SDIO cards unsupported.

### ESP-IDF SD cards

`esp-idf/sd_card.cpp` opens the card for `USE_SDCARD` and hands FatFs whole sectors through
`sdmmc_read_sectors`/`sdmmc_write_sectors`; ESP-IDF's VFS and FatFs are not used. SPI mode
takes a shared lease on SPI2 (bus 1) or SPI3 (bus 2) and attaches `esp_driver_sdspi` with its
own CS, so a display or Ethernet controller can share the wires. SDIO mode uses the SDMMC host
(ESP32, ESP32-S3, ESP32-P4/P4X, ESP32-S31): slot 0 or 1 when the pins equal that slot's
dedicated IOMUX pins, otherwise a GPIO-matrix slot (slot 1 first; both on the S3, slot 1 on the
P4). Pins no usable slot reaches are rejected before the host is touched. The slot ESP-Hosted is
built for (`CONFIG_ESP_HOSTED_SDIO_SLOT`) is never used: `sdmmc_host_init_slot()` would
re-initialize it under the Wi-Fi companion, so pins that only that slot routes are rejected. The classic ESP32 has dedicated
pins only (CLK 14, CMD 15, D0 2, D1 4, D2 12, D3 13); four-bit mode there logs that D2 is the
GPIO12 strapping pin. On the P4 slot 0 takes its IO power from on-chip LDO channel 4; with
ESP-Hosted on slot 1 the card must use slot 0's dedicated pins (39–44). Both modes clock at most 20 MHz.
None of this is hardware-qualified yet.
Hardware behavior and panel-specific timing remain unqualified.

When `USE_SERIAL` is selected, native UART capture continues while application/Berry
code runs. Console ports are excluded: runtime UART0/USB fallback on ESP-IDF, Bouffalo UART0,
and AmebaD LOGUART. Pico uses USB for the console. Beken opens one port: UART2 on GPIO0
TX/GPIO1 RX, or UART1 on GPIO11 TX/GPIO10 RX. The catalog reserves the SDK console pads
GPIO10/11 until a template uses them, which stops the console; SDK log output then moves to
the other UART's transmitter without pads, so it never reaches the application's wire.
BL602 UART1 rejects signal slots that alias the console (GPIO numbers modulo 8 equal 0
or 7), and RX/TX cannot share a signal slot. AmebaD uses the pinned SDK UART0/UART3 pin
maps and supports 7/8 data bits; LOGUART pads are excluded. Pico uses the native UART
route table, including RP2350 auxiliary mux functions. ESP-IDF supports native inversion;
other current adapters reject it. Application handles carry generations so closed handles
cannot access a reopened port. The serial contract is cooperative; IRQ handlers only
capture bytes and status into bounded rings.
Native serial consumers open unassigned physical pads through the same common owner as
Berry. The optional [UBX GPS owner](../app/drivers/gps/README.md) uses a separate
binding-authorized path for exactly one configured GPS RX/TX pair, checking its declared
baud and retaining ordinary UART/console ownership rules. Other configured bindings
remain reserved from serial clients.
The serial baud input bound is 1–4,000,000, with narrower native limits where enforced.
SDK clock/divider selection can quantize requested rates; native compilation does not
qualify the resulting baud or signal timing on a board.

## Optional I2S audio

`USE_I2S` is not available on the Beken chips with the BDK. Each backend reports its compiled SoC capabilities and
rejects unsupported modes, directions, formats, and routes before acquiring pins. A shared owner claims the complete pin set and native controller for
the life of an audio session.

| SoC family and current target | I2S implementation | Limits and resource ownership |
| --- | --- | --- |
| ESP32 family through ESP-IDF | ESP-IDF channel driver (`i2s_new_channel`), with SoC-capability checks | Standard and TDM are available where the SoC/IDF exposes them; PDM direction/conversion support is chip-specific. A paired standard/TDM lease owns TX and RX together. PDM PCM conversion uses controller 0. Controllers sharing an external MCLK or PDM clock configuration cannot be independently rebound. ESP32 variants without an I2S peripheral report unsupported. |
| Raspberry Pi RP2040/RP2350 | PIO state machine and chained DMA; no dedicated I2S peripheral | Philips standard mode, controller role, 16/32-bit slots, stereo wire framing with mono slot selection. Consumes one PIO state machine and DMA channels per direction. BCLK and WS must use adjacent GPIOs, WS = BCLK + 1; MCLK, PDM, TDM, and target role are unsupported. |
| Realtek AmebaD RTL8720D | One integrated I2S controller with page DMA | Standard mode only, fixed SDK pin routes, discrete native sample-rate table, and 16/24/32-bit samples. One session owns the bidirectional controller; mono is selected from its stereo wire slots. PDM and TDM are unsupported. |
| Bouffalo BL602 | No native I2S block exposed by the current target | The pinned BL602 SDK build excludes `bflb_i2s.c` and its device table has no I2S instance. The backend reports zero capabilities and feature resolution rejects `USE_I2S`; it does not emulate I2S through GPIO. The generic SDK matrix marks BL602 untested; BL616/BL618DG have native SDK drivers but their Newmota I2S adapters remain unavailable. |
| Beken BK7258 through Armino | The SDK's codec and I2S drivers with circular DMA buffers of Newmota's own in internal RAM | `internal` mode: the DAC is mono, so stereo is mixed; microphone 1 is the left slot and microphone 2 the right one; 16-bit samples at 8 to 48 kHz. Standard I2S: 8 to 96 kHz with 16- or 32-bit slots on GPIO6/7/8/9, 40/41/42/43 or 44/45/46/47 (BCLK/WS/DIN/DOUT); one I2S at a time. No MCLK output yet, because its divider and its pad, GPIO28, are unverified. No PDM, TDM or PCM framing. Any two of speaker, microphones and I2S can run at once. A flash erase may stall the audio interrupt for longer than the default buffer lasts, so recording to LittleFS can lose samples; a larger `dma_frames` helps. |
| Other Beken chips | Deferred | No I2S adapter or audio feature is selected. |

See the [audio session, codec, and command contract](../app/drivers/audio/README.md) for
compiled codecs, bounded session ownership, and available network routes. Native builds
check integration only; clock accuracy, DMA behavior, audio quality, and full-duplex operation
still require board-level qualification.


`USE_ADC` provides configured single-ended ADC inputs through a fair shared owner
on all five families. Native GPIO routes, reference/calibration provenance, bounded
sampling and cleanup rules are documented in the [ADC contract](../app/drivers/adc/README.md).
`USE_ENERGY_ANALOG` uses that owner for per-pin calibrated voltage/current metrology;
board ADC/reference accuracy remains subject to hardware qualification.

### BL602 C++ headers and native scheduling

The BL602 build uses native FreeRTOS and lwIP APIs. Its optional SDK POSIX shim is
disabled: that partial pthread/sys-types layer lacks the once/key declarations
required by the pinned libstdc++ headers and was not used by Newmota. Standard
C++ headers therefore use the toolchain's own declarations without rewriting
portable application ownership APIs. This does not add a pthread or `std::thread`
runtime. Native SDK consumers must include FreeRTOS explicitly before task.h,
without relying on POSIX time headers for incidental inclusion.

### Bouffalo Wi-Fi6 targets

`bl616dk` and `bl618dgdk` use the SDK FHOST Wi-Fi6 manager, FreeRTOS and lwIP.
`bl618dgdk` names the BL618DG SDK target and B0 board defaults. Both environments
use Standard applications with HTTPS and exact paired Safeboot images.
BL616 PWM-v2 drives single-ended positive outputs: GPIO n uses channel n % 4, and all
four channels share one divider and period, so concurrent outputs need compatible carriers.
BL618DG PWM-v2 and ADC, and both targets' auxiliary UART and native display SPI routes are
rejected; general GPIO display transports remain available.
WS2812 and I2S feature selection is rejected until native transports are implemented.
Wi-Fi, storage, TLS, recovery, GPIO and peripheral behavior still need hardware trials.

The shared Bouffalo entry point invokes C++ constructors once after board and heap initialization.
BL602 uses a project linker fragment to retain constructor arrays; the Wi-Fi6 targets
retain their SDK linker templates. Image headers use each target's boot2 structure.
The application and Safeboot enable native image CRC/SHA-256 verification.

### Optional Bouffalo BLE

Custom BL602 and BL616 `USE_BLE` builds use the SDK blestack with one total link
in either role. BL602 selects `m1s1`; BL616 selects `ble1m10s1bredr0`, retaining
the archive's ten-link native pools while admitting only one adapter connection.
BL618 modules use the BL616 target; BL618DG BLE is deferred and rejected.
RF initialization is shared with Wi-Fi and independent of its startup.
The BL602 BLE generated linker adaptation bounds XIP by the selected application slot,
including its native header, and moves lwIP protocol pools to ordinary zeroed RAM.
The SDK's Wi-Fi descriptors, packet heap and BLE exchange-memory reservation retain
their native placement. BL616 uses its SDK linker unchanged, reserving 32 KiB of
exchange RAM from WRAM for the controller, and selects the SDK's 32 KiB lwIP
packet heap to retain room for Wi-Fi. Runtime packet pressure remains unqualified.
Standard builds keep the SDK linker regions and packet-heap size. See the
[BLE contract and limitations](../app/services/berry/modules/ble/README.md).

### Optional AmebaD BLE

Custom AmebaD `USE_BLE` applications use the pinned Realtek GAP/GATT library with one
total link, either accepted or outbound, and legacy scanning/advertising. All native BLE
calls run on the GAP message task; a separate worker sequences client jobs. Berry callbacks
remain cooperative. The controller uses internal UART1; native binary tracing is discarded
without acquiring UART3 or its pads. The generated project excludes the vendor flash FTL
and its startup call; bounded RAM hooks satisfy the native storage ABI instead. The
controller uses its pinned compiled firmware patch, without reading vendor flash-patch slots.

The native controller requires the Wi-Fi driver/radio to be powered. The SDK boot task
initializes that driver independently of station association, and Newmota then selects
its concurrent mode. The application starts BLE after that. `ble_start()` waits up to
15 seconds for native driver readiness before opening the native stack, whose HCI
transport refuses to start without it, and fails if the driver is unavailable; it does
not wait for an IP address, DNS, MQTT or NTP.
Pairing, secured attributes and Secure Connections use the native stack. Bonds live in
bounded RAM and can be exported/restored through validated records tied to this SDK and
the local identity; import and pairing never evict a different peer.

The service database remains registered until reboot because this SDK exposes no removal
API. VM teardown revokes delivery, drains the link and clears prepared values; a new VM can
reuse the same UUIDs and permissions, while a changed schema requires reboot. Select BLE
through a personal variant inheriting `bw16-4m`; standard applications and Safeboot stay
BLE-free. See [BLE limits](../app/services/berry/modules/ble/README.md).


### Optional Pico BLE

Custom Pico W and Pico 2 W `USE_BLE` applications use the pinned SDK BTstack/CYW43
host and transport. The SDK async run loop shares the existing CYW43 context, including
HTTP background and HTTPS polling configurations. All native calls and copied snapshots
use its lock; callbacks never run Berry. There is one total link, either role, legacy
scan/advertising, a dynamic prepared-value GATT server and a native GATT client.

The adapter supplies the SDK architecture's BTstack lifecycle hooks over its native HCI
transport, selecting the SDK RAM device database instead of its default flash TLV banks.
Four bonds have validated same-SDK export/restore records; scripts own persistence.
Standard applications and Safeboot remain BLE-free. See the
[BLE limits and personal build example](../app/services/berry/modules/ble/README.md#pico-w-and-pico-2-w-backend).
