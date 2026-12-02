/*
  tcp_module.cpp - global Berry TCP classes for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file tcp_module.cpp
 * @brief Binds Tasmota's nonblocking TCP client and server interfaces to the portable sockets.
 */
#include "services/berry/modules/tcp/tcp_module.h"

#include "newmota/platform/platform.h"
#include "newmota/platform/tcp_socket.h"
#include "services/berry/berry_service.h"

extern "C" {
#include "be_object.h"
#include "berry.h"
}

#include <algorithm>
#include <cstring>
#include <new>
#include <string_view>
#include <utility>

namespace newmota {
namespace {

constexpr std::uint32_t kPollMilliseconds = 5U;
constexpr std::uint32_t kWriteStallMilliseconds = 2000U;

/** @brief Native half of a tcpclientasync instance. */
struct Client {
    platform::TcpSocket* socket{};

    void close() { platform::tcp_socket_close(socket); }

    /** @brief Reads the state, and releases a finished connection once its data has been read. */
    [[nodiscard]] platform::TcpSocketStatus refresh() {
        const auto status = platform::tcp_socket_status(socket);
        if (!status.connecting && !status.connected)
            close();
        return status;
    }
};

/** @brief Native half of a tcpserver instance. */
struct Server {
    platform::TcpListener* listener{};
    platform::TcpSocket* next{}; // announced by hasclient(), so acceptasync() cannot miss it

    void close() {
        platform::tcp_listener_close(listener);
        platform::tcp_socket_close(next);
    }

    [[nodiscard]] bool fetch() {
        if (next == nullptr)
            next = platform::tcp_listener_accept(listener);
        return next != nullptr;
    }
};

/** @brief Releases native resources even if a derived Berry class overrides deinit. */
template <typename T> int Destroy(bvm* const vm) {
    auto* const value = static_cast<T*>(be_tocomptr(vm, 1));
    if (value != nullptr)
        value->close();
    delete value;
    be_return_nil(vm);
}

/** @brief Returns the native half of an instance, or null before its init has run. */
template <typename T> T* find(bvm* const vm, const int index) {
    be_getmember(vm, index, ".p");
    const auto* const object =
        be_iscomobj(vm, -1) ? static_cast<bcommomobj*>(var_toobj(be_indexof(vm, -1))) : nullptr;
    be_pop(vm, 1);
    return object != nullptr && object->destroy == Destroy<T> ? static_cast<T*>(object->data)
                                                              : nullptr;
}

template <typename T> T& self(bvm* const vm) {
    auto* const value = find<T>(vm, 1);
    if (value == nullptr)
        be_raise(vm, "value_error", "TCP instance is not initialized");
    return *value;
}

template <typename T> T& create(bvm* const vm) {
    // Let Berry allocate and root the GC object before allocating the native half.
    be_newcomobj(vm, nullptr, Destroy<T>);
    auto* const value = new (std::nothrow) T;
    if (value == nullptr)
        be_raise(vm, "memory_error", "TCP allocation failed");
    static_cast<bcommomobj*>(var_toobj(be_indexof(vm, -1)))->data = value;
    be_setmember(vm, 1, ".p");
    return *value;
}

template <typename T> int Close(bvm* const vm) {
    if (auto* const value = find<T>(vm, 1))
        value->close();
    be_return_nil(vm);
}

int ClientInit(bvm* const vm) {
    (void)create<Client>(vm);
    be_return_nil(vm);
}

/** @brief Waits for a started connection and closes it when the time is over. */
bool wait_connected(Client& client, const std::uint32_t timeout) {
    const auto started = platform::monotonic_milliseconds();
    for (;;) {
        const auto status = client.refresh();
        if (!status.connecting)
            return status.connected;
        if (platform::monotonic_milliseconds() - started >= timeout ||
            berry_execution_deadline_reached()) {
            client.close();
            return false;
        }
        platform::sleep_for_milliseconds(kPollMilliseconds);
    }
}

int Connect(bvm* const vm) {
    const int top = be_top(vm);
    if (top < 3 || top > 4 || !be_isstring(vm, 2) || !be_isint(vm, 3) ||
        (top == 4 && !be_isint(vm, 4)))
        be_raise(vm, "type_error", "connect(address, port[, timeout_ms])");
    if (top == 4 && be_toint(vm, 4) < 1)
        be_raise(vm, "value_error", "timeout_ms must be at least 1");
    auto& client = self<Client>(vm);
    const char* const host = be_tostring(vm, 2);
    const bint port = be_toint(vm, 3);
    client.close();
    be_pushbool(vm,
        port > 0 && port <= UINT16_MAX &&
            std::memchr(host, '\0', static_cast<std::size_t>(be_strlen(vm, 2))) == nullptr &&
            platform::tcp_socket_connect(client.socket, host, static_cast<std::uint16_t>(port)) &&
            (top == 3 || wait_connected(client, static_cast<std::uint32_t>(be_toint(vm, 4)))));
    be_return(vm);
}

void push_connected(bvm* const vm, const platform::TcpSocketStatus& status) {
    if (status.connecting)
        be_pushnil(vm);
    else
        be_pushbool(vm, status.connected);
}

int Connected(bvm* const vm) {
    push_connected(vm, self<Client>(vm).refresh());
    be_return(vm);
}

int Available(bvm* const vm) {
    be_pushint(vm, static_cast<bint>(self<Client>(vm).refresh().available));
    be_return(vm);
}

int Listening(bvm* const vm) {
    be_pushbool(vm, self<Client>(vm).refresh().writable);
    be_return(vm);
}

int SetNoWait(bvm* const vm) {
    if (be_top(vm) != 2 || !be_isbool(vm, 2))
        be_raise(vm, "type_error", "set_nowait(bool)");
    platform::tcp_socket_set_nodelay(self<Client>(vm).socket, be_tobool(vm, 2));
    be_return_nil(vm);
}

/** @brief Views a string, including NUL bytes, or a bytes argument. */
std::string_view payload(bvm* const vm, const char* const usage) {
    if (be_top(vm) >= 2 && be_isstring(vm, 2))
        return {be_tostring(vm, 2), static_cast<std::size_t>(be_strlen(vm, 2))};
    if (be_top(vm) < 2 || !be_isbytes(vm, 2))
        be_raise(vm, "type_error", usage);
    std::size_t size{};
    const auto* const data = static_cast<const char*>(be_tobytes(vm, 2, &size));
    return {data, size};
}

/** @brief Sends what fits now. As in Tasmota, offset and length are clamped to the data.
 *
 * Sending never releases the connection, so a reply still reaches a client that closed its own
 * direction after the request.
 */
int Write(bvm* const vm) {
    auto data = payload(vm, "write(bytes or string[, offset[, length]])");
    const int top = be_top(vm);
    if (top >= 3 && be_isint(vm, 3) && be_toint(vm, 3) > 0)
        data.remove_prefix(std::min(data.size(), static_cast<std::size_t>(be_toint(vm, 3))));
    if (top >= 4 && be_isint(vm, 4) && be_toint(vm, 4) >= 0)
        data = data.substr(0, static_cast<std::size_t>(be_toint(vm, 4)));
    be_pushint(vm, static_cast<bint>(platform::tcp_socket_write(
                       self<Client>(vm).socket, data.data(), data.size())));
    be_return(vm);
}

/** @brief Sends everything, or resets a connection that accepts nothing for two seconds. */
int WriteBytes(bvm* const vm) {
    auto data = payload(vm, "writebytes(bytes or string)");
    auto& client = self<Client>(vm);
    auto progress = platform::monotonic_milliseconds();
    bool open = platform::tcp_socket_status(client.socket).open;
    while (open && !data.empty()) {
        const auto sent = platform::tcp_socket_write(client.socket, data.data(), data.size());
        if (sent != 0U) {
            data.remove_prefix(sent);
            progress = platform::monotonic_milliseconds();
            continue;
        }
        open = platform::tcp_socket_status(client.socket).open;
        if (open && (platform::monotonic_milliseconds() - progress >= kWriteStallMilliseconds ||
                        berry_execution_deadline_reached())) {
            platform::tcp_socket_abort(client.socket);
            open = false;
        }
        if (open)
            platform::sleep_for_milliseconds(kPollMilliseconds);
    }
    be_pushbool(vm, open);
    be_return(vm);
}

/** @brief Returns how much a read may take, honouring an optional maximum. */
std::size_t read_size(bvm* const vm, Client& client) {
    const auto available = client.refresh().available;
    if (be_top(vm) < 2 || !be_isint(vm, 2) || be_toint(vm, 2) < 0)
        return available;
    return std::min(available, static_cast<std::size_t>(be_toint(vm, 2)));
}

int ReadString(bvm* const vm) {
    auto& client = self<Client>(vm);
    const auto size = read_size(vm, client);
    if (size == 0U) {
        be_pushstring(vm, "");
    } else {
        auto* const buffer = static_cast<char*>(be_pushbuffer(vm, size));
        be_pushnstring(vm, buffer, platform::tcp_socket_read(client.socket, buffer, size));
    }
    be_return(vm);
}

int ReadBytes(bvm* const vm) {
    auto& client = self<Client>(vm);
    const auto size = read_size(vm, client);
    void* const data = be_pushbytes(vm, nullptr, size);
    (void)platform::tcp_socket_read(client.socket, data, size);
    be_return(vm);
}

/** @brief Inserts the value on top of the stack into the map below it. */
void put(bvm* const vm, const char* const key) {
    be_pushstring(vm, key);
    be_pushvalue(vm, -2);
    (void)be_data_insert(vm, -4);
    be_pop(vm, 3);
}

int Info(bvm* const vm) {
    auto& client = self<Client>(vm);
    const auto status = client.refresh();
    platform::TcpSocketAddresses addresses{};
    const bool open = platform::tcp_socket_addresses(client.socket, addresses);
    be_newobject(vm, "map");
    push_connected(vm, status);
    put(vm, "connected");
    if (status.connecting || status.connected) {
        be_pushint(vm, static_cast<bint>(status.available));
        put(vm, "available");
        be_pushbool(vm, status.writable);
        put(vm, "listening");
    }
    if (open) {
        be_pushstring(vm, addresses.local);
        put(vm, "local_addr");
        be_pushint(vm, addresses.local_port);
        put(vm, "local_port");
        be_pushstring(vm, addresses.remote);
        put(vm, "remote_addr");
        be_pushint(vm, addresses.remote_port);
        put(vm, "remote_port");
    }
    // be_newobject leaves instance + .p; return the instance, not its raw backing map.
    be_pop(vm, 1);
    be_return(vm);
}

int ServerInit(bvm* const vm) {
    if (be_top(vm) != 2 || !be_isint(vm, 2))
        be_raise(vm, "type_error", "tcpserver(port)");
    const bint port = be_toint(vm, 2);
    if (port < 1 || port > UINT16_MAX)
        be_raise(vm, "value_error", "invalid port");
    auto& server = create<Server>(vm);
    server.listener = platform::tcp_listener_open(static_cast<std::uint16_t>(port));
    if (server.listener == nullptr)
        be_raise(vm, "network_error", "Failed to open socket");
    be_return_nil(vm);
}

int HasClient(bvm* const vm) {
    be_pushbool(vm, self<Server>(vm).fetch());
    be_return(vm);
}

/** @brief Moves the next client into a new tcpclientasync instance. */
int AcceptAsync(bvm* const vm) {
    auto& server = self<Server>(vm);
    if (!server.fetch())
        be_raise(vm, "internal_error", "tcpserver has no client connected");
    be_getglobal(vm, "tcpclientasync");
    be_call(vm, 0);
    auto* const client = find<Client>(vm, be_top(vm));
    if (client == nullptr)
        be_raise(vm, "type_error", "tcpclientasync was replaced");
    client->close();
    client->socket = std::exchange(server.next, nullptr);
    be_return(vm);
}

const bnfuncinfo client_methods[] = {{".p", nullptr}, {"init", ClientInit},
    {"deinit", Close<Client>}, {"connect", Connect}, {"connected", Connected},
    {"available", Available}, {"listening", Listening}, {"set_nowait", SetNoWait}, {"write", Write},
    {"writebytes", WriteBytes}, {"read", ReadString}, {"readbytes", ReadBytes}, {"info", Info},
    {"close", Close<Client>}, {nullptr, nullptr}};

const bnfuncinfo server_methods[] = {{".p", nullptr}, {"init", ServerInit},
    {"deinit", Close<Server>}, {"hasclient", HasClient}, {"acceptasync", AcceptAsync},
    {"close", Close<Server>}, {nullptr, nullptr}};

} // namespace

void install_tcp_module(bvm* const vm) {
    be_pushclass(vm, "tcpclientasync", client_methods);
    be_setglobal(vm, "tcpclientasync");
    be_pop(vm, 1);
    be_pushclass(vm, "tcpserver", server_methods);
    be_setglobal(vm, "tcpserver");
    be_pop(vm, 1);
}

} // namespace newmota
