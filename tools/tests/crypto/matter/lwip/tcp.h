/*
  tcp.h - the part of lwIP's raw TCP API that matter_tcp.cpp uses, for matter_stack_test.cpp

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
#pragma once

#include <cstddef>
#include <cstdint>

using u8_t = std::uint8_t;
using u16_t = std::uint16_t;
using u32_t = std::uint32_t;
using err_t = std::int8_t;

#define LWIP_TCP_KEEPALIVE 1
#define LWIP_IPV6_SCOPES 1
#define ERR_OK 0
#define ERR_MEM (-1)
#define ERR_VAL (-6)
#define ERR_ABRT (-13)
#define SOF_REUSEADDR 0x04
#define SOF_KEEPALIVE 0x08
#define TCP_WRITE_FLAG_COPY 1
#define IPADDR_TYPE_V6 6

struct ip6_addr {
    std::uint32_t addr[4];
    std::uint8_t zone;
};

struct ip_addr_t {
    ip6_addr v6;
};

struct pbuf {
    pbuf* next;
    void* payload;
    u16_t tot_len;
    u16_t len;
};
struct tcp_pcb;
using tcp_recv_fn = err_t (*)(void*, tcp_pcb*, pbuf*, err_t);
using tcp_sent_fn = err_t (*)(void*, tcp_pcb*, u16_t);
using tcp_poll_fn = err_t (*)(void*, tcp_pcb*);
using tcp_err_fn = void (*)(void*, err_t);
using tcp_accept_fn = err_t (*)(void*, tcp_pcb*, err_t);
using tcp_connected_fn = err_t (*)(void*, tcp_pcb*, err_t);

struct tcp_pcb {
    ip_addr_t remote_ip;
    u16_t remote_port;
    u8_t so_options;
    u32_t keep_idle, keep_intvl, keep_cnt;
    void* argument;
    tcp_recv_fn recv;
    tcp_sent_fn sent;
    tcp_poll_fn poll;
    tcp_err_fn error;
    tcp_connected_fn connected;
    std::size_t room; // of the send buffer
    std::size_t written;
    bool aborted;
};

#define IP6_ADDR_ANY nullptr
#define IP_IS_V6(address) ((void)(address), true)
#define IP_SET_TYPE_VAL(address, type) ((void)(address), (void)(type))
#define ip_2_ip6(address) (&(address)->v6)
#define ip6_addr_zone(address) ((address)->zone)
#define ip6_addr_set_zone(address, value) ((address)->zone = (value))
#define ip_set_option(pcb, option) ((pcb)->so_options |= (option))
#define tcp_sndbuf(pcb) ((pcb)->room)
#define tcp_nagle_disable(pcb) ((void)(pcb))

extern "C" {
u32_t sys_now();
void pbuf_free(pbuf* buffer);
tcp_pcb* tcp_new_ip_type(int type);
err_t tcp_bind(tcp_pcb* pcb, const ip_addr_t* address, u16_t port);
tcp_pcb* tcp_listen_with_backlog(tcp_pcb* pcb, int backlog);
void tcp_accept(tcp_pcb* pcb, tcp_accept_fn function);
void tcp_arg(tcp_pcb* pcb, void* argument);
void tcp_recv(tcp_pcb* pcb, tcp_recv_fn function);
void tcp_sent(tcp_pcb* pcb, tcp_sent_fn function);
void tcp_poll(tcp_pcb* pcb, tcp_poll_fn function, u8_t interval);
void tcp_err(tcp_pcb* pcb, tcp_err_fn function);
void tcp_recved(tcp_pcb* pcb, u16_t size);
void tcp_abort(tcp_pcb* pcb);
err_t tcp_close(tcp_pcb* pcb);
err_t tcp_connect(tcp_pcb* pcb, const ip_addr_t* address, u16_t port, tcp_connected_fn function);
err_t tcp_write(tcp_pcb* pcb, const void* data, u16_t size, u8_t flags);
err_t tcp_output(tcp_pcb* pcb);
err_t tcpip_callback_with_block(void (*function)(void*), void* argument, u8_t block);
}
