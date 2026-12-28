# Captured GPIO and relay timing

`USE_EDGE_CAPTURE` provides exclusive timestamped input capture through native
ESP-IDF, Beken, Bouffalo, AmebaD and Pico adapters. Input slots and callbacks belong
to that owner. Atomic snapshots expose cumulative counts and microsecond periods;
uncertain cleanup retains the pin reservation. Counts include every accepted edge;
`period_count` excludes the first edge and intervals exceeding an optional idle-gap
limit or 32 bits of microseconds. A long gap establishes the next baseline instead of
creating a spurious measured period. Counts and the cumulative period sum are 32-bit and
wrap; consumers take unsigned differences between successive snapshots. Edge timestamps
and window sums stay 64-bit, so an idle input never aliases to a recent edge. An atomic
bounded window retains only the first requested number
of periods within an absolute microsecond interval; cumulative counters continue
independently. All five native adapters implement these rules under their existing
interrupt guards, including the ESP-IDF IRAM callback. See the energy driver documentation
for pulse-meter and interrupt consumers.

A both-edge capture can also filter by level: a low or high level must have lasted its minimum
time before its end is accepted, and either falling edges or both edges count.

## Pulse counters

`USE_COUNTER` (on for Standard and Extended) counts pulses of S0, water and gas meters or flow
sensors on up to four pins with the functions `Counter1`–`Counter4` (pull-up) or
`Counter_n1`–`Counter_n4` (no pull-up). It follows Tasmota's counter: values appear as
`"COUNTER":{"C1":123}` in StatusSNS, MQTT SENSOR and on Home. The commands exist only while a
counter pin is configured:

| Command | Effect |
| --- | --- |
| `Counter<x> [value]` | Shows or sets a counter; `+n` and `-n` change it by n. Values are 32-bit and wrap. |
| `CounterType<x> 0\|1` | `0` counts pulses; `1` shows the seconds between the last two pulses with six decimals, and 4200 s once the input has been idle that long. A change clears the value. |
| `CounterDebounce 0..32000` | Ignores pulses that follow the last one within this many milliseconds. |
| `CounterDebounceLow 0..32000`, `CounterDebounceHigh 0..32000` | Minimum milliseconds the input must have been low or high. They need interrupts on both edges, which Beken, BL602 and BL702 do not have: the answer is `Both edges unsupported` and the setting stays. |

The debounce times apply to all counters. `SetOption79 1` restarts the counters after each
periodic (TelePeriod) MQTT SENSOR message, including the first one after a restart and one
requested with `TelePeriod`; pulses that arrive while it is sent count towards the next one.
SENSOR messages for a reconnect, a switch change, an energy event or discovery do not restart them.
`SetOption159 1` also counts rising edges; as in Tasmota, it only has an effect with a low or
high debounce time.

Types, debounce times and values are kept in `/.newmota/counter.a` and `/.newmota/counter.b`.
Changed values are saved at local midnight and before a restart or deep sleep, and the commands
above save at once. Without a valid clock there is no midnight save. A power cut or crash loses
the pulses since the last save. Pulses during a restart or deep sleep are not counted.

Berry reads and changes counters with `gpio.counter_read(i)`, `gpio.counter_set(i, value)` and
`gpio.counter_add(i, value)`. The index starts at 0 (`Counter1`), and an unused counter gives
`nil`. Counters are not yet tested on hardware.

`USE_ZERO_CROSS` optionally maps up to eight capture sources to at most two existing
core relay pads each. It never takes ownership of the relay outputs. Captures use
CHANGE edges and pull-up; mappings must refer to configured relay pads and cannot
overlap another source. BasicIo relay writes consult the timing owner. Plausible
half-cycles are 4–20 ms; capture older than two half-cycles is stale. Each timed write
waits at most one half-cycle using native microsecond clocks/delay. Stale capture
falls back to an ordinary write and increments its diagnostic count.

PowerService groups single actions, set-all, timer/blink updates and interlock
operations with nested WriteGroup
scopes. The first write for each source opens a timing window; later writes sharing
that source do not wait for another half-cycle. The outer scope records the group's
execution duration once, including early-error paths. Explicit interlock delays call
next_window(), ending the prior window before the safety wait. Independent sources
retain separate timing, rather than applying one global meter to unrelated relays.

CSE7761 Dual R3 uses 6150 microseconds of chip/relay compensation. Actual edge noise,
coil/contact delay, scheduling jitter and native timing still require board-specific
hardware qualification. The generic owner needs no additional platform timer API;
it uses the already implemented native capture clock and GPIO delay adapters.

BL602/BL702 support rising or falling hardware capture, but not native CHANGE/both
edges. Both HLW CF and CF1 use FALLING in the pinned source and work through that
route. CHANGE-based zero-cross mappings still reject those targets; software edge
polarity switching is not advertised as lossless hardware both-edge capture.

## Infrared remotes

Configure `IRsend1`–`IRsend4` (1056–1059) on PWM-capable outputs and
`IRrecv1`–`IRrecv2` (1088–1089) on active-low demodulator inputs, then restart.
Either direction can run alone. RX requires both-edge interrupts, available on
ESP-IDF, Pico, AmebaD and BL616/BL618DG. Beken, BL602 and BL702 support TX only.
The transmitter requests a hardware PWM carrier for each send. A missing route or
busy resource fails the send. Carrier and edge timing still need hardware checks.

```text
IRSend {"Protocol":"NEC","Bits":32,"Data":"0x4BB640BF","Channel":3,"Repeat":2}
IRSend {"Protocol":"SAMSUNG","Bits":32,"Data":"0xE0E09966"}
IRSend {"Protocol":"SONY","Bits":12,"Data":"0x750"}
IRSend {"Protocol":"RC5","Bits":12,"Data":"0x942","Repeat":2}
IRSend {"Protocol":"JVC","Bits":16,"Data":"0xC2B8","Repeat":2}
IRSend {"Protocol":"LG","Bits":28,"Data":"0x8808721","Repeat":1}
IRSend {"Protocol":"PANASONIC","Bits":48,"Data":"0x40040100BCBD"}
IRSend {"Protocol":"PANASONIC","Bits":40,"Data":"0x344A90FC6C"}
IRSend 38000,9000,2250,560
IRSend {"RawData":"+9000-2250+560","Frequency":38000,"Channel":3}
IrReceiveEnable OFF
```

- `Channel` defaults to 1. If only output 3 exists, specify 3. CSV always uses output 1.
- For scalar codes, `Data` accepts decimal or hexadecimal in transmission order,
  most significant bit first. Alternatively use `DataLSB` with the bits reversed
  within each byte.
  NEC and Samsung use 32 bits at 38 kHz. Sony SIRC uses 12, 15 or 20 bits at 40 kHz.
- LG uses 28 bits at 38 kHz. Include the address, 16-bit command and checksum
  nibble in `Data`. The checksum is the low four bits of the sum of the four
  command nibbles. LG2 and 32-bit LG are unsupported.
- Panasonic uses 48 or 40 bits at 36.7 kHz. Include the manufacturer code
  (`0x4004` or `0x34`, respectively) and the final XOR byte. The XOR covers
  the preceding three bytes for 48 bits and two for 40 bits. Each repeat
  sends the complete frame, nominally 163.296 ms after the previous start,
  so `Repeat` is at most 8. As in Tasmota, any manufacturer code and checksum
  is received with 48 bits. Other makers use the same frame. Received repeats
  report `Repeat: 0`.
- JVC uses 16 bits at 38 kHz. The first frame includes the header. Each repeat
  carries the same 16 bits without the header, nominally 60 ms from the start
  of the previous frame. A receiver can decode a repeat on its own and reports
  `"Repeat":1` even if it missed the first frame.
- Standard RC5 uses 12 bits at 36 kHz. `Data` contains the toggle bit (`0x800`),
  five address bits and six command bits. The driver adds the two start bits.
  To simulate holding a button, use `Repeat` to resend the same value. For a new
  press, flip the toggle bit yourself, for example from `0x942` to `0x142`.
  `Repeat` is at most 12 for RC5 because of the 1.5 s limit per send.
  Each received RC5 frame includes the toggle bit and reports `Repeat: 0`.
- `Repeat` counts extra transmissions. `IRSend3` requests at least three transmissions.
  Sony always sends at least three. NEC and LG use short repeats. `Done` acknowledges the
  first frame. Further sends return `Busy` until the last repeat. Both receivers
  ignore local transmissions. The application loop schedules repeats and can extend gaps.
- Raw sends take a frequency in Hz (20000–60000, JSON default 38000) and up to 255
  alternating mark and space durations in µs (100–65530). The last two send examples
  emit the same NEC repeat. In compact data, `+` starts a mark and `-` starts a space.
  Letters reuse the first 26 literal durations in order, uppercase for marks and
  lowercase for spaces. Raw and scalar sends allow up to 20 frames, 150 ms per
  frame and 1.5 s total nominal duration including repeat gaps.
- Query `IrReceiveEnable` or use `ON`, `OFF` or `TOGGLE`. It controls both inputs
  and starts enabled after every reboot.

Each configured input holds 256 durations in SMALL or 512 in FULL. An 8 ms
high gap ends the frame. Overflow discards the damaged frame. NEC and LG short
repeats look alike, so each input requires a matching code within the last
160 ms. Reception checks the NEC and Samsung check bytes, the LG checksum and,
for 40 bits, the Panasonic manufacturer and XOR. Other frames can produce
`Protocol` **UNKNOWN** and a timing `Hash` subject to SO38.

```json
{"IrReceived":{"Protocol":"NEC","Bits":32,"Data":"0x4BB640BF","DataLSB":"0xD26D02FD","Repeat":0,"Channel":1}}
```

Reports go to `tele/<topic>/RESULT` or, with SO4 enabled, `tele/<topic>/IRRECEIVED`.
The Berry hook `ir_received(self, cmd, idx, payload)` receives the same JSON.
SO29 selects decimal output for scalar codes and hashes. In FULL, SO58 adds
`RawData` rounded to 5 µs and `RawDataInfo`. If timing limits or the 1024-byte
report limit prevent complete replay, the report contains `RawDataOmitted`
instead. To replay a captured code, pass the inner object to `IRSend` and
choose the output channel. Known protocols use their own timings. For unknown
codes, set the carrier to match the remote. For air conditioners, `IRSend`
uses the original `Data` bytes and ignores the nested `IRHVAC` object. To
change the settings, send that nested object to `IRHVAC` with your edits.

### Daikin160 air conditioners

With `USE_IR_FULL`, use `IRHVAC` to send settings or `IRSend` to replay a
captured state. These two commands send the same power-off message.

```text
IRHVAC {"Vendor":"DAIKIN160","Power":"Off","Mode":"Cool","Temp":25,"FanSpeed":"Auto","SwingV":"Lowest"}
IRSend {"Protocol":"DAIKIN160","Bits":160,"Data":"0x11DA27F00D000F11DA2700D3301100001E0A0856"}
```

`IRHVAC` reads its fields as Tasmota and IRremoteESP8266 do and sends one
complete state. Each call starts with the defaults below. It never remembers
the last command or the state received from a remote, so `Incremental` has no effect.

| Field | Accepted values | Default |
| --- | --- | --- |
| `Vendor` or `Protocol` | `DAIKIN160` or its number 65. `Protocol` wins when both are present | Required |
| `Power` | `On`, `1`, `Yes`, `True`, true or a non-zero number switch on. Other text switches off | Off |
| `Mode` | `Auto`, `Automatic`; `Cool`, `Cooling`; `Heat`, `Heating`; `Dry`, `Drying`, `Dehumidify`; `Fan`, `fan-only`, `fan_only`, `Fan Only`, `FanOnly`. `Off` and `Stop` switch off. Other values select Auto | Off |
| `Temp` | A number or numeric text, truncated to whole degrees and limited to 10–32 °C | 25 |
| `Celsius` | `Off` reads `Temp` in °F | On |
| `FanSpeed` | `Auto`, `Automatic`; `Min`, `Minimum`, `Lowest`; `Low`, `Lo`; `Medium`, `Med`, `Mid`; `High`, `Hi`; `Max`, `Maximum`, `Highest`; or 1–6 for Min, Low, Medium, Med-High, High and Max. `Med-High`, `Quiet` and other values select Auto | Auto |
| `SwingV` | `Lowest`, `Min`, `Minimum`, `Bottom`, `Down`; `Low`; `Middle`, `Mid`, `Med`, `Medium`, `Centre`; `High`, `Hi`; `Highest`, `Max`, `Maximum`, `Top`, `Up`. `Auto`, `Off` and other values swing automatically | Auto |
| `StateMode` | `StoreOnly` replies without sending | Send |
| `Channel` | A configured output from 1 to 4 | 1 |

Keys and text values ignore case. The first occurrence of a key counts. Other keys,
such as `Model`, `SwingH`, `Quiet`, `Turbo`, `Econo`, `Light`, `Filter`,
`Clean`, `Beep`, `Sleep`, `Clock`, `iFeel` and `SensorTemp`, only appear in the reply,
because Daikin160 has no such settings. Invalid JSON, a document of more than 64 JSON tokens
(31 plain members), another vendor or an invalid `Channel` rejects the command.
After sending, the reply is Tasmota's `IRHVAC` object, as in the received report below. It
shows the requested settings, not the values the device rounds or limits them to.
`Command` is always `Control`, and `Clock` appears only when it was given. Both commands return `Busy` while a send is active.

For `IRSend`, `Data` takes `0x` followed by 40 hex digits in byte order, quoted or
not, with `Bits` from 153 to 160. The bytes are sent as given, without checks,
least significant bit first at 38 kHz. `DataLSB` applies Tasmota's reversal for
long states. That reversal keeps only the first ten bytes, bit-reversed, and mirrors
them into the second half, so it cannot carry a complete Daikin160 state. As in Tasmota,
`Repeat` and the command index are ignored and each command sends the state once.
Each transmission occupies the application loop through both sections and their
29.65 ms gap, about 270 ms for the example.

The receiver processes the sections separately. Both fit in the FULL input ring. As in
IRremoteESP8266, timings may differ by 35 percent after adding 50 µs to marks and
removing it from spaces. One `IrReceived` event follows once both sections arrive
on the same input with a matching gap and both checksums hold. Other bytes are not
checked. Sections that do not complete a message produce no event. `Data`
stays hexadecimal regardless of SO29. After `Repeat` the event adds Tasmota's
decoded `IRHVAC` state:

```json
{"IrReceived":{"Protocol":"DAIKIN160","Bits":160,"Data":"0x11DA27F00D000F11DA2700D3301100001E0A0856","Repeat":0,"IRHVAC":{"Vendor":"DAIKIN160","Model":-1,"Command":"Control","Mode":"Cool","Power":"Off","Celsius":"On","Temp":25,"FanSpeed":"Auto","SwingV":"Lowest","SwingH":"Off","Quiet":"Off","Turbo":"Off","Econo":"Off","Light":"Off","Filter":"Off","Clean":"Off","Beep":"Off","Sleep":-1,"iFeel":"Off","SensorTemp":null},"Channel":1}}
```

The decoded fan speed follows IRremoteESP8266 and reads one step higher than sent
for `Min` and `Low`: they appear as `Low` and `Medium`, and the remote's quiet
setting appears as `Min`. With SO58 the event includes `RawDataOmitted` because
both sections together exceed the raw send limit. Replay the state with `IRSend`.

### Haier air conditioners

`USE_IR_FULL` supports 72-bit `HAIER_AC` (HSU07-HEA03),
[112-bit `HAIER_AC_YRW02`](#haier-yr-w02) and
[Haier AC160 and AC176](#haier-ac160-and-ac176).
These commands send the same 72-bit message.

```text
IRHVAC {"Vendor":"HAIER_AC","Power":"On","Mode":"Cool","Temp":24,"FanSpeed":"Medium","SwingV":"High","Filter":"On","Sleep":480,"Clock":825}
IRSend {"Protocol":"HAIER_AC","Bits":72,"Data":"0xA5816D2D2C802040CC"}
```

`IRHVAC` accepts `HAIER_AC` or 38 as `Vendor` or `Protocol`. It uses the
[Daikin160 command defaults and aliases](#daikin160-air-conditioners) with
these Haier settings. Include both `Power` and `Mode` to turn the unit on.

| Field | Haier behavior |
| --- | --- |
| `Temp` | Whole degrees, limited to 16–30 °C after any Fahrenheit conversion. |
| `FanSpeed` | Min and Low select low, Medium selects medium, High and Max select high. Auto and numeric 4 select automatic. |
| `SwingV` | Off by default. Lowest and Low point down. Middle, High and Highest point up. Auto, Automatic, On, Swing and Upper-Middle select automatic swing. |
| `Filter` | Controls Health. Defaults to Off. |
| `Sleep` | A nonnegative number enables sleep. The device stores only an on/off flag. Defaults to −1 (off). |
| `Clock` | Minutes since midnight. Defaults to 0 and stops at 1439. |

`IRSend` sends the nine bytes once at 38 kHz, most significant bit first
within each byte. Use 18 hex digits after `0x` and `Bits` from 65 to 72.
The same long-state rules for `DataLSB`, `Repeat` and command indexes apply
as for Daikin160. Use `Data` for exact replay.

Reception checks the double header, bit timings, `A5` prefix and additive
checksum. `IrReceived` includes the hex bytes regardless of SO29. SO58 adds
the raw timings when they fit. The decoded `IRHVAC` object reports low and
high fan as Min and Max, up and down as Highest and Lowest, and sleep as
0 or −1. As in Tasmota, it reports Beep On and omits the clock. Only the
original bytes preserve the remote's button code and timer fields.

### Haier YR-W02

Use `HAIER_AC_YRW02` or protocol number 44 with `IRHVAC`. These commands
send the same 112-bit state for the YR-W02 remote (HSU-09HMC203).

```text
IRHVAC {"Vendor":"HAIER_AC_YRW02","Power":"On","Mode":"Cool","Temp":17,"FanSpeed":"High","SwingV":"Middle","Filter":"On"}
IRSend {"Protocol":"HAIER_AC_YRW02","Bits":112,"Data":"0xA61200024020002000000000053F"}
```

Power, mode, fan, filter and sleep work as for [Haier AC](#haier-air-conditioners).
The following settings are specific to YR-W02.

| Field | YR-W02 behavior |
| --- | --- |
| `Temp` | Whole degrees from 16 to 30 °C or, with `Celsius` off, 60 to 86 °F. The remote stores the selected unit. |
| `SwingV` | Off by default. High and Highest point up. Low points down. Middle and Lowest select Lowest in Heat and Middle in other modes. Auto enables swing. |
| `SwingH` | Left Max, Left, Middle, Right, Right Max or Auto. Off and omitted values select Middle. |
| `Quiet`, `Turbo` | Available in Cool and Heat. Turbo takes priority if both are on. |
| `Clock`, `Model` | Ignored. The receiver reports model 1. |

`IRSend` sends 14 bytes once at 38 kHz with the same bit order as Haier AC.
Use 28 hex digits after `0x` and `Bits` from 105 to 112. Reception checks the
double header, bit timings, `A6` prefix and additive checksum. At nominal
timing every valid frame exceeds the 150 ms raw replay limit, so SO58 reports
`RawDataOmitted`. The complete state still replays through `IRSend` using `Data`.

### Haier AC160 and AC176

Both use the [YR-W02](#haier-yr-w02) temperature, fan, filter, sleep, quiet
and turbo settings. Each pair of commands below sends the same state.

```text
IRHVAC {"Vendor":"HAIER_AC160","Power":"On","Mode":"Cool","Temp":26,"FanSpeed":"Low","SwingV":"Auto"}
IRSend {"Protocol":"HAIER_AC160","Bits":160,"Data":"0xA6AC000040600020000000000517B50060000015"}
IRHVAC {"Vendor":"HAIER_AC176","Model":"V9014557-B","Power":"On","Mode":"Heat","Temp":23,"FanSpeed":"Medium","SwingH":"Right"}
IRSend {"Protocol":"HAIER_AC176","Bits":176,"Data":"0x5970A0004040008000000000056EB700800000000037"}
```

- `HAIER_AC160` (115) supports `Clean` and all five fixed `SwingV` positions,
  Off and Auto. Heat enables auxiliary heating. `SwingH` and `Model` are ignored.
  **`Light` On sends a toggle** each time. Off or omission leaves the light
  alone. On reception, `Light` indicates a toggle button press. The current
  lamp state is unknown.
- `HAIER_AC176` (101) supports both swing axes as on YR-W02. `Model` selects
  `V9014557-A` (1, default) or `V9014557-B` (2). The receiver reports the model
  name. `Clean` and `Light` are ignored.

`IRSend` takes 20 bytes with `Bits` 153–160 or 22 bytes with `Bits` 169–176.
It sends one continuous 38 kHz frame, most significant bit first per byte.
Both variants check the double header, bit timings and two additive checksums.
AC176 also checks the model byte (`A6` or `59`). Both frames exceed the raw
duration count limit, so SO58 reports `RawDataOmitted`. Replay using `Data`.
Each transmission occupies the application loop, about 230 ms and 250 ms for
the examples.

## RF remotes

`USE_RC_SWITCH` sends and receives fixed-code remotes using Tasmota protocol numbers.
Connect an external RF module's **data** pin to the corresponding GPIO. The module
sets the carrier frequency. A CC1101 needs [`cc1101.be`](../../../../berry/drivers/spi/cc1101.be) to
tune it over SPI; its GDO0 pin goes to `RFrecv`. Use `RFSend` (1120), `RFrecv` (1152) or both and restart.
Each function takes one GPIO. These are digital pulse signals. Serial RF Bridge
commands and rolling codes are outside this driver.

| Command | Behavior |
| --- | --- |
| `RfSend 0x501014,24,1,10,350` | Data, bits, protocol, transmissions and pulse length in µs, separated by commas or spaces. Only Data is required. `0` selects a field's default. |
| `RfSend {"Data":"0x501014","Repeat":3}` | The same fields as JSON, with optional `Bits`, `Protocol`, `Repeat` and `Pulse`. |
| `RfProtocol` | List enabled receive protocols. Set a decimal or hex mask (bit 0 for 1, bit 1 for 2, bit 5 for 6), `A` for all or `0` for none. Bits of unsupported protocols are ignored. |
| `RfProtocol6 0` | Disable protocol 6. Use `1` to enable it. `OFF` and `ON` work as well. |
| `RfTimeOut 1000` | Ignore further reports for this many milliseconds, even for a different code. Range 10–65535, default 1000. |

Send nonzero decimal or hex data fitting 1–64 bits. Defaults are 24 bits, protocol 1,
ten transmissions and the protocol's pulse length. Select the row that matches
your remote's timing. Protocols 6 and 8 use inverted pulses.

| Protocol | Default pulse (µs) | Pulse range (µs) |
| --- | ---: | ---: |
| 1 (Princeton) | 350 | 100–700 |
| 2 | 650 | 220–700 |
| 4 | 380 | 367–700 |
| 5 | 500 | 158–700 |
| 6 (HT6P20B) | 450 | 100–700 |
| 8 | 320 | 100–700 |
| 17 | 500 | 100–700 |
| 26 | 385 | 130–700 |

A send accepts at most 20 transmissions, 150 ms per frame and 1.5 s total nominal
airtime. The application waits for the whole send before `Done`, about half a second
with the defaults. A sync gap of 15 ms or more leaves time for other work: then only
the first frame runs before `Done`, repeats run one per application pass and another
send returns `Busy` until the last one. Local RC reception resumes with a fresh
baseline. The mask and timeout persist in `/.newmota/rf.a` and `/.newmota/rf.b`,
including an empty mask. They have no effect on transmission. After a firmware
update, use `RfProtocol A` to include new protocols in a previously saved mask.

Reception needs a sync interval and at least eight bits. Use a repeating remote.
Protocols 1 and 17 differ only in the pulse lengths of ones and zeros. With both
enabled, a code of ones only, such as `0xFFFFFF`, is reported as protocol 1.
A non-retained report goes to `tele/<topic>/RESULT` or `tele/<topic>/RFRECEIVED` with
`SetOption4 1`. The Berry driver hook `rf_received(self, cmd, idx, payload)` receives
the same JSON on the next Berry poll. `SetOption28 1` selects decimal data.

```json
{"RfReceived":{"Data":"0x501014","Bits":24,"Protocol":1,"Pulse":350}}
```

## Alecto V2

`USE_RF_SENSOR` uses its own `RF Sensor` input (2400). Match the receiver to the
station's frequency and modulation. Alecto stations commonly use 868 MHz OOK.
`SensorDriver AlectoV2` (ID 27) reports a single outdoor station in StatusSNS and
SENSOR. A new report also requests an immediate sensor event. Temperature, humidity
and dew point use the usual sensor settings. Outdoor temperature stays separate
from the device's global temperature.

Both 80-bit and 88-bit frames carry wind and gust in km/h and rain in mm. The longer
frame adds compass direction. Wind uses Tasmota's 1.22 km/h per count pending
calibration. Rain starts at zero on boot or a station change, adds 0.30 mm per tip
and clears at local midnight with a valid clock. After 30 minutes without a fresh
report only the last local `RfReceived` timestamp remains, if known.

Both receivers need both-edge GPIO on ESP-IDF, Pico, AmebaD, BL616 or BL618DG.
Beken and BL602 support transmission only. Each open receiver allocates 512 bytes
for 256 durations. Loss of phase or overflow discards the partial capture. A pulse
outside the Alecto timing ends a frame, so most frames next to noise are still found.
The RF drivers have no hardware qualification yet.
