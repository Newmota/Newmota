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
