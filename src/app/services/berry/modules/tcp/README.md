# Berry TCP

`USE_BERRY_TCP` provides the global classes `tcpclientasync` and `tcpserver`. It defaults on
for Standard and Extended builds with Wi-Fi and Berry, and off for Compact builds. Turn it on there
with `features.USE_BERRY_TCP: true`.
Use `#@ requires:USE_BERRY_TCP` in a driver file that is solidified or shipped in
the factory filesystem.

## `tcpclientasync`

| Method | Result |
| --- | --- |
| `tcpclientasync()` | Creates a closed instance. It can connect again after `close()`. |
| `connect(address, port)` | Closes a previous connection and starts a new one. Returns `true` if the attempt started, `false` for a bad port, an unknown host, a missing route or when no connection is free. |
| `connect(address, port, timeout_ms)` | Also waits for the connection. Returns `true` only when it is open; on refusal or timeout it closes and returns `false`. |
| `connected()` | `nil` while connecting, `true` while the connection is open or received bytes are unread, otherwise `false`. |
| `available()` | Number of bytes that can be read now. |
| `listening()` | `true` when `write` accepts at least one byte. |
| `write(data[, offset[, length]])` | Sends `bytes` or a string and returns how many bytes were accepted: possibly fewer than given, or 0. |
| `writebytes(data)` | Sends everything and returns `true`. On a disconnect, or when nothing is accepted for 2 seconds, it returns `false`; in the second case it also resets the connection. |
| `read([max])`, `readbytes([max])` | Returns pending data as a string or `bytes`, empty if there is none. One call returns at most two full segments (2920 bytes, 2880 on ESP); call it again for more. |
| `set_nowait(bool)` | Turns Nagle's algorithm off or on and returns `nil`. |
| `info()` | Map with `connected`, `available`, `listening`, `local_addr`, `local_port`, `remote_addr` and `remote_port`. A closed connection has only `connected`. |
| `close()` | Closes the connection and returns `nil`. Queued output is still delivered for up to 20 seconds. |

Wrong argument types raise `type_error` and a timeout below 1 raises `value_error`. Network
failures never raise. A hostname lookup waits up to one second. The 4-second Berry deadline also
ends `connect` with a timeout and `writebytes`.

```berry
def ask(host, port, request)
  var tcp = tcpclientasync()
  var reply = ""
  if tcp.connect(host, port, 1000) && tcp.writebytes(request)
    var stop = newmota.millis(1000)
    while tcp.connected() && reply == "" && !newmota.time_reached(stop)
      reply = tcp.read()
      if reply == "" newmota.delay(10) end
    end
  end
  tcp.close()
  return reply
end
```

## `tcpserver`

| Method | Result |
| --- | --- |
| `tcpserver(port)` | Listens on all local addresses. Raises `value_error` for a bad port and `network_error` if the port is in use, no listener is free or the network has not started. |
| `hasclient()` | `true` when a client can be accepted. |
| `acceptasync()` | Returns the next client as a connected `tcpclientasync`, with Nagle's algorithm off. Raises `internal_error` without a client, so call `hasclient()` first. |
| `close()` | Stops listening and returns `nil`. Clients that were not accepted are reset; accepted ones stay open. |

A closed server cannot listen again; create a new `tcpserver`, also on the same port.

```berry
var server = tcpserver(8888)
var clients = []

def poll()
  while server.hasclient()
    clients.push(server.acceptasync())
  end
  var i = 0
  while i < size(clients)
    var client = clients[i]
    if client.available()
      client.write(client.readbytes())         # echo
    end
    if client.connected()
      i += 1
    else
      client.close()
      clients.remove(i)
    end
  end
  newmota.set_timer(20, poll)
end
poll()
```

## Limits

| Limit | ESP | Other chips |
| --- | --- | --- |
| Open connections, outgoing and accepted together | 6 | 4 |
| Connected clients waiting for `acceptasync()`, all servers together | 4 | 2 |
| Servers | 3 | 3 |

The limits keep lwIP connections free for the web server, MQTT and `webclient`. If lwIP still
runs out, script connections give way and never close one of another service. `hasclient()`
stays `false` while no connection is free. Further clients are reset; on ESP and Beken, lwIP
first ignores them until a place is free, so that they try again.

An open connection uses about 3 KB of heap for received data, and lwIP memory for up to four
unsent segments. On chips where lwIP has its own heap, scripts use at most half of it for output.
A client that sends data before it is accepted loses none of it. A client that disappears without
closing is noticed after about 2.5 minutes of silence, on Pico after about 12.

[`tests/`](tests/README.md) has a device script and a PC peer.
