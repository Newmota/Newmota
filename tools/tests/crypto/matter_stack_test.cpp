/*
  matter_stack_test.cpp - the Matter stack and its TCP connections against a peer that fails

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file matter_stack_test.cpp
 * @brief Runs matter_stack.cpp and matter_tcp.cpp with BearSSL. The network below them is played
 * here: lwIP's raw TCP API, the UDP adapter and the clock.
 */
#include "newmota/log.h"
#include "newmota/platform/crypto_random.h"
#include "newmota/platform/matter_tcp.h"
#include "newmota/platform/matter_udp.h"
#include "services/matter/matter_stack.h"
#include "services/matter/matter_wire.h"

#include "lwip/tcp.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

namespace {
std::uint32_t clock_ms = 1000;
std::vector<std::unique_ptr<tcp_pcb>> pcbs;
tcp_accept_fn accept_function{};
bool write_fails{};
int failures{};

struct Sent {
    newmota::platform::UdpPeer peer;
    std::vector<std::uint8_t> data;
};

std::vector<Sent> udp_sent;
std::vector<newmota::platform::UdpDatagram*> udp_received;

void check(const bool condition, const char* const what) {
    if (!condition) {
        std::printf("FAILED %s\n", what);
        ++failures;
    }
}
} // namespace

// lwIP
u32_t sys_now() {
    return clock_ms;
}

void pbuf_free(pbuf*) {}

tcp_pcb* tcp_new_ip_type(int) {
    pcbs.push_back(std::make_unique<tcp_pcb>());
    pcbs.back()->room = 5760;
    return pcbs.back().get();
}

err_t tcp_bind(tcp_pcb*, const ip_addr_t*, u16_t) {
    return ERR_OK;
}

tcp_pcb* tcp_listen_with_backlog(tcp_pcb* const pcb, int) {
    return pcb;
}

void tcp_accept(tcp_pcb*, const tcp_accept_fn function) {
    accept_function = function;
}

void tcp_arg(tcp_pcb* const pcb, void* const argument) {
    pcb->argument = argument;
}

void tcp_recv(tcp_pcb* const pcb, const tcp_recv_fn function) {
    pcb->recv = function;
}

void tcp_sent(tcp_pcb* const pcb, const tcp_sent_fn function) {
    pcb->sent = function;
}

void tcp_poll(tcp_pcb* const pcb, const tcp_poll_fn function, u8_t) {
    pcb->poll = function;
}

void tcp_err(tcp_pcb* const pcb, const tcp_err_fn function) {
    pcb->error = function;
}

void tcp_recved(tcp_pcb*, u16_t) {}

void tcp_abort(tcp_pcb* const pcb) {
    pcb->aborted = true;
}

err_t tcp_close(tcp_pcb* const pcb) {
    pcb->aborted = true;
    return ERR_OK;
}

err_t tcp_connect(tcp_pcb* const pcb, const ip_addr_t*, u16_t, const tcp_connected_fn function) {
    pcb->connected = function;
    return ERR_OK;
}

err_t tcp_write(tcp_pcb* const pcb, const void*, const u16_t size, u8_t) {
    if (write_fails)
        return ERR_MEM;
    pcb->room -= size;
    pcb->written += size;
    return ERR_OK;
}

err_t tcp_output(tcp_pcb*) {
    return ERR_OK;
}

err_t tcpip_callback_with_block(void (*const function)(void*), void* const argument, u8_t) {
    function(argument);
    return ERR_OK;
}

namespace newmota {
void AddLog(LogLevel, const char*, ...) {}

namespace platform {
CryptoRandomResult crypto_random(void* const destination, const std::size_t size) {
    for (std::size_t index = 0; index < size; ++index)
        static_cast<std::uint8_t*>(destination)[index] = static_cast<std::uint8_t>(std::rand());
    return CryptoRandomResult::success;
}

void matter_udp_poll() {}

bool matter_udp_ready() {
    return true;
}

UdpDatagram* matter_udp_receive() {
    if (udp_received.empty())
        return nullptr;
    UdpDatagram* const datagram = udp_received.front();
    udp_received.erase(udp_received.begin());
    return datagram;
}

void matter_udp_release(UdpDatagram* const datagram) {
    std::free(datagram);
}

bool matter_udp_send(const UdpPeer& peer, const void* const data, const std::size_t size) {
    const auto* const bytes = static_cast<const std::uint8_t*>(data);
    udp_sent.push_back({peer, {bytes, bytes + size}});
    return true;
}

bool matter_mdns_send(const UdpPeer*, const void*, std::size_t) {
    return true;
}

std::size_t matter_ipv6_addresses(
    std::array<std::array<std::uint8_t, 16>, kMatterAddressCount>&, std::uint32_t&) {
    return 0;
}
} // namespace platform
} // namespace newmota

namespace {
using namespace newmota;
using namespace newmota::matter;

/** @brief Moves the clock in lwIP's steps, with the stack running as on the device. */
void pass(const std::uint32_t milliseconds) {
    for (std::uint32_t done = 0; done < milliseconds; done += 500U) {
        clock_ms += 500U;
        for (const auto& pcb : pcbs)
            if (!pcb->aborted && pcb->poll != nullptr)
                (void)pcb->poll(pcb->argument, pcb.get());
        stack_poll(clock_ms);
    }
}

tcp_pcb* peer_connects() {
    tcp_pcb* const pcb = tcp_new_ip_type(IPADDR_TYPE_V6);
    (void)accept_function(nullptr, pcb, ERR_OK);
    return pcb;
}

void deliver(tcp_pcb* const pcb, std::vector<std::uint8_t> data) {
    const auto size = static_cast<u16_t>(data.size());
    pbuf buffer{nullptr, data.data(), size, size};
    if (!pcb->aborted)
        (void)pcb->recv(pcb->argument, pcb, &buffer, ERR_OK);
}

/** @brief The peer acknowledges everything and has room again. */
void take_output(tcp_pcb* const pcb) {
    pcb->room = 5760;
    (void)pcb->sent(pcb->argument, pcb, 0);
}

/** @brief A first handshake message from a node id. */
std::vector<std::uint8_t> hello(const std::uint8_t node) {
    static std::uint32_t counter = 1;
    std::vector<std::uint8_t> data(64);
    FrameHeader frame;
    frame.counter = ++counter;
    frame.has_source = true;
    frame.source[0] = node;
    std::size_t size = write_frame(data.data(), data.size(), frame);
    ProtocolHeader protocol;
    protocol.flags = kExchangeInitiator;
    protocol.opcode = 0x30;
    size += write_protocol(data.data() + size, data.size() - size, protocol);
    data.resize(size);
    return data;
}

std::vector<std::uint8_t> framed(const std::vector<std::uint8_t>& message) {
    std::vector<std::uint8_t> data{static_cast<std::uint8_t>(message.size()),
        static_cast<std::uint8_t>(message.size() >> 8U), 0, 0};
    data.insert(data.end(), message.begin(), message.end());
    return data;
}

void deliver_udp(const std::vector<std::uint8_t>& data, const std::uint8_t host) {
    auto* const datagram =
        new (std::malloc(sizeof(platform::UdpDatagram) + data.size())) platform::UdpDatagram{};
    datagram->peer.address[15] = host;
    datagram->peer.port = 5540;
    datagram->size = static_cast<std::uint16_t>(data.size());
    std::memcpy(datagram->data, data.data(), data.size());
    udp_received.push_back(datagram);
}

/** @brief Takes the next message for the application, or gives an empty context. */
int next_context(std::uint16_t* const exchange = nullptr) {
    Inbound message;
    if (!stack_next(clock_ms, message))
        return -1;
    if (exchange != nullptr)
        *exchange = message.protocol == kDeliveryFailed ? message.exchange : std::uint16_t{0};
    return message.context;
}

/** @brief One side of a session. Both sides live in the one stack, with their keys swapped. */
int session(const int from, const std::uint8_t local, const std::uint8_t peer) {
    SessionParameters keys;
    keys.local_id = local;
    keys.peer_id = peer;
    keys.decrypt_key[0] = local;
    keys.encrypt_key[0] = peer;
    keys.local_node[0] = local;
    keys.peer_node[0] = peer;
    keys.fabric = local;
    return stack_session_new(from, keys);
}

bool send(
    const int context, const std::uint16_t exchange, const std::size_t size, const bool reliable) {
    const std::vector<std::uint8_t> payload(size);
    return stack_send(
        context, exchange, true, 1, 5, payload.data(), payload.size(), reliable, clock_ms);
}

/** @brief Connections that hold a slot without use (14). */
void test_idle() {
    std::array<tcp_pcb*, 4> peers{};
    for (auto& peer : peers)
        peer = peer_connects();
    check(peer_connects()->aborted, "a fifth connection is refused");
    check((peers[0]->so_options & SOF_KEEPALIVE) != 0, "a vanished peer is noticed");
    deliver(peers[1], {0x10, 0x00}); // An incomplete message earns no more time
    pass(59000);
    check(!peers[0]->aborted, "just before the end");
    pass(1000);
    for (const auto* const peer : peers)
        check(peer->aborted, "no session within a minute");
    check(!peer_connects()->aborted, "the slots are free again");
    pass(60000);
}

/** @brief A connection with a session stays, and its output has a limit (14, 17). */
void test_session() {
    tcp_pcb* const peer = peer_connects();
    deliver(peer, framed(hello(1)));
    const int handshake = next_context();
    check(handshake >= 0 && stack_transport(handshake) == 2, "handshake over TCP");
    const int context = session(handshake, 11, 12);
    pass(600000);
    check(!peer->aborted && stack_max_message(context) > 30000U, "an idle session is not cut");

    write_fails = true;
    check(send(context, 1, 100, true), "message taken");
    check(peer->written == 0U, "lwIP had no memory");
    write_fails = false;
    pass(500);
    check(peer->written > 100U, "tried again without an acknowledgement");

    const std::size_t large = stack_max_message(context);
    peer->room = 0;
    check(
        send(context, 2, large, true) && send(context, 3, large, true), "two large messages wait");
    check(!send(context, 4, large, true), "a third is refused");
    for (int count = 0; count < 12; ++count)
        take_output(peer);
    check(send(context, 5, large, true), "room again");
    peer->error(peer->argument, ERR_ABRT);
    peer->aborted = true;
    pass(1000);
    check(stack_max_message(context) == 0U && !send(context, 6, 1, true),
        "a session ends with its connection");

    tcp_pcb* const second = peer_connects();
    deliver(second, framed(hello(2)));
    const int other = session(next_context(), 13, 14);
    pass(120000);
    stack_session_remove(other);
    pass(30000);
    check(!second->aborted, "time for a new session");
    pass(31000);
    check(second->aborted, "closed without a session");
}

/** @brief Connections this device opens (10). */
void test_connect() {
    deliver_udp(hello(3), 3);
    const int via = next_context();
    int context = stack_connect(via);
    tcp_pcb* pcb = pcbs.back().get();
    check(context >= 0 && stack_transport(context) == 2, "connecting");
    check(send(context, 1, 10, true), "waits for the connection");
    pass(9500);
    check(!pcb->aborted, "time to connect");
    pass(1500);
    check(pcb->aborted && stack_max_message(context) == 0U, "no answer");

    context = stack_connect(via);
    pcb = pcbs.back().get();
    (void)pcb->connected(pcb->argument, pcb, ERR_OK);
    check(context >= 0 && !pcb->aborted, "connected");
    stack_session_remove(context);
    check(pcb->aborted && stack_max_message(context) == 0U, "a failed handshake closes it");
}

/** @brief Retransmission slots and lost messages (3). */
void test_reliable() {
    deliver_udp(hello(4), 4);
    const int context = session(next_context(), 15, 16);
    for (std::uint16_t exchange = 1; exchange <= 8U; ++exchange)
        check(send(context, exchange, 10, true), "a slot");
    check(!send(context, 9, 10, true), "no slot");
    check(send(context, 9, 10, false), "but room without repeats");
    pass(20000); // All are lost before the application asks
    unsigned lost = 0;
    for (int count = 0; count < 4; ++count) {
        pass(500);
        std::uint16_t exchange = 0;
        while (next_context(&exchange) == context)
            lost |= 1U << exchange;
    }
    check(lost == 0x1FEU, "every lost message is reported");
    check(send(context, 10, 10, true), "a slot again");
    stack_session_remove(context);
}

/** @brief Only a new message moves a session to another address (17). */
void test_address() {
    deliver_udp(hello(5), 5);
    const int handshake = next_context();
    const int here = session(handshake, 17, 18);
    const int there = session(handshake, 18, 17);
    const auto reply_goes_to = [here] {
        udp_sent.clear();
        check(send(here, 2, 1, false) && udp_sent.size() == 1U, "reply");
        return udp_sent.front().peer.address[15];
    };
    udp_sent.clear();
    check(send(there, 1, 1, false), "first message");
    const std::vector<std::uint8_t> message = udp_sent.front().data;
    deliver_udp(message, 6);
    check(next_context() == here && reply_goes_to() == 6U, "a new message moves it");
    deliver_udp(message, 7);
    check(next_context() == -1 && reply_goes_to() == 6U, "a repeated one does not");
}

/** @brief Send counters and the replay window of a session across restarts (2, 13). */
void test_restart() {
    deliver_udp(hello(6), 6);
    const int handshake = next_context();
    int here = session(handshake, 19, 20);
    const int there = session(handshake, 20, 19);
    std::array<std::uint8_t, kSessionRecordSize> record{};
    const auto store = [&] { return stack_session_export(here, record.data()) == record.size(); };
    // Sends as often as it may, and gives the counters of the first and the last message
    const auto send_all = [&](const unsigned limit) {
        udp_sent.clear();
        while (udp_sent.size() < limit && send(here, 1, 1, false)) {}
        std::array<std::uint32_t, 2> counters{};
        if (!udp_sent.empty()) {
            std::memcpy(&counters[0], udp_sent.front().data.data() + 4, 4);
            std::memcpy(&counters[1], udp_sent.back().data.data() + 4, 4);
        }
        return counters;
    };
    (void)stack_take_dirty_fabrics();
    (void)send_all(5000);
    check(store() && udp_sent.size() == 5000U, "no limit without a record in flash");
    stack_session_saved(here);
    (void)send_all(2000);
    check(stack_take_dirty_fabrics() == 0U, "early enough");
    const std::uint32_t last = send_all(5000)[1];
    check(udp_sent.size() == 2096U && stack_take_dirty_fabrics() == 1UL << 19U, "asks, then stops");
    const auto first_record = record;
    check(store() && !send(here, 1, 1, false), "a record that is not in flash does not count");
    stack_session_saved(here);
    check(send(here, 1, 1, false), "goes on with the next record");

    udp_sent.clear();
    check(send(there, 1, 1, false) && send(there, 1, 1, false), "two messages from the peer");
    const std::vector<std::uint8_t> older = udp_sent[0].data;
    const std::vector<std::uint8_t> newer = udp_sent[1].data;
    deliver_udp(newer, 6);
    check(next_context() == here && store(), "the newer one arrives");
    // Two restarts, the first without a save
    for (const auto& stored : {first_record, record}) {
        stack_session_remove(here);
        here = stack_session_import(stored.data(), stored.size(), clock_ms);
        check(!send(here, 1, 1, false) && stack_take_dirty_fabrics() == 1UL << 19U,
            "a restored session waits for its next record");
    }
    check(store(), "next record");
    stack_session_saved(here);
    check(send_all(1)[0] > last && udp_sent.size() == 1U, "above every counter before");
    deliver_udp(older, 6);
    deliver_udp(newer, 6);
    check(next_context() == -1, "nothing from before the restart");
    check(send(there, 1, 1, false), "a new message");
    deliver_udp(udp_sent.back().data, 6);
    check(next_context() == here, "a new one is taken");
}
} // namespace

int main() {
    check(stack_start(), "start");
    pass(1000);
    test_idle();
    test_session();
    test_connect();
    test_reliable();
    test_address();
    test_restart();
    platform::matter_tcp_close();
    if (failures == 0)
        std::puts("matter-stack: ok");
    return failures == 0 ? 0 : 1;
}
