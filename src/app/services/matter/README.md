# Matter

Work in progress, and not yet tested beyond a first commissioning. `USE_MATTER` builds on every family
with Wi-Fi except RP2040, which has no hardware entropy. Bouffalo (BL602, BL616, BL618DG), AmebaD
(BW16) and BK7258 build it but have not run it yet. AmebaD has no hardware entropy either and uses its SDK's own
generator, as Realtek's Matter port does; it has at most a 32-bit seed. Whether the image fits is decided by the image-size checks of
each build. Standard and Extended builds
select it where it runs, except on BK7258. Elsewhere, enable it in a
[user configuration](../../../../user_config/README.md):

```yaml
name: my-matter
inherit: esp32s3-qio-qspi
features:
  USE_MATTER: true
```

The Beken chips other than BK7258 have no commissioning over BLE and no bridge. An XH-CB3S (BK7238)
with the tiny web page was commissioned with `chip-tool` and Apple Home; no CB2S has been tested yet. Turn off `USE_MQTT`, or the image does not fit the
update area. Turning off `USE_WEB_CONSOLE`, `USE_WEB_FILESYSTEM` and `USE_BERRY_GPIO` gives a smaller
page and image. `USE_WEB_GPIO` stays on, so the Template tab can take
a pasted template JSON and the Module tab can assign its pins:

```yaml
name: plug-matter
inherit: cb2s-2m
features:
  USE_MATTER: true
  USE_MQTT: false
  USE_WEB_CONSOLE: false
  USE_WEB_FILESYSTEM: false
  USE_BERRY_GPIO: false
```

Then turn it on with `SetOption151 1` and restart; a classic ESP32 with `USE_BLE` restarts by itself.
After Wi-Fi connects, the log shows the pairing code and QR content. On a device without fabrics, the commissioning window stays open for 15 minutes.
The Matter card on the Home page shows the code and a QR code, drawn by the browser from the payload text,
while a window is open, and otherwise a button that opens one, which is also how another controller joins:

```berry
Br print(_matter.pairing_code())
Br _matter.open_basic_window(900)
```

Controllers see `DeviceName`, or the automatic hostname while it is still `Newmota`. A label written
by a controller takes over `NodeLabel` until the next restart. Set a build's default name with
`device_name`.

The passcode and discriminator are random and stored on first start. A personal build can fix them
instead. The code is then readable in the firmware image and the same on every device flashed with it:

```yaml
device_name: Kitchen
features:
  USE_MATTER:
    passcode: 20202021
    discriminator: 3840
```

Both settings are required. The build then prints the QR code, its payload and the pairing code
after the artifacts.

A device replaces its stored code at the next start when the build's differs, which takes a moment
once. Existing fabrics keep working. Going back to `USE_MATTER: true` keeps the stored code.

The node is built from the hardware at each start, in the order lights, relays, shutters, sensors:

- Each light becomes an on/off, dimmable, colour temperature or extended colour light, from what
  `light.get()` reports. Move, Step and "move to" commands with a transition time run on the stack's
  250 ms tick, or once a second for bridged lights, and `RemainingTime` shows what is left. An off
  light ignores level and colour commands unless `ExecuteIfOff` is set. Bridged lights can turn on
  with that bit set, because a Tasmota `Dimmer`, `CT` or `HSBColor` command does so unless
  `SetOption20` is on.
- `ColorMode` follows changes made outside Matter on local lights with both colour and white. In XY
  mode, a colour changed elsewhere stays in XY with the point worked out from the new colour. That
  includes the state a bridged light sends back, so its XY is not exactly what was commanded.
- Each remaining `POWER` becomes an on/off plug-in unit.
- With `USE_MATTER_SHUTTER`, on by default when Matter and shutters are built, each
  [shutter](../../drivers/shutter/README.md) becomes a Window Covering with lift, and tilt when it
  has slats. Its two relays get no endpoint of their own. Matter counts percent closed and always
  sees the real position, so `ShutterInvert` makes no difference. As in Tasmota, UpOrOpen and
  DownOrClose stop a shutter that moves.
- With `USE_MATTER_ENERGY`, on by default when Matter and an energy driver are built, an energy
  meter with one channel adds an Electrical Sensor to the first plug-in unit, or gets an endpoint
  of its own without relays. Power Topology names the whole node. Electrical Power Measurement
  reports voltage, current, active, apparent and reactive power, frequency and power factor as
  `ENERGY` shows them, read every 5 seconds and null while the meter has none. Electrical Energy
  Measurement reports the lifetime imported total, and the exported one when, at the start, the
  meter reports export, as `ENERGY` does with `ExportActive`, or has exported, read every minute, with a CumulativeEnergyMeasured event at most every 15 minutes.
  These are the meter's lifetime totals, which `EnergyTotal` does not change. A total that drops,
  as when a Berry driver sets lower totals, sets `CumulativeEnergyReset`: the system time of the
  reset until the next restart, and its epoch time with valid time, kept in the Matter store.
  Tasmota has no energy totals in Matter. Meters with more channels are left out until hardware
  decides how they map onto endpoints.
- Each temperature, humidity, pressure and illuminance value in `Status 10` becomes a sensor, unless
  a script gave it its own unit, read when a sensor reports a new value, at most every 2 seconds. A
  sensor that appears after the start waits for the next restart.
- A board with none of these gets one virtual on/off output, to test commissioning.

A controller knows an endpoint by its number only. So each endpoint keeps its number by name in the Matter
store, also while it is missing, and no number is given a second time: `relay2`, a sensor's name, or for a
bridged device its topic with the output. Adding or removing a remote or an output moves no other one. A
changed topic makes new endpoints. Number 1 is the bridge's aggregator, also in builds without a bridge;
everything else starts at 2.

Relays and lights changed outside Matter reach controllers on the next 250 ms tick. The tick compares
the change counter of the power owner and runs no command while it stands still. Bridged devices
are followed when their state message arrives.

With `USE_BLE` and `USE_MATTER_BLE`, a device without fabrics and without Wi-Fi also advertises for
BLE commissioning, 20 seconds after the start and until the window closes. A running BLE stack is
left to `SetOption115`: with it off, commissioning starts the stack and stops it afterwards. A Berry
script must not use `BLE` connection callbacks while commissioning runs. Wi-Fi credentials from the
commissioner stay in RAM until commissioning completes. If the fail-safe expires after a tested
network, the device restarts and returns to its stored state. AP onboarding stays available, and
whichever finishes first wins. When BLE commissioning wins, the SoftAP stops.

With `USE_MATTER_BRIDGE`, remote Tasmota devices appear as bridged endpoints over MQTT. Up to seven
remotes are configured from the console and take effect at the next restart:

```berry
Br _matter.bridge.discover(true)            # Listens to tasmota/discovery/#
Br print(_matter.bridge.discovered.keys())  # Discovered device ids, a few seconds later
Br _matter.bridge.add_discovered("<id>")    # Relays, lights, shutters and sensors from its discovery data
Br _matter.bridge.discover(false)
Br _matter.bridge.add("topic", [{'type': 'relay', 'relay': 1}]) # Without discovery
Br _matter.bridge.remove("topic")
```

Newmota publishes Home Assistant discovery, not Tasmota discovery, so Newmota remotes need `add`.
A shutter is `{'type': 'shutter', 'shutter': 1}`, with `'invert': 1` for a remote with `ShutterInvert`
and `'tilt': [-90, 90]` for slats. It needs `USE_MATTER_SHUTTER`. Commands fail while a remote
is unreachable or has not answered live since the last link change. An MQTT publication above the
packet limit is now skipped with a log line, instead of ending the session.

Removing the device from a controller removes only that controller's fabric. A controller that added
two fabrics leaves the other one on the device, and the window stays closed until opened from the card.

The device uses the test attestation certificate (vendor `0xFFF1`), so controllers show it as
uncertified.

## Commands

| Command | Effect |
| --- | --- |
| `MtrInfo` | Fabrics, endpoints with device types, window and, while it is open, the codes |
| `MtrJoin` | `1` opens a commissioning window, `0` closes it, no argument queries |
| `MtrReset 1` | Removes every fabric, which forgets all controllers, and opens a window |

The Matter card offers the same removal; its button needs a second press. `MtrUpdate` of Tasmota does not
exist yet. Commands answer only while the stack runs, otherwise with `{"<command>":"Off"}`.

## TCP and the camera

Not yet tested against a controller. `USE_MATTER_TCP` (ESP-IDF and BK7258) adds Matter's TCP transport on port
5540 for large messages, which the camera's commands need. Each message travels after its 4-byte
length, up to 32000 bytes, because Berry `bytes` stop at 32 KiB. TCP carries no MRP. A session
established over TCP ends when its connection closes and is not stored. DNS-SD then announces
`T=6`, TCP client and server.

There are four connections. One without a session closes after 60 seconds, and one that does not get
through after 10 seconds. With a session it stays open however long it is idle; keepalive probes find a
peer that has vanished. Each holds at most two messages of the largest size to send, and a command or
report beyond that waits or fails.

The same feature lets the device send commands to a controller. A command that needs TCP uses a
TCP session of that node. If there is none, the device opens a TCP connection to the address and
port of the session the request came from, and runs CASE as the initiator there. That port is a
guess that holds for SDK controllers, which listen for TCP on their UDP port. A request that gets
no answer within 30 seconds fails.

`USE_MATTER_CAMERA` selects `USE_MATTER_TCP`, the camera, `USE_NTP` and `USE_AUDIO_OPUS`, since Matter audio
is Opus or AAC, never G.711. The camera is `USE_CSI_WEBCAM` on the ESP32-P4 and `USE_WEBCAM` on the
[BK7258](../../drivers/camera/README.md#webrtc-on-the-bk7258). It adds a Camera endpoint
(0x0142) with Camera AV Stream Management (audio, video and snapshot), Camera AV Settings User
Level Management with digital PTZ, and the WebRTC Transport Provider, and lists the WebRTC
Transport Requestor as its client cluster.

- One encoder serves everyone, so each allocation answers with the stream already allocated of
  its kind. Video takes H.264 and a resolution range around the camera's current mode; audio
  takes Opus, mono and 16 bits at 8 or 48 kHz (the microphone runs at 8 kHz, Opus on a 48 kHz
  clock); snapshots take JPEG. Allocations are stored in the
  Matter store.
- `CaptureSnapshot` sends one JPEG frame. A frame larger than the session carries, which means
  any real image over UDP, answers `ResourceExhausted`. The BK7258 has no JPEG while it makes H.264, so in
  `WcSession 2` and `3` the command answers `InvalidInState`. The Camera device type requires snapshots;
  `SnapshotCapabilities` says that they need the encoder, and `MaxConcurrentEncoders` is 1.
- Resolution and frame rate are those the camera runs at now. The BK7258 also gives the bit rates its
  encoder reaches in that mode.
- `MicrophoneMuted` and the microphone's volume are stored, but do not change the sound yet.
- `ProvideOffer` and `SolicitOffer` need `WcSession 3`. For `ProvideOffer` the driver answers,
  the device replies with the session, and then it invokes `Answer` on the controller's
  requestor endpoint. For `SolicitOffer` the driver makes an offer with `setup:actpass`, which
  goes to the requestor as `Offer`; `ProvideAnswer` then needs `setup:active`, because the device
  runs only the DTLS server. The driver serves one peer, so a new session ends the earlier one
  with `End` (`Replaced`). A viewer in the browser takes the driver over as well; the device sees that
  within a second and sends the same `End`, or one with `Unknown` when the camera has stopped.
- `ProvideICECandidates` is accepted and ignored, since the ICE-lite host learns its peer from
  STUN. `EndSession` ends the session and its media. So do the removal of its fabric and a fail-safe
  that expires before commissioning is complete.
- Digital PTZ is there with a CSI camera only. It moves the sensor window, as `WcPan` and `WcTilt` do; see
  [pan and tilt](../../drivers/camera/README.md#pan-and-tilt). `VideoSensorParams` gives the
  whole sensor array, and viewports are rectangles in its pixels. One window serves every
  stream, so `DPTZStreams` lists each allocated video stream with the same viewport, and
  `DPTZSetViewport`, `DPTZRelativeMove` and a write of the `Viewport` attribute all move it.
  The camera crops and has no scaler: a viewport keeps the window's size, and another size or
  a `ZoomDelta` is a `ConstraintError`. A relative move stops at the sensor's edges. Moves made
  outside Matter are reported within a second.
- Media stays LAN only: an ICE-lite agent has host candidates only, so the `ICEServers` of a
  request are ignored, and a viewer outside the LAN needs full ICE with TURN, which the driver
  does not have.

### Power, time and TLS on the root endpoint

A node with a Camera endpoint must also have Power Source, Time Synchronization, as server and client, TLS
Certificate Management and TLS Client Management on its root endpoint. They exist only in builds with
`USE_MATTER_CAMERA` and only when a camera was found at the start. Not yet tested against a controller.

Power Source is one wired DC supply for all endpoints, always active. Newmota does not know about
batteries. Other nodes do not need the cluster and do not have it.

Time Synchronization (time zone, NTP client and time sync client) works on the clock the rest of the
firmware uses:

- UTC: `Time <epoch>`, NTP and GPS outrank Matter, since they are at least as exact and a controller
  cannot know about them. `SetUTCTime` sets the clock while none of them has, also over an RTC, and
  answers `TimeNotAccepted` otherwise. A later NTP or GPS sample takes over. `StatusTIM.Source` then
  shows `matter`. Granularity is seconds at best, and minutes for an RTC.
- Local time: the last one set decides. A zone and DST table from a controller apply to the whole
  device, until `Timezone`, `TimeStd` or `TimeDst` is set. While the controller's DST table is empty
  or expired, Matter's local time is null and the device keeps its own settings. Without a controller's
  zone, the attributes show the device's own offsets as they apply now. One zone and four DST entries
  fit; there is no time zone database.
- `DefaultNTP` is one more server, tried after `NtpServer1` to `3`. It may be an IPv6 address.
- A trusted time source is asked once a minute until it answers and then hourly, while no better source
  set the clock. The device only uses a session that node already has, because it cannot look up other
  nodes yet.
- The settings are written to flash by their commands only. An expired DST entry is dropped from memory
  and filtered again after a restart.

The TLS clusters store what a controller provisions: per fabric 5 root certificates, 2 client
certificates with a P-256 key made on the device, and 5 endpoints. **Nothing uses them yet.** Their
consumer in Matter is Push AV Stream Transport, which Newmota does not have.

- All their commands need a TCP session and answer `InvalidTransportType` over UDP. The certificate
  lists hold the certificates over TCP when all fit one message, and only their ids otherwise.
- A certificate must be X.509, and valid now once the clock is set. No chain or signature is checked;
  that is for the later TLS connection. A client certificate must match the key of its request.
- A client certificate with its intermediates may have 31000 bytes, since one message has to carry it.
- Each record is written when a command changes it and removed with its fabric, also when the fail-safe
  undoes the fabric. No command or attribute returns a private key.

## Access control

Every read, write, command and event is checked against the access control list of the fabric, with the
privileges of the Matter data model. `AddNOC` gives the first administrator the only entry. There is no
switch to turn the checks off. A refused write or command logs `MTR: Access denied`.

- Certificates of a controller must lead to the root of its fabric: the signatures, that an intermediate
  certificate is an authority, and the fabric id. A failure logs `MTR: NOC chain validation failed` and
  ends the handshake. Validity periods are not checked, because the device may not know the time.
  `connectedhomeip` does the same by default.
- A new list takes effect after its last message and only when it was saved. Until then, and after any
  error, the old list applies.
- A commissioner on a PASE session is administrator without an entry. The session ends with the
  commissioning: when it completes, when the fail-safe ends or expires, and when the window is closed by
  hand. Only one commissioner can be connected at a time.
- Who armed the fail-safe owns it, for 15 minutes at most; other controllers get `BusyWithOtherAdmin`.
  `AddNOC` hands it to the new fabric. A fabric that is already there answers `FabricConflict`. When the
  fail-safe undoes an `UpdateNOC`, all sessions of that fabric end.

## Structure

Bytes from the network before authentication, and anything done per packet, are native and bounded:

- `matter_wire`: frame, exchange and TLV decoding, covered by `make test-host`.
- `matter_stack`: sessions, replay windows, AES-CCM, retransmission and acknowledgements. `make test-crypto` runs it with
  `platform/lwip/matter_tcp` against a peer that fails.
- `matter_dns_sd`: the DNS-SD responder.
- `matter_btp` and `matter_ble`: BLE commissioning, with BTP's rules covered by `make test-host`.
- `matter_cert`: rebuilds the signed part of a certificate, checked against an X.509 encoder.
- `matter_x509`: decodes the certificates a controller provisions, with BearSSL, and checks the names
  of NTP servers. `make test-host` covers it, and runs the Berry clusters of the camera's root endpoint.
- `platform/lwip/matter_udp`: IPv6 sockets and the DNS-SD multicast group.

Everything above is solidified Berry in `berry/embedded/`. It never sees raw frames, and it parses
TLV only through the bounded `matter.tlv()`: 128 items before authentication and 600 after it, enough for
every path that fits a datagram. In the result, structures and lists are maps by tag,
arrays are lists, and 8-byte integers stay little-endian `bytes` because Berry has no 64-bit integer.

Fabrics, the device identity, CASE sessions with their subscriptions, and what a controller provisions
for TLS, with the private keys, are stored in `/.newmota/matter/`, unencrypted. The web file manager
does not open that directory. A controller therefore carries on after a restart without a new
handshake, and each resumed subscription gets a full report as soon as the network is up. Saving
happens once per fabric at the start, when a session or subscription changes, and about every 2000
messages.

Up to 15 subscriptions run at a time, enough for three on each of five fabrics, and four reports. A
subscription beyond that is refused with `ResourceExhausted`. A report that finds no room is sent as
soon as there is some, and changes meanwhile go into the next one. A subscription ends when its client does not acknowledge or answer a report within 30 seconds; others of that client stay. A
handshake may take 30 seconds, whoever began it. `make test-host` covers this.

A send counter must never repeat under the same key. So each record holds a limit for it, the session
sends nothing from that limit on until a higher one is saved, and a restored session starts at the
limit. When saving fails, the old limit stays. A controller's messages from after the last save can be
replayed once after a restart; older ones are refused.

## Solidified Berry

Berry sources in `berry/embedded/` compile into flash at build time. They use no heap until a
script names their class. To add one, list it in `SOLIDIFIED_SOURCES` in `tools/newmota/berry.py`,
mark each class with `#@ solidify:<class>,weak`, include `solidified_<stem>.h` in
`berry/matter_classes.c`, and add the class to `MATTER_CLASSES` in `berry/matter_module.cpp`. A class
behind a feature goes into `MATTER_OPTIONAL_CLASSES` with that feature instead. In a build without the
feature `matter.<class>` is `nil`, so code outside the feature checks before it uses the class.
