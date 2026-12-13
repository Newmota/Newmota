/*
  udp_socket.cpp - lwIP UDP socket implementation for Berry scripts

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file udp_socket.cpp
 * @brief Owns UDP PCBs and bridges the application task to the lwIP core.
 */
#include "newmota/platform/udp_socket.h"
#include "socket_core.h"

extern "C" {
#include "lwip/err.h"
#include "lwip/igmp.h"
#include "lwip/mld6.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"
}

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <new>

namespace newmota::platform {

struct UdpSocket {
    udp_pcb* pcb{};
    netif* joined_link{};
    ip_addr_t group{};
    ip_addr_t sender{};
    std::uint16_t sender_port{};
    // The core writes the slot and the application consumes it. A nonzero size owns the slot.
    std::atomic<std::uint16_t> received_size{};
    std::array<std::uint8_t, kUdpSocketPayloadSize> received_data;
};

namespace {

/** @brief Walks the configured interfaces without relying on lwIP 2.1's NETIF_FOREACH. */
template <typename Predicate> netif* find_link(Predicate accept) {
    if (netif_default != nullptr && accept(netif_default))
        return netif_default;
#if !defined(LWIP_SINGLE_NETIF) || !LWIP_SINGLE_NETIF
    for (auto* link = netif_list; link != nullptr; link = link->next) {
        if (link != netif_default && accept(link))
            return link;
    }
#endif
    return nullptr;
}

/** @brief ip_addr_ismulticast for a value; the dual-stack macro also tests its pointer for NULL. */
bool is_multicast(const ip_addr_t& address) {
#if LWIP_IPV4 && LWIP_IPV6
    return IP_IS_V6_VAL(address) ? ip6_addr_ismulticast(ip_2_ip6(&address))
                                 : ip4_addr_ismulticast(ip_2_ip4(&address));
#else
    return ip_addr_ismulticast(&address);
#endif
}

bool link_up(const netif* const link) {
    return netif_is_up(link) && netif_is_link_up(link);
}

/** @brief Accepts IPv4 IGMP or IPv6 MLD on an active interface with an address. */
bool multicast_link(netif* const link, [[maybe_unused]] const ip_addr_t& group) {
    if (!link_up(link))
        return false;
#if LWIP_IPV6 && LWIP_IPV6_MLD
    if (IP_IS_V6_VAL(group))
        return (link->flags & NETIF_FLAG_MLD6) != 0 &&
               ip6_addr_isvalid(netif_ip6_addr_state(link, 0));
#endif
#if LWIP_IPV4 && LWIP_IGMP
    if (IP_IS_V4_VAL(group))
        return (link->flags & NETIF_FLAG_IGMP) != 0 && !ip4_addr_isany_val(*netif_ip4_addr(link));
#endif
    return false;
}

bool group_membership(netif* const link, const ip_addr_t& group, const bool join) {
#if LWIP_IPV6 && LWIP_IPV6_MLD
    if (IP_IS_V6_VAL(group))
        return (join ? mld6_joingroup_netif(link, ip_2_ip6(&group))
                     : mld6_leavegroup_netif(link, ip_2_ip6(&group))) == ERR_OK;
#endif
#if LWIP_IPV4 && LWIP_IGMP
    if (IP_IS_V4_VAL(group))
        return (join ? igmp_joingroup_netif(link, ip_2_ip4(&group))
                     : igmp_leavegroup_netif(link, ip_2_ip4(&group))) == ERR_OK;
#endif
    (void)link;
    (void)group;
    (void)join;
    return false;
}

/** @brief Copies before freeing lwIP's input, keeping the oldest unread datagram. */
void received(void* const argument, udp_pcb*, pbuf* const packet, const ip_addr_t* const sender,
    const u16_t port) {
    auto& socket = *static_cast<UdpSocket*>(argument);
    const auto size = packet->tot_len;
    if (size != 0U && size <= socket.received_data.size() && socket.received_size.load() == 0U &&
        (socket.joined_link == nullptr || !is_multicast(*ip_current_dest_addr()) ||
            (ip_current_input_netif() == socket.joined_link &&
                ip_addr_cmp(ip_current_dest_addr(), &socket.group))) &&
        pbuf_copy_partial(packet, socket.received_data.data(), size, 0) == size) {
        socket.sender = *sender;
        socket.sender_port = port;
        socket.received_size.store(size);
    }
    pbuf_free(packet);
}

void close_on_core(void* const argument) {
    auto& socket = *static_cast<UdpSocket*>(argument);
    if (socket.pcb != nullptr) {
        udp_remove(socket.pcb);
        socket.pcb = nullptr;
    }
    if (socket.joined_link != nullptr) {
        // A removed interface has already dropped its groups. Do not dereference it.
        auto* const link = find_link(
            [&socket](const netif* candidate) { return candidate == socket.joined_link; });
        if (link != nullptr)
            (void)group_membership(link, socket.group, false);
        socket.joined_link = nullptr;
    }
    socket.received_size.store(0U);
}

struct Bind {
    UdpSocket& socket;
    ip_addr_t address;
    std::uint16_t port;
    bool multicast;
    bool bound{};
};

/** @brief Opens the PCB and joins a multicast group only after the bind succeeds. */
void bind_on_core(void* const argument) {
    auto& job = *static_cast<Bind*>(argument);
    auto& socket = job.socket;
    netif* link = nullptr;
    if (job.multicast) {
        link =
            find_link([&job](netif* candidate) { return multicast_link(candidate, job.address); });
        if (link == nullptr)
            return;
#if defined(LWIP_IPV6_SCOPES) && LWIP_IPV6_SCOPES
        if (IP_IS_V6_VAL(job.address))
            ip6_addr_assign_zone(ip_2_ip6(&job.address), IP6_MULTICAST, link);
#endif
    }
    close_on_core(&socket);
    auto* const pcb = udp_new_ip_type(IP_GET_TYPE(&job.address));
    if (pcb == nullptr)
        return;
    // Share ports with other sockets (Matter's mDNS, a second udp()) as Arduino's WiFiUDP does.
    ip_set_option(pcb, SOF_BROADCAST | SOF_REUSEADDR);
    ip_addr_t local = job.address;
    if (job.multicast) {
#if LWIP_IPV4 && LWIP_IPV6
        local = IP_IS_V6_VAL(job.address) ? *IP6_ADDR_ANY : *IP4_ADDR_ANY;
#else
        local = *IP_ADDR_ANY;
#endif
    }
    if (udp_bind(pcb, &local, job.port) != ERR_OK ||
        (job.multicast && !group_membership(link, job.address, true))) {
        udp_remove(pcb);
        return;
    }
    if (job.multicast) {
        socket.joined_link = link;
        socket.group = job.address;
#if LWIP_MULTICAST_TX_OPTIONS
        udp_set_multicast_ttl(pcb, 1);
#endif
    }
    udp_recv(pcb, received, &socket);
    socket.pcb = pcb;
    job.bound = true;
}

struct Send {
    UdpSocket& socket;
    ip_addr_t address;
    const void* data;
    std::uint16_t size;
    std::uint16_t port;
    bool multicast;
    bool sent{};
};

/** @brief Sends one full datagram and returns the lwIP send result to the caller. */
void send_on_core(void* const argument) {
    auto& job = *static_cast<Send*>(argument);
    auto& socket = job.socket;
    netif* link = nullptr;
    if (job.multicast) {
        if (socket.joined_link == nullptr)
            return;
        link = find_link([&socket](netif* candidate) {
            return candidate == socket.joined_link && multicast_link(candidate, socket.group);
        });
        if (link == nullptr)
            return;
        job.address = socket.group;
        job.port = socket.pcb->local_port;
    }
    if (socket.pcb == nullptr) {
        Bind bind{socket, *IP_ANY_TYPE, 0U, false};
        bind_on_core(&bind);
        if (socket.pcb == nullptr)
            return;
    }
#if LWIP_IPV6
    if (link == nullptr && IP_IS_V6_VAL(job.address) &&
        ip6_addr_islinklocal(ip_2_ip6(&job.address)) && ip_addr_isany_val(socket.pcb->local_ip)) {
        link = find_link([](const netif* candidate) {
            return link_up(candidate) && ip6_addr_isvalid(netif_ip6_addr_state(candidate, 0));
        });
    }
#endif
    auto* const packet = pbuf_alloc(PBUF_TRANSPORT, job.size, PBUF_RAM);
    if (packet == nullptr)
        return;
    if (pbuf_take(packet, job.data, job.size) == ERR_OK) {
        job.sent =
            (link != nullptr ? udp_sendto_if(socket.pcb, packet, &job.address, job.port, link)
                             : udp_sendto(socket.pcb, packet, &job.address, job.port)) == ERR_OK;
    }
    pbuf_free(packet);
}

} // namespace

bool udp_socket_begin(
    UdpSocket*& socket, const char* const host, const std::uint16_t port, const bool multicast) {
    if (!sockets_ready() || (multicast && (host[0] == '\0' || port == 0U)))
        return false;
    if (socket == nullptr)
        socket = new (std::nothrow) UdpSocket;
    if (socket == nullptr)
        return false;
    Bind bind{*socket, *IP_ANY_TYPE, port, multicast};
    if ((host[0] == '\0' || resolve_host(host, bind.address)) &&
        (!multicast || is_multicast(bind.address))) {
        on_core(bind_on_core, &bind);
        if (bind.bound)
            return true;
    }
    if (socket->pcb == nullptr)
        udp_socket_close(socket);
    return false;
}

bool udp_socket_send(UdpSocket*& socket, const char* const host, const std::uint16_t port,
    const void* const data, const std::size_t size) {
    if (!sockets_ready() || data == nullptr || size == 0U || size > kUdpSocketPayloadSize)
        return false;
    const bool multicast = host == nullptr;
    if (multicast ? socket == nullptr : host[0] == '\0' || port == 0U)
        return false;
    if (socket == nullptr)
        socket = new (std::nothrow) UdpSocket;
    if (socket == nullptr)
        return false;
    Send send{*socket, {}, data, static_cast<std::uint16_t>(size), port, multicast};
    if (multicast || resolve_host(host, send.address))
        on_core(send_on_core, &send);
    if (socket->pcb == nullptr)
        udp_socket_close(socket);
    return send.sent;
}

std::size_t udp_socket_available(const UdpSocket* const socket) {
    return socket != nullptr ? socket->received_size.load() : 0U;
}

bool udp_socket_read(
    UdpSocket* const socket, void* const data, const std::size_t size, UdpSocketPeer& peer) {
    if (data == nullptr || size == 0U || udp_socket_available(socket) != size)
        return false;
    std::memcpy(data, socket->received_data.data(), size);
    const ip_addr_t sender = socket->sender;
    peer.port = socket->sender_port;
    socket->received_size.store(0U);
    return ipaddr_ntoa_r(&sender, peer.address, sizeof(peer.address)) != nullptr;
}

void udp_socket_close(UdpSocket*& socket) {
    if (socket == nullptr)
        return;
    on_core(close_on_core, socket);
    delete socket;
    socket = nullptr;
}

} // namespace newmota::platform
