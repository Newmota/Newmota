# Application web interface

Network-capable normal application images include one bounded HTTP or HTTPS service and an
embedded responsive page. Every profile uses HTTP by default; the ESP32-P4 and ESP32-S31
application environments set `USE_WEB_HTTPS: true`, and any application build on the five
platform families can select it. Safeboot always uses HTTP. The page reads device data from the
application APIs; it does not contain demo values for enabled controls. The build minifies
every embedded page before compressing it: comments and layout whitespace are removed, and
script and style bodies pass through `rjsmin` and `rcssmin`, which do not rename or rewrite
code; `pre` and `textarea` content stays verbatim. HTTPS builds embed Brotli, while HTTP-only
builds embed Gzip compressed at build time; the device serves the selected bytes verbatim and
performs no runtime compression. Recovery pages remain Gzip. Comments in `index.html` cost
nothing on the device.

The application `wget <HTTP-URL>` command excludes browser filesystem transfers and new
firmware uploads until its asynchronous download finishes. Existing browser uploads prevent
`wget` from starting. See the [command interface](../../core/command/README.md).

## Current interface

- The HTTP listener uses port 80 and the HTTPS listener uses port 443. It starts after station
  networking is ready or the recovery AP has a local address.
- An HTTPS build creates a device-unique P-256 key and self-signed certificate on first start
  and persists them at `/.newmota/web-identity.bin`. ESP, Beken and Bouffalo create them with
  BearSSL, AmebaD and Pico with the SDK's mbedTLS. The private key is protected from browser
  reads and mutations. Browsers warn because the certificate is not issued by a trusted CA.
  A damaged identity is regenerated and atomically replaced. Storage, generation, or TLS
  startup failures leave the listener unavailable; they do not fall back to HTTP.
- To create a new key, run `rm /.newmota/web-identity.bin` on the console and restart. Do this once on
  an ESP32-P4 whose key is older than its [boot-seeded generator](../../../platform/README.md#esp32-p4-random-numbers).
  Browsers then warn again.
- On ESP, Beken and Bouffalo the HTTPS server runs on BearSSL. It accepts TLS 1.2 with ECDHE on
  P-256, ECDSA and AES-128-GCM (`TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256`), which current browsers
  offer, and refuses everything else. Each connection uses about 22 KiB of heap, on ESP in PSRAM if
  the board has it. ESP keeps up to two connections and closes the one that was idle longest for a
  new one; Beken and Bouffalo serve one client at a time. A client that does not finish the
  handshake in about 12 seconds is disconnected.
- Select HTTPS on another environment, or disable it on ESP32-P4 and ESP32-S31, in a personal build:

  ```yaml
  name: home-s3-https
  inherit: esp32s3-qio-qspi
  features:
    USE_WEB_HTTPS: true
  ```

  An HTTP build omits the web TLS identity generator and TLS server.
  `crypto: none` is independent and does not disable the web server's TLS.
- `WebPassword <value>` provisions an 8..64-byte browser password through the physical
  console. `WebPassword 0` deliberately leaves the listener open. Password changes and
  settings resets invalidate existing sessions.
- `/api/state` supplies the small complete power snapshot, with
  `"shutters":[[first relay, percent, option bits],...]` when there are shutters; optional `/api/sensors` supplies
  the latest canonical sensor document, and `/api/sensors/readings` supplies current typed
  sensor values with display labels, units and, except for derived dew point, a `series` id.
  `/api/sensors/updates` supplies only sensors with new data, as StatusSNS members plus any
  dashboard-only fields: every received packet of a BLE device, or a changed value of a local
  driver, marks that sensor in the session's mask. `/api/sensors/updates/all` marks everything
  first, for a page that draws all sensors. An answer holds as many sensors as fit the response;
  `"more":true` says others are waiting and `"reset":true` asks the page to fetch everything
  again. `"heap"` is included about every 10 s. While Home or Info is open the page asks about
  four times a second, the next question only after the previous answer, and redraws only the
  sensors in the answer, so a failed request changes nothing. It shows every known BLE device,
  renders one card per sensor with its measurements as rows and `RSSI`, `Battery`, `LastSeen`
  and `NMT` in a small footer, and counts ages up by itself.
  `/api/sensors/history/<series>` returns that reading's last 24 hours as
  `{"step":<seconds>,"values":[...]}`, oldest first with `null` for gaps; the panel fetches one
  series at a time, each at most once a minute, and draws it under the measurement's row;
  footer fields fetch no history. The `series` id is a hash of sensor name and field.
  A reading whose unit the page cannot tell from the field name arrives as `{"v":<value>,"u":"<unit>"}`,
  with `"h":1` when it has a history.
  `/api/widgets/updates/<since>` answers what changed in the Berry widgets after revision
  `since`: every widget in display order with its markup and data revisions, the data changed
  since then (`"more":true` when not all of it fits), the revision to ask from next and a
  per-boot generation. `/api/widgets/markup/<id>` returns a widget's markup as text. Home asks
  every 250 ms while widgets change and once a second otherwise, fetches markup for at most two
  widgets per question, continues a partial answer after 250 ms, and shows them after the native cards. `POST /api/widgets/action` takes
  `id\nname\nvalue` from a widget control and queues it for the script (503 when eight are
  waiting). See the
  [widget module](berry/README.md). `/api/info`
  supplies the slower authenticated device
  metadata snapshot, `POST /api/filesystem/list` returns a bounded
  LittleFS directory page with each file's `modified` date (Unix seconds of the device's local time,
  left out when unknown), `POST /api/command` submits commands,
  `POST /api/console/command` submits a command and returns its timestamped result to the page
  that sent it,
  `POST /api/console/poll` reads bounded Web and Berry console histories, and
  `POST /api/berry/console` runs short raw source in the persistent Berry VM. Larger submissions
  use `POST /api/berry/console/begin`, sequential binary `POST /api/berry/console/chunk` requests,
  then `POST /api/berry/console/run`; `POST /api/berry/console/abort` discards an unfinished
  upload.
- With `USE_WEBCAM` or `USE_CSI_WEBCAM` and the camera configured, `/api/info` carries
  `"camera":true`, and `GET /api/camera` returns
  `{"stream","port","width","height","starts","sensor"}`. While `stream` is true, Home shows a
  card above the lights that embeds the camera's port-81 page (`frame-src *:81` in the CSP), or
  only links to it when the UI runs over HTTPS. A change of `starts`, the stream server's starts
  since boot, reloads the embedded page, and so does a page that did not load. BK7258 adds `session`;
  in session 2, H.264, its card only links to port 81. See the
  [camera driver](../../drivers/camera/README.md#stream-endpoint).
- With `USE_WEB_AUDIO` and an I2S output in the template, `/api/info` carries `"audio":true`,
  and Home shows an audio player card below the camera. `GET /api/audio` reports the command
  session that the `I2S*` commands share with the console and MQTT: `state` (`idle`, `running`,
  `ended`, `failed` with `result`), and while a session exists `source`, `record`, `codec`,
  `location`, `loop`, `paused`, `elapsed`, `rate` and `channels` (0 until playback has decoded
  its first frames), plus `station` and `title` from ICY metadata for webradio. `gain` and the
  compiled playback `codecs` are always present. The card has no route of its own for control:
  it sends `I2SPlayN`, `I2SLoopN`, `I2SWrN`, `I2SPause`, a bare `I2SPlay` to resume,
  `I2SStop` and `I2SGain` through `/api/command`. Starting while a session runs stops it first.
  The selector `N` comes from the codec choice, or from the extension (`.mp3`, `.aac`, and
  `.opus`/`.ogg`/`.webm` for Opus; a URL without one defaults to MP3). With
  `USE_WEB_FILESYSTEM`, the source field suggests the audio files in the flash root and the SD
  card root. The card polls once a second while a session runs and every 5 seconds otherwise,
  only while Home is shown. The feature is off by default and adds the card's page section.
- With [shutters](../../drivers/shutter/README.md), Home shows one card per shutter with open and
  close arrows, which stop a moving shutter, and a position slider. They send
  `ShutterPosition<n>` through `/api/command`. The relay grid omits their relays. The Beken page
  has the same controls.
- With PWM or WS2812 Light configured, Home shows one light card per Light endpoint above the
  relay and sensor cards, and the relay grid omits the `POWERn` indices those lights own.
  `GET /api/light` returns `{"Lights":[...]}` with each endpoint's `Kind` (`dimmer`, `ct`,
  `rgb`, `rgbw`, `rgbct`), power index, and state; `POST /api/light` takes `endpoint=<n>` plus
  any of `power`, `bri`, `hue`, `sat`, `ct`, `rgb`, or `channels` and returns the resulting
  endpoint. Values use the Berry `light` scale (`bri` and `sat` 0..255, `hue` 0..360, `ct`
  153..500). Cards choose controls by kind only: a dimmer, a dimmer with CT slider, or a colour
  wheel for hue and saturation with a dimmer, plus a white or CT slider for RGBW and RGBCW.
  A light that switches between white and colour, a TuyaMCU RGBW or RGBCW light with its mode
  data point mapped, also returns `Mode` (`white` or `color`), and its card gets Tasmota's
  light mode button, named after the mode it switches to: colour sends the wheel's hue and
  saturation (full saturation after white), white sends the CT on RGBCW and full white at the
  current brightness on RGBW. Like the other controls it switches the light on.
  The wheel is keyboard operable: left/right change hue, up/down change saturation. As with Tasmota's `Dimmer` and `Color`, a nonzero brightness or a colour/CT change
  switches the light on and brightness 0 switches it off; an off light shows brightness 0 and
  keeps its stored dimmer. The wheel always sends hue and saturation together, so white does
  not lose the selected hue. Updates are sent at most every 150 ms per light, latest value wins, and are
  never retried. Changes use the `WebGui` power source and reach `State` and MQTT like commands.
- Configuration → Module and Template edit GPIOs in Tasmota's two steps. Module selects a
  built-in module or the user template (0) and assigns functions to the pins that template
  marks `User`; Template edits the user template itself (name, base, flag, one function per
  slot, `User`, or none), shows its JSON for copy and paste, and can activate it as Module 0.
  `GET /api/gpio/catalog` returns the architecture, implemented functions
  (`[first, instances, requirements, name, role]`; the role is left out if the function has
  none, and is 0 if it may repeat), and modules; `GET /api/gpio` returns the selected module,
  the user template, and every pin as `[pin, slot, flags, capabilities, base, effective]`.
  Saving uses the validated `Module`, `GPIO {"GPIO":[...]}`, `Template`,
  and optional `Restart 1` commands; changes apply after restart. Functions a pin cannot
  support are not offered, reserved pins cannot be assigned, and duplicate functions, such as
  `Relay1` with `Relay_i1`, block saving, except `Output Hi`, `Output Low` and Option A values,
  which may repeat as in Tasmota.
- Configuration → Timer lists all 16 Tasmota timers with the global `Timers` switch and edits
  one timer at a time: active, mode (time of day, sunrise or sunset with a ± offset up to
  11:59), random window, weekdays, repeat, output, and action (off, on, toggle, Berry
  callback). A location card for `Latitude`, `Longitude`, and `Sunrise` appears when a timer
  uses sunrise or sunset, and a warning shows while the device clock is not synchronized,
  because timers fire only with valid time. `GET /api/timers` returns the switch,
  `TimeValid`, location, and every timer in Tasmota fields; saving sends one complete `TimerN` record, `TimerN 0`, `Timers`, and the
  solar commands. Unsaved edits are kept until saved or discarded. The Beken page has the same
  editor in compact English.
- Firmware Update shows the running version and build. "Update from URL" saves `OtaUrl` and
  starts `Upgrade 1`, then polls `Upgrade` once a second while that page is open and an update
  is active; platforms that download in Safeboot report the handoff and restart. "Upload
  firmware file" restarts into the Safeboot recovery page with `Restart 3`, where the file is
  uploaded. Once Safeboot answers, the page loads the recovery page; with unsaved drafts open it
  says so and waits until they are discarded or "Open recovery page" is clicked; the button also
  appears after the handoff and links to `http://<host>/` from an HTTPS page, because Safeboot
  serves plain HTTP only. The recovery page loads the application's page again once the
  application's bootstrap answers. The
  update-channel card has no backend yet and stays visibly unavailable.
- Requests use random session cookies, a separate CSRF token, Host/origin checks, and bounded
  headers, bodies, responses, and connection counts. Commands are never retried automatically.
- Enabled browser controls currently cover Wi-Fi slots 1 and 2, Wi-Fi scan/setup, relay commands, Light controls, Module and Template GPIO editors, timers, firmware URL update and Safeboot handoff,
  restart, MQTT configuration/topic previews/connection diagnostics, read-only device information, the LittleFS browser and text editor, the Web Console, and
  the Berry Console when Berry is present in the firmware. The filesystem browser lists entry
  names, types, and sizes, follows bounded continuation pages automatically, saves a file to the
  computer when its name is clicked, and provides per-file Edit, Rename and Delete actions plus
  Rename and Delete for directories. Directory deletion is limited to empty directories. Rename takes the new full path, so it also moves an entry within
  its volume (`POST /api/filesystem/rename` with `source\ndestination`); it refuses an existing
  target (409) and a directory moved into itself. Upload accepts multiple files, folder selection, and dropped files or
  folders where the browser supports directory traversal. Relative folder paths are preserved;
  empty folders are not transferred. The editor accepts UTF-8 text, supports new files and
  Save As, normalizes line endings on save, and confirms navigation with unsaved changes.
  Transfers show progress and support cancellation; interrupted writes preserve the existing file.
  Newmota internal settings files are protected from browser reads and mutations. With
  `USE_SDCARD` a mounted card appears as the `sd` folder in the same tree: the storage bar and
  `/api/info` (`"sd"`: mounted, available, used and total bytes) report the card while it is
  open, Information adds an SD card row, uploads stage in the card's own `/sd/.newmota`, and
  the card root and that staging folder cannot be deleted. The two console histories have
  separate inputs and output panes;
  bounded polling reads them together. Console command results reach the submitting page in
  the HTTP response and other pages through shared history without duplication at the sender.
  Berry `print()` output also reaches normal log sinks,
  while Tasmota-compatible `log(message, level)` writes to those sinks and returns nil. Shared
  command results also appear in the Web Console history. Panels whose APIs do not exist are
  visibly disabled.
- With `USE_BERRY_EXTENSIONS` (Standard and Extended), Tools has an Extensions tab next to the
  file browser. It lists every ID of the `Ext` command with its state (Running, Stopped,
  Disabled; a running extension whose file was renamed by hand shows both) and offers Start or Stop
  and Disable or Enable, and Remove after a confirmation. Each button sends
  `Ext start|stop|enable|disable|remove <id>` through `/api/command`. A rejected command or an
  `Error` from a command is shown, and the list reloads after each action. After a panic or
  watchdog reset, a line above the list names the extension `Ext` reports as `LastActive`: the one
  that was last active, not necessarily the cause.
  The tab uses only this existing route.
- The Web Console and Berry Console keep separate, page-local histories of the 20 most recent
  submitted inputs. Up/Down navigates history; Berry preserves normal caret movement inside
  multiline source and uses the keys at the source boundaries. Berry input accepts up to 64 KiB
  of UTF-8 source. Inputs above the 2 KiB request-body size transfer in sequential chunks into a
  temporary heap buffer, which is released after Berry compiles the source. Incomplete uploads
  expire after 30 seconds; source is never staged to LittleFS. It runs from its button,
  Ctrl/Command+Enter, or Enter on a trailing blank line. Web command bodies remain capped at 512
  bytes. This input history is separate from the bounded
  device output histories read by polling. The device keeps the last 8 lines of Berry output; a
  console error report takes at most 7 of them (the error message first, then the traceback)
  and ends with "(traceback truncated, full trace in the log)" when it is longer, so a long
  traceback never hides its error. The log keeps every line.

MQTT-enabled normal applications expose authenticated `GET /api/mqtt` and atomic form-encoded
`POST /api/mqtt`, with explicit password preservation, replacement, or clearing. Password reads
return only presence. `POST /api/mqtt/preview` resolves a complete draft without saving it;
`GET /api/mqtt/status` reports connection/test state and bounded counters. `POST /api/mqtt/test`
tests the saved, enabled plain broker through CONNECT and all subscription acknowledgements,
pauses MQTT command delivery during the trial, and restores the normal client afterward. The
shared stream cannot be borrowed while an update is active. Settings save success is separate
from broker connection success. MQTT forms use the existing bounded request mailbox; console
command limits remain unchanged. Both the generic localized page and Beken's compact English
page include these controls. The normal web transport is selected at build time and is never
silently downgraded.

The update work adds two role-specific surfaces. Network-capable Safeboot images serve a
compact recovery-only page from `/`; Newmota application users enter it with `Restart 3` and
reconnect after Safeboot starts. Beken embeds one compact platform-specific root `index.html`
with the generic page’s sidebar, responsive panels, and four theme palettes, plus Wi-Fi
configuration/onboarding for both credential slots, read-only device information, filesystem browsing/upload/editing, console, and the native RBL updater. Its Home tab shows the same
`/api/light` cards in a compact English form (colour wheel, dimmer, white or CT slider, and the
light mode button),
one relay switch per `POWERn` that no light owns, and sensor cards, the energy meter among
them, from `/api/sensors/readings`. With `USE_WEBCAM` it also
shows the [camera's](../../drivers/camera/README.md#stream-endpoint) stream and a card with its basic
settings. Its Configuration page
splits Wi-Fi, MQTT, Module, Template, and Timers into tabs, with compact Module and Template
GPIO editors on the same `/api/gpio` routes. Information and the filesystem browser show
LittleFS used, free, and total space from `/api/info`.
It retains a smaller English-only asset rather than embedding the complete generic page.
With Berry, Home also shows Berry widgets with their markup, data and controls. With
`USE_BERRY_EXTENSIONS`, which only Standard and Extended profiles carry,
Tools adds the same extension list with Start, Stop, Disable, Enable and Remove, and the same
`LastActive` line, as a section below the file browser. Its only charts
are `matrix` and, with `USE_MATTER`, `qr`; `w2`/`w3` widen a card, row spans and the update
highlight are left out. The build keeps only the page sections
whose features are on: `<!--#if USE_X-->` in markup and `/*#if USE_X*/` in scripts, closed by
`#endif` the same way, with `!USE_X` for the opposite; an unknown name or an unbalanced marker
fails the build. MQTT, timers, lights, energy, the RBL upload and the panels below follow their
features. The generic page uses the same markers; there only the audio card (`USE_WEB_AUDIO`),
its file suggestions (`USE_WEB_FILESYSTEM`) and the Extensions tab (`USE_BERRY_EXTENSIONS`)
are cut so far. Update
requests use sequential binary chunks capped at 1 KiB, with verification before activation.
The normal application login policy applies to Beken, including its existing open mode when
WebPassword is empty. Beken's compact root page uses the same filesystem listing and transfer routes. Safeboot follows the same login policy.
Beken updates keep LittleFS, because it lies outside the update area. These routes compile in
the five-family native matrix; end-to-end upload, reboot, and recovery behavior still needs
hardware qualification.

When no station credentials exist, Wi-Fi starts the open access point using the resolved
Newmota/MAC-derived hostname as its SSID. The shared identity resolver bounds that name to a
31-byte payload so the platform's 32-byte Wi-Fi SSID buffer retains its NUL terminator, matching
Tasmota's fixed hostname formatting. If a configured station
cannot connect, [`WifiConfig`](../network/README.md#saved-networks-and-wificonfig) decides whether
the same AP opens for recovery. With `WifiConfig 7` the page has only two buttons, which restart the
device or reset its configuration without a password; every other endpoint answers 403. With a stored
`WebPassword` the access point asks for the login first in every other case, also for the Wi-Fi
form, its status and the scan. The form keeps a stored password, so both pages hide that field
then. A first password from the form counts as soon as it is saved. Only the status then stays
readable without a login until the restart, so that the page can show the result. The onboarding
form can test candidate
credentials while keeping the AP available; credentials are committed only after association
and DHCP succeed. The setup page is `http://192.168.4.1`, or `https://192.168.4.1` when
`USE_WEB_HTTPS` is enabled. Captive-portal DNS
redirection is not provided.
The authenticated `/api/info` result reports the persisted `DeviceName` separately from the
runtime network hostname.

`GET /dl`, Tasmota's address, downloads a backup as a plain ustar archive
(`USE_WEB_BACKUP`). It needs the login cookie, but no CSRF token. `/dl?files=0` leaves out the user
files, any other option answers 400, and an active update or `wget` 409. The archive holds
`newmota-backup.txt` (firmware, chip, MAC, host name, date and what is missing),
`records/settings` with all passwords in readable form, one `records/<name>` for each other record,
and the files in flash below `files/`. Relay and light state and a pending update are not in the
settings record, unlike in Tasmota. Names in the root that start with a dot or with `_matter_`,
`/tlskey`, the SD card and empty folders are left out. File times are local time.

The other records are the sensor policy and what drivers and services store in `/.newmota`, also
with `files=0`. The class in their header alone decides: `local` ones such as the boot counts stay
out. Of a record in two files the newest intact one is taken as it is stored, without `.a` or `.b` in
the name. The line `Unusable records:` of the text file names those that are damaged or of newer
firmware. Before the first piece the energy totals, the counter values and the persistent data of
Berry are saved, so the archive has the current ones; `Totals and counts:` tells when that failed.


The body is chunked and written piece by piece into the response buffer, while the application goes
on between two pieces. A file that changes while it is sent, a path part above 100 characters, a new
`WebPassword` or a starting update ends the connection without the end mark, so the client sees an
incomplete download.

Both pages offer this download under Configuration, Backup. A link starts it, so the browser writes
the file straight to disk and shows whether it is complete; the page itself cannot see that. The page
first asks for the file list, or for the state when files are left out. An expired session therefore
shows the login. An active update shows as a message only when files are included, because only the
file list is refused then. Without files `/dl` itself answers 409: the page stays, and the browser
shows a failed download or, as WebKit does, saves the answer as `dl.json`.

During the download all other requests wait. The page asks for `/api/bootstrap` until it gets an
answer, which means that the device is free again. After about 3 minutes without one it goes on by
itself.

The same card, and the setup page of the access point, restore a backup on the same device or on
another one with the same chip. The page unpacks the archive itself, so the device never holds it.
It refuses an archive without its end blocks and with unsafe or double names, and does not offer the
names that `/dl` leaves out; the device refuses them too.

- `POST /api/restore/begin` with `check` or `write` answers `restore_id`, `chip`, the `free` bytes
  of the file system and whether the settings of the device are `damaged`. It answers 409 during an
  update, a `wget`, an upload or another restore, and all of these are refused during a restore.
- `POST /api/filesystem/upload/begin` takes the ID as third line after size and path. Then
  `records/<name>` is a path too. In a check a file is not stored: the answer tells whether it
  exists, and its size. `upload/chunk` and `upload/finish` work as for other uploads, also without
  `USE_WEB_FILESYSTEM`. A record is decoded in a check and stored in a
  write. For the settings `upload/finish` answers `defaults`, the numbers of the items that are not
  in the record. For another record it answers `skipped` when no driver in this firmware uses it or
  its format is another one, and an error when it is damaged, `local` or not the record that its name
  tells. Only the settings name their chip: a client must compare the line `Chip:` of the text file
  with `chip`, as pins and calibration of other records belong to it as well. A begin replaces an
  upload of the restore that is still open.
- `POST /api/restore/end` with the ID ends a check and restarts the device after a write. Without a
  request for 30 seconds the device does the same by itself.

With `write` the device saves its state, ends all scripts and locks the records in
`RecordFile::save()`, so that no save replaces what was restored. Commands that change a setting
then answer `Restore active`. Restored settings stay locked until the restart; without them the end
of the restore unlocks the records, and the restart saves the state as always. The page sends files
that start by themselves last (`autoexec.be`, `preinit.be`, `<id>.next`), then the other records and
at the end the settings. `<id>.next` and `<id>.next_` remove each other.

The settings are restored as a whole, except relay and light state and a pending update, which stay
those of the device; with other wiring the relays and lights get their defaults. A record without a
web password keeps the one of the device. A file or a record is replaced only when it has
arrived complete, so a power cut leaves the old or the new one; repeat the restore then.

Another record gets the next generation of the device. Its owner keeps its saves closed until the
restart, so live totals or a shutter position do not replace it, also when the backup has no
settings. Both pages restore energy totals and counter values unless their switch is off; newer ones
of the device are lost. The energy since the backup is unknown, so a meter with its own counter goes
on from its present reading. A shutter does not move by a restore: the device takes the position of
the backup for the real one until the shutter ran to an end or is calibrated, as in Tasmota.

The browser and serial command paths share the application command processor. The web page
uses the same canonical relay `STATE` payload that feeds the MQTT telemetry path, so the
firmware does not maintain a second dashboard-only device model.

Four panels are optional for small images; each is on by default with `USE_WEB`, and turning it
off removes both its routes and, on Beken, its part of the page:

- `USE_WEB_CONSOLE`: the Web and Berry consoles, `/api/console/*`, `/api/berry/console*` and the
  console history. `/api/command` stays, because the page saves settings through it.
- `USE_WEB_FILESYSTEM`: the file browser and editor, `/api/filesystem/*`.
- `USE_WEB_GPIO`: the Module and Template editors and `/api/gpio*`; it needs
  `USE_HARDWARE_COMMANDS`.
- `USE_WEB_BACKUP`: the backup download, `/dl`, and the restore, `/api/restore/*`.

The generic page is filtered only for the backup and still contains the other three panels.

## Platform handoff

ESP-IDF uses its HTTP server and Beken and Bouffalo use their lwIP socket APIs, all three with
BearSSL for HTTPS. AmebaD uses the native HTTPD library, and Pico uses raw lwIP or its altcp TLS layer
with the CYW43 lwIP lock. Native callbacks only perform bounded request handoff; settings, filesystem, relay, and command
work runs in the application loop. A response is one buffer or a firmware asset. The
application can also answer `more`, and gets the same request again for the next piece.

The normal application web slice is compile-tested across all five current platform
families. ESP32-S3, XH-CB3S/BK7238, BW16, and Pico 2 W have browser smoke evidence; those
tests predate the Beken RBL root page. The revised generic-style shell, Wi-Fi/dashboard
controls, and package size pass native builds for BK7231N and BK7238; browser validation of
the complete page and hardware qualification of the native RBL update path remain open. An
initial XH-CB3S/BK7238 Wi-Fi/UI hardware check on 2026-10-04 reported no regression.
BL602 has build and size evidence while hardware remains unavailable.

The Tasmota-style `OtaUrl` setting and `Upgrade 1` command start an asynchronous HTTP pull
through the selected native writer; querying `Upgrade` reports state and byte progress. The
first transport accepts a direct HTTP 200 response with `Content-Length`; redirects, chunked
transfer, and HTTPS are rejected. The URL-pull code compiles in the five-family native matrix;
exact-device update qualification remains open. Runtime compression selection and WebSockets
remain open. Console output uses bounded polling; streaming logs while a synchronous command is
running remains open.


## Energy readings

With `USE_ENERGY`, the selected meter is one more sensor: it shows one `ENERGY` card with
all its phases, through the same sensor routes as every other sensor and with no energy
route of its own. The rows follow Tasmota's web table: Voltage, Frequency, Current, Power,
PowerTotal, ApparentPower, ReactivePower, Factor, Today, Yesterday, Total and ExportActive,
and the ADE7880 adds CurrentNeutral.
Rows of the driver's own follow, each in its unit: the generic Modbus meter shows every user
field that has a GUI name and a first-phase register, as Tasmota's table does, and BL0939/BL0940 and BL0906 add
their chip Temperature. That copy does not feed the global temperature; the meter reports it itself.
A multi-phase meter numbers its fields per phase (`Power1`, `Power2`, …); a common voltage
or frequency appears once, and Today, Yesterday and Total are sums unless SetOption129 is
on. Values use `VoltRes`, `AmpRes`, `WattRes`, `EnergyRes` and `FreqRes`, which the other
sensors share; energy shows at most three decimals. Only power keeps a 24-hour history.
Missing or invalid measurements are left out, so an offline meter still shows its totals.
Configure the wiring in the normal Module/Template GPIO editor and apply it with explicit
`Restart 1`. See the [energy setup guide](../../drivers/energy/README.md).
