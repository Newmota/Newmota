# Berry webclient

The global `webclient()` class makes synchronous HTTP requests from Berry. It is
enabled by default in Wi-Fi application builds with Berry and can be disabled
with `features.USE_BERRY_WEBCLIENT: false`.

```berry
var client = webclient()
client.begin("http://device.local/api/status")
client.set_follow_redirects(true)
client.collect_headers("Content-Type")
if client.GET() == 200
  print(client.get_header("Content-Type"))
  print(client.get_string())
end
client.close()
```

| Method | Result |
| --- | --- |
| `begin(url)` | Validates and selects a URL with an IPv4 address or DNS hostname, and returns the client. The connection opens on the request. As in Tasmota, `user:password@` in the URL sets Basic credentials. |
| `GET()`, `POST(body)`, `PUT(body)`, `PATCH(body)`, `DELETE(body)` | Return the HTTP status code or a negative request error. Write methods accept strings or bytes, including an empty body. |
| `set_auth(username, password)`, `set_auth(base64)` | Set HTTP Basic credentials and return the client. `set_auth("")` clears them. |
| `set_useragent(value)` | Sets the User-Agent field and returns the client. An empty value restores `Newmota`. |
| `add_header(name, value[, first[, replace]])` | Adds a request field and returns nil. `addheader` is an alias. Inserting first defaults to false. Replacing the first field with the same name defaults to true. |
| `collect_headers(name, ...)`, `get_header(name)` | Select response fields to retain and read their values. Names are case insensitive. An absent value returns an empty string. `collect_headers()` without names clears the selection. |
| `set_follow_redirects(bool)` | Enables up to five redirects and returns the client. 302 and 303 use GET. 301, 307 and 308 are followed for GET. Cross-origin redirects drop custom headers and credentials. HTTPS-to-HTTP redirects are refused. |
| `set_timeouts([io_ms[, connect_ms]])` | Sets the I/O idle and DNS/TCP/TLS connection timeouts and returns the client. Both default to 2000 ms and accept 1..60000 ms; other values raise. The idle timeout counts while a request or read waits for data, not between calls. The Berry execution deadline still bounds a synchronous call. |
| `connected()`, `close()` | Check whether this client's response still owns the connection, or release it and clear response metadata. |
| `get_size()` | Returns the declared body length, or -1 when the server does not declare it. |
| `get_string()`, `get_bytes()` | Consume a response as a Berry string or bytes. The in-memory limit is 32,766 bytes, subject to the VM's bytes limit and available memory. Read failures raise a Berry exception. |
| `write_file(path)` | Consumes the response into an ordinary LittleFS file. Returns bytes written or a negative error. A complete response replaces the destination in one rename. |
| `webclient.url_encode(value)` | Returns a percent-encoded string using Tasmota's alphanumeric and equals-sign exceptions. |

All clients share one HTTP connection. An unread response keeps it until it is consumed,
`close()` is called, or another client sends a request, which ends the unread response
with -5. Requests use HTTP/1.1.
Responses support Content-Length, chunked framing, and connection-delimited bodies.
The client requests identity encoding by default and exposes any content encoding
the server returns as received. It bounds response headers to 8 KiB total and 1 KiB
per line, collects up to eight response fields, and accepts up to eight custom
request fields. The client owns framing fields, Host, Connection, and User-Agent.
Request errors include -1 for a connection failure, -2 for a send failure, -5 for a
read failure, -8 for invalid response framing, -11 for timeout (including a previous
connection that is still closing), -12 for TLS failure, and -14 for allocation failure.

## HTTPS

`USE_BERRY_WEBCLIENT_TLS` defaults on for Standard and Extended builds with a supported
hardware entropy source. It can be enabled in eligible Compact builds where the
firmware fits. The eligible targets are Wi-Fi ESP32 chips with an active native
Wi-Fi driver, Beken, Bouffalo, and RP2350. Wi-Fi ESP-Hosted, AmebaD, and RP2040
provide HTTP. This setting is independent of the WebUI's transport setting.

HTTPS uses TLS 1.2 with ECDHE and AES-128-GCM. By default it uses
[CA validation](../../../../README.md#ca-validation), which needs valid UTC. To use a certificate pin, call
`client.tls_pin_certificate(fingerprint)` with the server's SHA-256 leaf certificate
fingerprint in hex, with optional colon separators. The pin establishes the server's
identity, so obtain it through a trusted channel and update it when the certificate
changes. A mismatched pin fails the request. Use an empty string to return to CA validation.

```berry
var client = webclient()
client.tls_pin_certificate(my_certificate_sha256)
client.begin("https://device.local/assets/config")
if client.GET() == 200
  print(client.write_file("/config.json"))
end
client.close()
```
