/*
  tcp_socket.cpp - lwIP TCP socket implementation for Berry scripts

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file tcp_socket.cpp
 * @brief Owns TCP PCBs and bridges the application task to the lwIP core.
 *
 * The lwIP core owns all connection state: callbacks run there, and the application reaches it
 * only through on_core. Callbacks allocate nothing, because Pico can run them in an interrupt.
 */
// AmebaD's lwipopts.h brings in a rand macro, so <algorithm> has to come first.
#include <algorithm>

#include "newmota/platform/tcp_socket.h"
#include "socket_core.h"

extern "C" {
#include "lwip/err.h"
#include "lwip/ip.h"
#include "lwip/pbuf.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/tcp.h"
}

#include <array>
#include <cstdint>
#include <cstring>
#include <new>

namespace newmota::platform {

// Each connection announces a receive window of this size, so lwIP never delivers more than
// fits. The larger SDK defaults would make a slow script hold the Wi-Fi driver's buffers.
constexpr std::uint16_t kReceiveCapacity = 2U * TCP_MSS;
static_assert(kReceiveCapacity <= TCP_WND);

struct TcpSocket {
    tcp_pcb* pcb{};
    std::uint16_t size{}; // unread bytes at the start of data
    bool connecting{};
    bool remote_closed{};
    std::array<std::uint8_t, kReceiveCapacity> data;
};

struct TcpListener {
    tcp_pcb* pcb{};
};

namespace {

// Open connections and waiting clients leave at least four PCBs of the smallest pool (10) to the
// web server, MQTT and webclient. The listener pool of AmebaD and BL602 holds five.
constexpr bool kLargePool = MEMP_NUM_TCP_PCB >= 16;
constexpr std::size_t kOpenSockets = kLargePool ? 6U : 4U;
constexpr std::size_t kWaitingClients = kLargePool ? 4U : 2U;
constexpr std::uint8_t kListeners = 3U;
static_assert(MEMP_NUM_TCP_PCB_LISTEN > kListeners);

constexpr std::uint32_t kSendLimit = std::min<std::uint32_t>(TCP_SND_BUF, 4U * TCP_MSS);
constexpr std::uint8_t kLingerPolls = 40U; // 20 s in lwIP's 500 ms units
constexpr std::uint32_t kKeepaliveIdleMilliseconds = 60'000U;
#if LWIP_TCP_KEEPALIVE
constexpr std::uint32_t kKeepaliveIntervalMilliseconds = 10'000U;
#endif

/** @brief A client lwIP has connected and no script has accepted yet. */
struct WaitingClient {
    tcp_pcb* pcb{};
    const TcpListener* listener{};
    std::uint32_t arrival{};
};

std::array<WaitingClient, kWaitingClients> waiting_clients{};
std::uint32_t arrivals{};
// Changed by the application between core operations.
std::array<const TcpSocket*, kOpenSockets> open_sockets{};
std::uint8_t listener_count{};

/**
 * @brief Allocates a PCB at the lowest priority.
 *
 * An exhausted pool makes lwIP abort a connection of lower priority, and lwIP 2.0 one of equal
 * priority too. tcp_new() would therefore let a script close the MQTT connection.
 */
tcp_pcb* new_pcb([[maybe_unused]] const std::uint8_t type) {
    auto* const pcb = tcp_alloc(TCP_PRIO_MIN);
#if LWIP_IPV4 && LWIP_IPV6
    if (pcb != nullptr) {
        IP_SET_TYPE_VAL(pcb->local_ip, type);
        IP_SET_TYPE_VAL(pcb->remote_ip, type);
    }
#endif
    return pcb;
}

void detach(tcp_pcb* const pcb) {
    tcp_arg(pcb, nullptr);
    tcp_recv(pcb, nullptr);
    tcp_err(pcb, nullptr);
}

/**
 * @brief Makes lwIP's timer remove the PCB like one that was retransmitted too often.
 *
 * Aborting it here restarts the timer's list walk, and lwIP 2.0 can then lose other PCBs.
 */
err_t linger_expired(void*, tcp_pcb* const pcb) {
    pcb->nrtx = TCP_MAXRTX;
    return ERR_OK;
}

/** @brief Closes a detached PCB. lwIP delivers the queued output for up to 20 seconds. */
void finish(tcp_pcb* const pcb) {
    tcp_backlog_accepted(pcb);
    // tcp_close resets a connection with unread input, which a smaller window looks like, and
    // drops its queued output.
    if (pcb->refused_data != nullptr) {
        pbuf_free(pcb->refused_data);
        pcb->refused_data = nullptr;
    }
    pcb->rcv_wnd = TCP_WND_MAX(pcb);
    tcp_poll(pcb, linger_expired, kLingerPolls);
    (void)tcp_close(pcb); // lwIP's timer retries when it has no memory for the FIN
}

/** @brief Replaces lwIP's initial window before the first data arrives. */
void limit_window(tcp_pcb* const pcb) {
    pcb->rcv_wnd = kReceiveCapacity;
    pcb->rcv_ann_wnd = kReceiveCapacity;
    pcb->rcv_ann_right_edge = pcb->rcv_nxt + kReceiveCapacity;
}

/** @brief Copies before freeing lwIP's input, so a slow script holds no Wi-Fi buffers. */
err_t received(void* const argument, tcp_pcb* const pcb, pbuf* const packet, err_t) {
    auto& socket = *static_cast<TcpSocket*>(argument);
    if (packet == nullptr) {
        socket.remote_closed = true;
        return ERR_OK;
    }
    // With a window of zero lwIP answers every ACK with an ACK, and two lwIP peers would never
    // stop. The spare byte is not announced; a window probe that uses it stays with lwIP.
    if (pcb->rcv_wnd == 0U)
        pcb->rcv_wnd = 1U;
    if (packet->tot_len > socket.data.size() - socket.size)
        return ERR_MEM;
    (void)pbuf_copy_partial(packet, socket.data.data() + socket.size, packet->tot_len, 0U);
    socket.size = static_cast<std::uint16_t>(socket.size + packet->tot_len);
    pbuf_free(packet);
    return ERR_OK;
}

err_t connected(void* const argument, tcp_pcb* const pcb, err_t) {
    limit_window(pcb);
    static_cast<TcpSocket*>(argument)->connecting = false;
    return ERR_OK;
}

/** @brief Forgets a PCB lwIP has already released. Received data stays readable. */
void failed(void* const argument, err_t) {
    auto& socket = *static_cast<TcpSocket*>(argument);
    socket.pcb = nullptr;
    socket.connecting = false;
}

void attach(TcpSocket& socket, tcp_pcb* const pcb) {
    socket.pcb = pcb;
    tcp_arg(pcb, &socket);
    tcp_recv(pcb, received);
    tcp_err(pcb, failed);
}

/**
 * @brief Takes what lwIP kept and announces the free space.
 *
 * Once everything is read, the announcement does not wait for lwIP's delayed ACK.
 */
void resume_receive(const TcpSocket& socket) {
    auto* const pcb = socket.pcb;
    if (pcb != nullptr && pcb->refused_data != nullptr)
        (void)tcp_process_refused_data(pcb); // calls received(), which never aborts
    const auto window = static_cast<std::uint16_t>(kReceiveCapacity - socket.size);
    if (pcb == nullptr || socket.remote_closed || pcb->rcv_wnd >= window)
        return;
    tcp_recved(pcb, static_cast<u16_t>(window - pcb->rcv_wnd));
    // lwIP sends an update on its own only above a threshold that can exceed this window.
    if (socket.size == 0U ||
        static_cast<std::int32_t>(pcb->rcv_nxt + pcb->rcv_ann_wnd - pcb->rcv_ann_right_edge) >=
            static_cast<std::int32_t>(TCP_MSS)) {
        tcp_ack_now(pcb);
        (void)tcp_output(pcb);
    }
}

std::uint32_t queued_output(const tcp_pcb* const pcb) {
    return static_cast<std::uint32_t>(TCP_SND_BUF) - pcb->snd_buf;
}

/** @brief Returns what one write may queue now. */
std::uint32_t send_space(const TcpSocket& socket) {
    if (socket.pcb == nullptr || socket.connecting ||
        tcp_sndqueuelen(socket.pcb) >= TCP_SND_QUEUELEN)
        return 0U;
    const auto remaining = [](const std::uint32_t limit, const std::uint32_t used) {
        return limit > used ? limit - used : 0U;
    };
    auto space = remaining(kSendLimit, queued_output(socket.pcb));
#if !MEM_LIBC_MALLOC
    // Output of every service comes from one lwIP heap. Scripts may fill half of it.
    std::uint32_t total = 0U;
    for (const auto* const other : open_sockets) {
        if (other != nullptr && other->pcb != nullptr)
            total += queued_output(other->pcb);
    }
    space = std::min(space, remaining(MEM_SIZE / 2U, total));
#endif
    return space;
}

struct Connect {
    TcpSocket& socket;
    ip_addr_t address;
    std::uint16_t port;
    bool started;
};

void connect_on_core(void* const argument) {
    auto& job = *static_cast<Connect*>(argument);
    auto* const pcb = new_pcb(static_cast<std::uint8_t>(IP_GET_TYPE(&job.address)));
    if (pcb == nullptr)
        return;
    attach(job.socket, pcb);
    job.socket.connecting = true;
    job.started = tcp_connect(pcb, &job.address, job.port, connected) == ERR_OK;
    if (job.started)
        return;
    detach(pcb);
    job.socket.pcb = nullptr;
    (void)tcp_close(pcb);
}

struct Status {
    const TcpSocket& socket;
    TcpSocketStatus result;
};

void status_on_core(void* const argument) {
    auto& job = *static_cast<Status*>(argument);
    const auto& socket = job.socket;
    job.result.connecting = socket.connecting;
    job.result.open = socket.pcb != nullptr && !socket.connecting;
    job.result.connected = socket.size != 0U || (job.result.open && !socket.remote_closed);
    job.result.writable = send_space(socket) != 0U;
    job.result.available = socket.size;
}

struct Write {
    const TcpSocket& socket;
    const std::uint8_t* data;
    std::size_t size;
    std::size_t accepted;
};

/** @brief Copies segment by segment, so one that finds no memory does not reject the rest. */
void write_on_core(void* const argument) {
    auto& job = *static_cast<Write*>(argument);
    auto* const pcb = job.socket.pcb;
    const auto size = std::min<std::size_t>(job.size, send_space(job.socket));
    while (job.accepted < size) {
        const auto count =
            static_cast<u16_t>(std::min<std::size_t>(size - job.accepted, tcp_mss(pcb)));
        if (tcp_write(pcb, job.data + job.accepted, count, TCP_WRITE_FLAG_COPY) != ERR_OK)
            break;
        job.accepted += count;
    }
    if (job.accepted != 0U)
        (void)tcp_output(pcb);
}

struct Read {
    TcpSocket& socket;
    void* data;
    std::size_t size;
};

void read_on_core(void* const argument) {
    auto& job = *static_cast<Read*>(argument);
    auto& socket = job.socket;
    job.size = std::min<std::size_t>(job.size, socket.size);
    std::memcpy(job.data, socket.data.data(), job.size);
    socket.size = static_cast<std::uint16_t>(socket.size - job.size);
    std::memmove(socket.data.data(), socket.data.data() + job.size, socket.size);
    resume_receive(socket);
}

struct NoDelay {
    const TcpSocket& socket;
    bool enabled;
};

void set_nodelay_on_core(void* const argument) {
    const auto& job = *static_cast<const NoDelay*>(argument);
    if (job.socket.pcb == nullptr)
        return;
    if (job.enabled)
        tcp_nagle_disable(job.socket.pcb);
    else
        tcp_nagle_enable(job.socket.pcb);
}

struct Addresses {
    const TcpSocket& socket;
    ip_addr_t local;
    ip_addr_t remote;
    std::uint16_t local_port;
    std::uint16_t remote_port;
    bool open;
};

void addresses_on_core(void* const argument) {
    auto& job = *static_cast<Addresses*>(argument);
    const auto* const pcb = job.socket.pcb;
    if (pcb == nullptr)
        return;
    job.local = pcb->local_ip;
    job.remote = pcb->remote_ip;
    job.local_port = pcb->local_port;
    job.remote_port = pcb->remote_port;
    job.open = true;
}

void close_on_core(void* const argument) {
    if (auto* const pcb = static_cast<TcpSocket*>(argument)->pcb) {
        detach(pcb);
        finish(pcb);
    }
}

void abort_on_core(void* const argument) {
    if (auto* const pcb = static_cast<TcpSocket*>(argument)->pcb) {
        detach(pcb);
        tcp_abort(pcb);
    }
}

/** @brief Reserves one of the open connections. */
TcpSocket* create_socket() {
    const auto slot = std::find(open_sockets.begin(), open_sockets.end(), nullptr);
    if (slot == open_sockets.end())
        return nullptr;
    auto* const socket = new (std::nothrow) TcpSocket;
    *slot = socket;
    return socket;
}

void destroy_socket(TcpSocket*& socket, void (*release)(void*)) {
    if (socket == nullptr)
        return;
    on_core(release, socket);
    *std::find(open_sockets.begin(), open_sockets.end(), socket) = nullptr;
    delete socket;
    socket = nullptr;
}

/** @brief Leaves early data with lwIP, and drops a client that closed without sending any. */
err_t waiting_received(void* const argument, tcp_pcb* const pcb, pbuf* const packet, err_t) {
    if (packet != nullptr)
        return ERR_MEM;
    static_cast<WaitingClient*>(argument)->pcb = nullptr;
    detach(pcb);
    finish(pcb);
    return ERR_OK;
}

void waiting_failed(void* const argument, err_t) {
    static_cast<WaitingClient*>(argument)->pcb = nullptr;
}

/** @brief Keeps a connected client until the script accepts it. An error makes lwIP reset it. */
err_t client_connected(void* const argument, tcp_pcb* const pcb, const err_t error) {
    if (pcb == nullptr || error != ERR_OK)
        return ERR_VAL;
    for (auto& client : waiting_clients) {
        if (client.pcb != nullptr)
            continue;
        client.pcb = pcb;
        client.listener = static_cast<const TcpListener*>(argument);
        client.arrival = ++arrivals;
        limit_window(pcb);
        tcp_ack_now(pcb); // the SYN-ACK offered lwIP's larger default
        tcp_arg(pcb, &client);
        tcp_recv(pcb, waiting_received);
        tcp_err(pcb, waiting_failed);
        tcp_nagle_disable(pcb);
        // A client that vanished would otherwise occupy its connection for two hours.
        pcb->keep_idle = kKeepaliveIdleMilliseconds;
#if LWIP_TCP_KEEPALIVE
        pcb->keep_intvl = kKeepaliveIntervalMilliseconds;
#endif
        tcp_backlog_delayed(pcb);
        return ERR_OK;
    }
    return ERR_MEM;
}

struct Listen {
    TcpListener& listener;
    std::uint16_t port;
};

void listen_on_core(void* const argument) {
    auto& job = *static_cast<Listen*>(argument);
    auto* const pcb = new_pcb(IPADDR_TYPE_ANY);
    if (pcb == nullptr)
        return;
    // Accepted connections inherit both. Reuse lets a server return to its port while they, or
    // ones in TIME_WAIT, still use it. A second listener on the port fails regardless.
    ip_set_option(pcb, SOF_REUSEADDR | SOF_KEEPALIVE);
    auto* const listening = tcp_bind(pcb, IP_ANY_TYPE, job.port) == ERR_OK
                                ? tcp_listen_with_backlog(pcb, kWaitingClients)
                                : nullptr;
    if (listening == nullptr) {
        (void)tcp_close(pcb);
        return;
    }
    tcp_arg(listening, &job.listener);
    tcp_accept(listening, client_connected);
    job.listener.pcb = listening;
}

struct Accept {
    const TcpListener& listener;
    TcpSocket* socket;
    bool found;
};

/** @brief Finds the first client of this listener and attaches it when a socket is given. */
void accept_on_core(void* const argument) {
    auto& job = *static_cast<Accept*>(argument);
    WaitingClient* first = nullptr;
    for (auto& client : waiting_clients) {
        if (client.pcb != nullptr && client.listener == &job.listener &&
            (first == nullptr || static_cast<std::int32_t>(client.arrival - first->arrival) < 0))
            first = &client;
    }
    job.found = first != nullptr;
    if (first == nullptr || job.socket == nullptr)
        return;
    tcp_backlog_accepted(first->pcb);
    attach(*job.socket, first->pcb);
    first->pcb = nullptr;
    resume_receive(*job.socket);
}

void close_listener_on_core(void* const argument) {
    auto& listener = *static_cast<TcpListener*>(argument);
    (void)tcp_close(listener.pcb); // lwIP resets clients still in their handshake
    for (auto& client : waiting_clients) {
        if (client.pcb == nullptr || client.listener != &listener)
            continue;
        auto* const pcb = client.pcb;
        client.pcb = nullptr;
        detach(pcb);
        tcp_abort(pcb);
    }
}

} // namespace

bool tcp_socket_connect(TcpSocket*& socket, const char* const host, const std::uint16_t port) {
    tcp_socket_close(socket);
    ip_addr_t address{};
    if (!sockets_ready() || host[0] == '\0' || port == 0U || !resolve_host(host, address))
        return false;
    socket = create_socket();
    if (socket == nullptr)
        return false;
    Connect job{*socket, address, port, false};
    on_core(connect_on_core, &job);
    if (!job.started)
        tcp_socket_close(socket);
    return job.started;
}

TcpSocketStatus tcp_socket_status(const TcpSocket* const socket) {
    if (socket == nullptr)
        return {};
    Status job{*socket, {}};
    on_core(status_on_core, &job);
    return job.result;
}

std::size_t tcp_socket_write(
    TcpSocket* const socket, const void* const data, const std::size_t size) {
    if (socket == nullptr || size == 0U)
        return 0U;
    Write job{*socket, static_cast<const std::uint8_t*>(data), size, 0U};
    on_core(write_on_core, &job);
    return job.accepted;
}

std::size_t tcp_socket_read(TcpSocket* const socket, void* const data, const std::size_t size) {
    if (socket == nullptr || size == 0U)
        return 0U;
    Read job{*socket, data, size};
    on_core(read_on_core, &job);
    return job.size;
}

void tcp_socket_set_nodelay(TcpSocket* const socket, const bool nodelay) {
    if (socket == nullptr)
        return;
    NoDelay job{*socket, nodelay};
    on_core(set_nodelay_on_core, &job);
}

bool tcp_socket_addresses(const TcpSocket* const socket, TcpSocketAddresses& addresses) {
    if (socket == nullptr)
        return false;
    Addresses job{*socket, {}, {}, 0U, 0U, false};
    on_core(addresses_on_core, &job);
    if (!job.open)
        return false;
    addresses.local_port = job.local_port;
    addresses.remote_port = job.remote_port;
    return ipaddr_ntoa_r(&job.local, addresses.local, sizeof(addresses.local)) != nullptr &&
           ipaddr_ntoa_r(&job.remote, addresses.remote, sizeof(addresses.remote)) != nullptr;
}

void tcp_socket_close(TcpSocket*& socket) {
    destroy_socket(socket, close_on_core);
}

void tcp_socket_abort(TcpSocket*& socket) {
    destroy_socket(socket, abort_on_core);
}

TcpListener* tcp_listener_open(const std::uint16_t port) {
    if (!sockets_ready() || port == 0U || listener_count == kListeners)
        return nullptr;
    auto* const listener = new (std::nothrow) TcpListener;
    if (listener == nullptr)
        return nullptr;
    Listen job{*listener, port};
    on_core(listen_on_core, &job);
    if (listener->pcb == nullptr) {
        delete listener;
        return nullptr;
    }
    ++listener_count;
    return listener;
}

TcpSocket* tcp_listener_accept(TcpListener* const listener) {
    if (listener == nullptr)
        return nullptr;
    // Look first: a polling script should not allocate a socket each time.
    Accept job{*listener, nullptr, false};
    on_core(accept_on_core, &job);
    if (!job.found)
        return nullptr;
    job.socket = create_socket();
    if (job.socket == nullptr)
        return nullptr;
    on_core(accept_on_core, &job);
    if (!job.found) // disconnected in between
        tcp_socket_close(job.socket);
    return job.socket;
}

void tcp_listener_close(TcpListener*& listener) {
    if (listener == nullptr)
        return;
    on_core(close_listener_on_core, listener);
    --listener_count;
    delete listener;
    listener = nullptr;
}

} // namespace newmota::platform
