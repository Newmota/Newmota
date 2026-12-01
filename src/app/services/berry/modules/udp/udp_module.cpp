/*
  udp_module.cpp - global Berry udp class for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file udp_module.cpp
 * @brief Binds Tasmota's Berry UDP interface to the portable socket API.
 */
#include "services/berry/modules/udp/udp_module.h"

#include "newmota/platform/udp_socket.h"

extern "C" {
#include "be_object.h"
#include "berry.h"
}

#include <cstring>
#include <new>

namespace newmota {
namespace {

struct SocketOwner {
    platform::UdpSocket* socket{};
};

/** @brief Releases native resources even if a derived Berry class overrides deinit. */
int Destroy(bvm* const vm) {
    auto* const value = static_cast<SocketOwner*>(be_tocomptr(vm, 1));
    platform::udp_socket_close(value->socket);
    delete value;
    be_return_nil(vm);
}

SocketOwner* owner(bvm* const vm) {
    be_getmember(vm, 1, ".p");
    const auto* const object =
        be_iscomobj(vm, -1) ? static_cast<bcommomobj*>(var_toobj(be_indexof(vm, -1))) : nullptr;
    be_pop(vm, 1);
    return object != nullptr && object->destroy == Destroy ? static_cast<SocketOwner*>(object->data)
                                                           : nullptr;
}

int Init(bvm* const vm) {
    // Let Berry allocate and root the GC object before allocating the native handle.
    be_newcomobj(vm, nullptr, Destroy);
    auto* const value = new (std::nothrow) SocketOwner;
    if (value == nullptr)
        be_raise(vm, "memory_error", "udp allocation failed");
    static_cast<bcommomobj*>(var_toobj(be_indexof(vm, -1)))->data = value;
    be_setmember(vm, 1, ".p");
    be_return_nil(vm);
}

int Close(bvm* const vm) {
    if (auto* const value = owner(vm))
        platform::udp_socket_close(value->socket);
    be_return_nil(vm);
}

/** @brief Runs a checked bind. Nil and an empty string select the wildcard interface. */
int begin(bvm* const vm, const bool multicast) {
    if (be_top(vm) != 3 || (!be_isstring(vm, 2) && (multicast || !be_isnil(vm, 2))) ||
        !be_isint(vm, 3))
        be_raise(vm, "type_error",
            multicast ? "begin_multicast(group, port)" : "begin(interface, port)");
    const bint port = be_toint(vm, 3);
    const bool wildcard = be_isnil(vm, 2);
    const char* const host = wildcard ? "" : be_tostring(vm, 2);
    auto* const value = owner(vm);
    be_pushbool(vm, value != nullptr && port >= 0 && port <= UINT16_MAX &&
                        (wildcard || std::memchr(host, '\0', be_strlen(vm, 2)) == nullptr) &&
                        platform::udp_socket_begin(
                            value->socket, host, static_cast<std::uint16_t>(port), multicast));
    be_return(vm);
}

int Begin(bvm* const vm) {
    return begin(vm, false);
}

int BeginMulticast(bvm* const vm) {
    return begin(vm, true);
}

int send(bvm* const vm, const bool multicast) {
    const int payload = multicast ? 2 : 4;
    if (be_top(vm) != payload || (!multicast && (!be_isstring(vm, 2) || !be_isint(vm, 3))) ||
        !be_isbytes(vm, payload))
        be_raise(
            vm, "type_error", multicast ? "send_multicast(payload)" : "send(host, port, payload)");
    const bint port = multicast ? 0 : be_toint(vm, 3);
    const char* const host = multicast ? nullptr : be_tostring(vm, 2);
    std::size_t size{};
    const void* const data = be_tobytes(vm, payload, &size);
    auto* const value = owner(vm);
    be_pushbool(vm, value != nullptr && port >= 0 && port <= UINT16_MAX &&
                        (multicast || std::memchr(host, '\0', be_strlen(vm, 2)) == nullptr) &&
                        platform::udp_socket_send(
                            value->socket, host, static_cast<std::uint16_t>(port), data, size));
    be_return(vm);
}

int Send(bvm* const vm) {
    return send(vm, false);
}

int SendMulticast(bvm* const vm) {
    return send(vm, true);
}

/** @brief Reads one payload, optionally resizing and returning the supplied bytes instance. */
int Read(bvm* const vm) {
    auto* const value = owner(vm);
    const auto size = platform::udp_socket_available(value != nullptr ? value->socket : nullptr);
    if (size == 0U)
        be_return_nil(vm);

    void* data = nullptr;
    if (be_top(vm) >= 2 && be_isbytes(vm, 2)) {
        be_getbuiltin(vm, "bytes");
        be_getmember(vm, -1, "resize");
        be_pushvalue(vm, 2);
        be_pushint(vm, static_cast<bint>(size));
        be_call(vm, 2);
        be_pop(vm, 4);
        be_pushvalue(vm, 2);
        std::size_t capacity{};
        data = const_cast<void*>(be_tobytes(vm, -1, &capacity));
        if (capacity != size)
            be_return_nil(vm);
    } else {
        data = be_pushbytes(vm, nullptr, size);
    }

    platform::UdpSocketPeer peer{};
    if (!platform::udp_socket_read(value->socket, data, size, peer))
        be_return_nil(vm);
    be_pushstring(vm, peer.address);
    be_setmember(vm, 1, "remote_ip");
    be_pop(vm, 1);
    be_pushint(vm, peer.port);
    be_setmember(vm, 1, "remote_port");
    be_pop(vm, 1);
    be_return(vm);
}

const bnfuncinfo methods[] = {{".p", nullptr}, {"remote_ip", nullptr}, {"remote_port", nullptr},
    {"init", Init}, {"deinit", Close}, {"begin", Begin}, {"begin_multicast", BeginMulticast},
    {"send", Send}, {"send_multicast", SendMulticast}, {"read", Read}, {"close", Close},
    {nullptr, nullptr}};

} // namespace

void install_udp_module(bvm* const vm) {
    be_pushclass(vm, "udp", methods);
    be_setglobal(vm, "udp");
    be_pop(vm, 1);
}

} // namespace newmota
