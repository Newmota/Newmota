# Network

`NetworkService` owns the Wi-Fi station, its two SSID slots and the setup and recovery
SoftAP. `online()` is true while the station or Ethernet has an address; MQTT, NTP, wget,
Ping and the web server follow it, and the STATE `Wifi` block follows the station only.

## Saved networks and WifiConfig

With a saved network the station tries it again and again until it connects. A round tries both
SSID slots, and each attempt lasts 20 to 35 s: 20 s plus 0 to 15 s from the device ID, so that many
devices do not join in step. The ESP32-C5 takes at least 30 s, because a join on 5 GHz is slow. A
round that found nothing is followed by what `WifiConfig` says:

| `WifiConfig` | After a failed round |
| --- | --- |
| `0` | Restarts |
| `2` | Opens the setup access point for 3 minutes, then restarts. `1` and `3` are stored as `2` |
| `4` | Starts the next round; the default |
| `5` | Starts the next round and stays with the current SSID slot |
| `6` | Waits 3 minutes for commands on the serial console, then restarts |
| `7` | As `2`, but the page only restarts or resets the device and asks for no password |

The value is saved. `2` and `6` also start half a second after the command, which leaves time for
its reply; a working station connection stays up beside them where the chip can do both. Any
`WifiConfig` value sent while one of these modes or the first setup is active restarts the device.
Loading the page, its actions and uploads start the 3 minutes again; the background queries of an
open page do not.

- Without a saved network the setup access point opens at once and has no time limit.
- Six presses of a button, or of a shutter's buttons, and the Wi-Fi reset of a Tuya MCU run
  `WifiConfig 2`, unless `SetOption1 1` is set.
- After 100 attempts in a row that ended in a timeout the device restarts. An attempt that found no
  network with the SSID does not count, so a switched-off router causes no restart.
- ESP-IDF stops and starts the radio before each attempt that follows a failed one. The driver stays
  installed. The other platforms join again.
- While Ethernet has an address there is only the retry: no radio restart, access point or restart.
- Safeboot always behaves as with `WifiConfig 2`.

## ESP-Hosted on the ESP32-P4

The P4 has no radio. With `USE_ESP_HOSTED`, which the `wifi-hosted` chip capability turns
on for the P4 and P4X, ESP-IDF's Wi-Fi calls become RPCs to an ESP32-C6 running Espressif's
`network_adapter` firmware over SDIO, as in Tasmota. The pins default to the ESP32-P4
Function EV Board (CLK 18, CMD 19, D0–D3 14–17, reset 54); the template's `Hosted SDIO`
and `Hosted reset` functions replace them. The device ID comes from the P4's base MAC.

| Command | Action |
| --- | --- |
| `Hosted` | `{"Hosted":{"Host":..,"Hosted":..,"MCU":..,"Update":..}}`: library and companion versions, companion chip, update state |
| `HostedOta [url\|version]` | Downloads with `wget` and loads the image. Without an argument the URL is `OtaUrl` up to its last `/`, then `/coprocessor/network_adapter_<chip>.bin`; a version such as `v2.12.13` adds `/v2.12.13`. HTTPS and redirects as with [`wget`](../../core/command/README.md); the P4 environments turn `USE_WGET_TLS` on |
| `HostedLoad [file\|version]` | Loads `/coprocessor[/version]/network_adapter_<chip>.bin` or the given file from the filesystem |

A successful update restarts the device, since the companion reboots into its new firmware.

## Ethernet

`USE_ETHERNET` starts one wired interface after Wi-Fi. Pins follow Tasmota: for RMII PHYs
`ETH MDC` and `ETH MDIO` are the management bus and `ETH power` the PHY reset; for SPI
controllers `ETH MDC` is chip select (instance 1 on SPI bus 1, instance 2 on SPI bus 2),
`ETH MDIO` the interrupt (polled when absent) and `ETH power` the reset, with the bus's
`SPI clock`, `SPI MISO` and `SPI MOSI`. The interface is named `<hostname>-eth`.

While Ethernet has an address the setup and recovery SoftAP stays off, as in Tasmota. It
comes back when the wired link drops; a credential test started from the AP keeps it open
until the test ends.

| `EthType` | Chip | Interface |
| --- | --- | --- |
| 0 | LAN8720 | RMII |
| 1 | TLK110/IP101 | RMII |
| 2 | RTL8201 | RMII |
| 3 | DP83848 | RMII |
| 4 | DM9051 | SPI |
| 5 | KSZ8081 | RMII |
| 6 | KSZ8041 | RMII |
| 7 | JL1101 (generic 802.3 PHY) | RMII |
| 8 | W5500 | SPI |
| 9 | KSZ8851 | SPI |

RMII needs the chip's own MAC: ESP32, P4 and S31. `EthClockMode` selects the classic ESP32's
reference clock (0 GPIO0 in, 1 GPIO0 out, 2 GPIO16 out, 3 GPIO17 inverted out); the P4 and
S31 take their board default.

`EthSpiFreq` sets the highest SPI clock in MHz; 0 is the default of 20 MHz. The controller runs at the
nearest rate it has that is not faster, usually 80 MHz divided by a whole number, so 30 gives
26.7 MHz and everything from 40 up gives 40 MHz. The start log names the rate in whole MHz. The
controller's datasheet names its limit. On the classic ESP32, pins routed through the GPIO matrix can be read at
26.7 MHz at most. A faster clock is logged as an error there and Ethernet stays off until the value
is lowered. Clock, MISO and MOSI on GPIO 14, 12 and 13 for bus 1 or 18, 19 and 23 for bus 2 bypass the
matrix and have no such limit. On a shared bus each device keeps its own clock. None of this has been
tested on hardware.

| Command | Action |
| --- | --- |
| `Ethernet [0\|1]` | Turns the interface on or off and restarts |
| `EthType [0..9]`, `EthAddress [-1..31]`, `EthClockMode [0..3]` | PHY settings; `EthAddress -1` probes. Changes restart |
| `EthSpiFreq [0..63]` | Highest clock of an SPI controller in MHz, 0 = 20 MHz; no effect on RMII. Changes restart; any other value only shows the current one, as in Tasmota |
| `EthIPAddress`, `EthGateway`, `EthSubnetmask`, `EthDNSServer<1\|2> [a.b.c.d]` | Static IPv4, applied at once; `EthIPAddress 0.0.0.0` returns to DHCP. Configured DNS servers also replace those of a DHCP lease |

The interface counts as online only while its link is up and it has an address.
Settings live in the two slots `/.newmota/ethernet.a` and `ethernet.b`. StatusNET carries an `Ethernet` block while the
interface runs.
