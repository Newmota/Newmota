# Optional Berry TCP tests

These files are optional, user-run tests and are not part of any firmware. `tcp.be` runs on the
device and `tcp_peer.py` on a PC in the same network, with Python 3.8 or later and no packages.

Put `tcp.be` on the device, for example through the `filesystem` list of a
[personal build](../../../../../../../user_config/README.md):

```yaml
filesystem:
  - source: src/app/services/berry/modules/tcp/tests/tcp.be
    target: /tcp.be
```

## Client cases

1. On the PC: `python3 tcp_peer.py`
2. In the Berry console, with the PC's address: `load('/tcp.be')`, then `tcp_test.run('192.168.1.10')`

Each case prints `PASS`, `FAIL` or `SKIP` with its time. The cases are an echo of 1, 1460 and
20480 bytes, a closed port, an unreachable host, an unknown name, a peer that sends 20000 bytes and
closes, `writebytes` followed by `close`, a peer that stops reading, an instance dropped while it
connects, the connection limit, a UDP echo and 200 connect and close cycles. The last line
compares the free heap.

## Server cases

1. In the Berry console: `load('/tcp.be')`, then `tcp_test.serve()`
2. On the PC, with the device's address: `python3 tcp_peer.py 192.168.1.50`
3. `tcp_test.stop()` closes the server.

The cases cover data, a close and a reset before the client is accepted, a client that closes its
own direction first, several clients, more clients than places, and a server that reopens its port
while an accepted connection stays in use.

## By hand

- Keep the web interface open and MQTT connected during both runs; both must stay usable.
- Turn the access point off during `tcp_test.serve()` with a client connected. The client's
  `connected()` must become `false` and new clients must be accepted once Wi-Fi is back.
- Run `newmota.gc()` and restart after both runs.
