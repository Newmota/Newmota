# Berry UDP

`USE_BERRY_UDP` provides the global `udp` class. It defaults on in Wi-Fi application builds
with Berry.
Use `#@ requires:USE_BERRY_UDP` in a driver file that is solidified or shipped in
the factory filesystem.

| Method | Result |
| --- | --- |
| `udp()` | Creates an instance. The socket opens on the first bind or send. |
| `begin(interface, port)` | Binds to a local address and returns `true` on success. Use `""` or `nil` for all local addresses and port `0` for an ephemeral port. |
| `begin_multicast(group, port)` | Binds the port and joins the group on one active interface, preferring the default interface. Returns `true` on success. |
| `send(host, port, payload)` | Sends a `bytes` datagram and returns `true` when lwIP accepts it. The first send can bind an ephemeral source port. |
| `send_multicast(payload)` | Sends a `bytes` datagram to the group and port selected by `begin_multicast`. Returns `true` when lwIP accepts it. |
| `read([buffer])` | Returns the next payload as `bytes`, or `nil` if none is pending. A supplied `bytes` buffer is resized and returned. |
| `close()` | Releases the socket and its group membership and returns `nil`. The instance can be used again. |

Sockets can share a port with each other and with Matter's mDNS, as with Arduino's
`WiFiUDP`. A unicast datagram reaches one of them. Broadcast and multicast datagrams
reach each of them, except on AmebaD, where one socket receives them.

A successful read updates `remote_ip` and `remote_port` with that datagram's sender.
Datagrams contain 1–1460 bytes. Each socket holds one unread datagram and drops arrivals
while that slot is occupied. Poll from a Berry callback to receive datagrams without
waiting for traffic.

Addresses can be numeric or resolved through the SDK's DNS configuration. A hostname
lookup waits up to one second. IPv6 and multicast depend on the target's lwIP configuration.
Joining a group needs an active interface with IPv4 IGMP or IPv6 MLD support. Call
`begin_multicast` again after the interface is replaced.

On Pico W and Pico 2 W, enabling `USE_BERRY_UDP` also enables IGMP. The current Bouffalo
Wi-Fi 6 SDK configuration for BL616 and BL618 provides IPv4 unicast. BL602 also provides
IPv4 multicast.
