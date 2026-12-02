"""PC side of tcp.be, using only the standard library.

Without an argument it serves the client cases (tcp_test.run) until interrupted. With the
address of a device that runs tcp_test.serve() it drives the server cases.
"""

from __future__ import annotations

import socket
import struct
import sys
import threading
import time

ECHO, BURST, SINK, STALL, CONTROL = 5900, 5901, 5902, 5903, 5904
SERVER = 8880
last_sink = "none"


def pattern(length: int) -> bytes:
    block = bytes((i * 7 + 3) & 0xFF for i in range(256))
    return (block * (length // 256 + 1))[:length]


def echo(client: socket.socket) -> None:
    while data := client.recv(4096):
        client.sendall(data)


def burst(client: socket.socket) -> None:
    client.sendall(pattern(20000))


def sink(client: socket.socket) -> None:
    global last_sink
    received = bytearray()
    try:
        while data := client.recv(4096):
            received += data
        end = "ok" if received == pattern(len(received)) else "corrupt"
    except ConnectionResetError:
        end = "reset"
    last_sink = f"{len(received)} {end}"
    print("sink:", last_sink)


def stall(client: socket.socket) -> None:
    time.sleep(10)


def control(client: socket.socket) -> None:
    client.recv(100)
    client.sendall(last_sink.encode())


def serve(port: int, handler) -> None:
    listener = socket.socket()
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    if handler is stall:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
    listener.bind(("", port))
    listener.listen(16)

    def run(client: socket.socket) -> None:
        with client:
            try:
                handler(client)
            except OSError as error:
                print(f"port {port}: {error}")

    while True:
        client, _ = listener.accept()
        threading.Thread(target=run, args=(client,), daemon=True).start()


def udp_echo() -> None:
    server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    server.bind(("", ECHO))
    while True:
        data, sender = server.recvfrom(2048)
        server.sendto(data, sender)


def serve_client_cases() -> None:
    for port, handler in (
        (ECHO, echo),
        (BURST, burst),
        (SINK, sink),
        (STALL, stall),
        (CONTROL, control),
    ):
        threading.Thread(target=serve, args=(port, handler), daemon=True).start()
    threading.Thread(target=udp_echo, daemon=True).start()
    print(f"listening on {ECHO}-{CONTROL}; stop with Ctrl-C")
    threading.Event().wait()


class Device:
    def __init__(self, address: str) -> None:
        self.address = address

    def connect(self) -> socket.socket:
        return socket.create_connection((self.address, SERVER), timeout=5)

    def read_all(self, connection: socket.socket) -> bytes:
        data = bytearray()
        while part := connection.recv(4096):
            data += part
        return bytes(data)

    def ask(self, command: bytes) -> str:
        with self.connect() as connection:
            connection.sendall(command)
            return connection.recv(100).decode()

    def count(self) -> int:
        time.sleep(0.5)
        return int(self.ask(b"Q"))

    def exchange(self, connection: socket.socket, data: bytes) -> bool:
        sender = threading.Thread(target=connection.sendall, args=(data,))
        sender.start()
        back = bytearray()
        while len(back) < len(data) and (part := connection.recv(4096)):
            back += part
        sender.join()
        return bytes(back) == data

    def echo_large(self) -> bool:
        with self.connect() as connection:
            connection.sendall(b"E")
            return self.exchange(connection, pattern(20000))

    def data_before_accept(self) -> bool:
        with self.connect() as connection:
            connection.sendall(b"E" + pattern(1000))
            return connection.recv(1000, socket.MSG_WAITALL) == pattern(1000)

    def half_close(self) -> bool:
        """Request and FIN arrive together; the reply must still come back."""

        with self.connect() as connection:
            connection.sendall(b"E" + pattern(1000))
            connection.shutdown(socket.SHUT_WR)
            return self.read_all(connection) == pattern(1000)

    def send_and_close(self) -> bool:
        self.count()
        with self.connect() as connection:
            connection.sendall(b"C" + pattern(5000))
        return self.count() == 5000

    def close_without_data(self) -> bool:
        for _ in range(10):
            self.connect().close()
            time.sleep(0.05)
        return self.echo_large()

    def reset_before_accept(self) -> bool:
        for _ in range(10):
            connection = self.connect()
            connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            connection.sendall(b"C123")
            connection.close()
            time.sleep(0.05)
        time.sleep(0.5)
        return self.echo_large()

    def parallel(self) -> bool:
        """Two clients at once must work on every target."""

        with self.connect() as first, self.connect() as second:
            for connection in (first, second):
                connection.sendall(b"E")
            return all(
                self.exchange(connection, pattern(5000)) for connection in (first, second, first)
            )

    def crowd(self) -> bool:
        """More clients than places: some may be refused, and the server must recover."""

        connections = []
        for _ in range(16):
            try:
                connections.append(socket.create_connection((self.address, SERVER), timeout=1))
            except OSError:
                break
        print(f"     {len(connections)} connections were completed")
        for connection in connections:
            connection.close()
        time.sleep(1)
        return self.echo_large()

    def reopen(self) -> bool:
        """The server closes and returns to its port; the old connection stays alive."""

        with self.connect() as old:
            old.sendall(b"E")
            if not self.exchange(old, b"before"):
                return False
            if self.ask(b"R") != "reopened":
                return False
            return self.echo_large() and self.exchange(old, b"after")


def drive_server_cases(address: str) -> int:
    device = Device(address)
    failures = 0
    for case in (
        device.echo_large,
        device.data_before_accept,
        device.half_close,
        device.send_and_close,
        device.close_without_data,
        device.reset_before_accept,
        device.parallel,
        device.crowd,
        device.reopen,
    ):
        try:
            passed = case()
            detail = ""
        except (OSError, ValueError) as error:
            passed, detail = False, f" {error}"
        failures += not passed
        print(f"{'PASS' if passed else 'FAIL'} {case.__name__}{detail}")
    return failures


if __name__ == "__main__":
    if len(sys.argv) > 2:
        sys.exit(__doc__)
    if len(sys.argv) == 2:
        sys.exit(1 if drive_server_cases(sys.argv[1]) else 0)
    try:
        serve_client_cases()
    except KeyboardInterrupt:
        pass
