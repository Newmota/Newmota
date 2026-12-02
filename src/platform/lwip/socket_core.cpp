/*
  socket_core.cpp - lwIP core access shared by the Berry sockets

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file socket_core.cpp
 * @brief Bridges the application task to the lwIP core for UDP and TCP sockets.
 */
#include "socket_core.h"

#include "newmota/platform/platform.h"
#include "newmota/platform/sockets.h"

extern "C" {
#include "lwip/err.h"
#include "lwip/dns.h"
#if !defined(PICO_ON_DEVICE)
#include "lwip/priv/tcpip_priv.h"
#include "lwip/tcpip.h"
#endif
}
#if defined(PICO_ON_DEVICE)
#include "pico/cyw43_arch.h"
#endif

#include <atomic>
#include <cstdint>

namespace newmota::platform {
namespace {

bool enabled{};

#if !defined(PICO_ON_DEVICE) && !LWIP_TCPIP_CORE_LOCKING
// One semaphore serves every socket, because only the application task waits on it. It stays
// allocated after the first use, so closing a socket needs no allocation.
bool core_done_created{};
sys_sem_t core_done{};

struct CoreWork {
    void (*function)(void*);
    void* argument;
};

void run_core_work(void* const argument) {
    const auto& work = *static_cast<const CoreWork*>(argument);
    work.function(work.argument);
    sys_sem_signal(&core_done);
}
#endif

enum class DnsState : std::uint8_t { failed, pending, resolved };

// DNS cannot be cancelled. A late reply only touches these slots, even after a VM is destroyed.
// Each lookup has a core-owned generation, so a reply to an abandoned lookup is ignored.
std::atomic<DnsState> dns_state{};
std::uintptr_t dns_generation{};
ip_addr_t dns_address{};

void dns_found(const char*, const ip_addr_t* const address, void* const generation) {
    if (reinterpret_cast<std::uintptr_t>(generation) != dns_generation)
        return;
    if (address != nullptr)
        dns_address = *address;
    dns_state.store(address != nullptr ? DnsState::resolved : DnsState::failed);
}

void start_dns(void* const argument) {
    const auto* const host = static_cast<const char*>(argument);
    ++dns_generation;
    const auto result =
        dns_gethostbyname(host, &dns_address, dns_found, reinterpret_cast<void*>(dns_generation));
    dns_state.store(result == ERR_OK           ? DnsState::resolved
                    : result == ERR_INPROGRESS ? DnsState::pending
                                               : DnsState::failed);
}

} // namespace

void sockets_enable() {
    enabled = true;
}

bool sockets_ready() {
#if !defined(PICO_ON_DEVICE) && !LWIP_TCPIP_CORE_LOCKING
    if (enabled && !core_done_created)
        core_done_created = sys_sem_new(&core_done, 0) == ERR_OK;
    return core_done_created;
#else
    return enabled;
#endif
}

void on_core(void (*function)(void*), void* const argument) {
#if defined(PICO_ON_DEVICE)
    cyw43_arch_lwip_begin();
    function(argument);
    cyw43_arch_lwip_end();
#elif LWIP_TCPIP_CORE_LOCKING
    LOCK_TCPIP_CORE();
    function(argument);
    UNLOCK_TCPIP_CORE();
#else
    // The SDK ports use stack-backed messages, so this needs no allocation either.
    static_assert(!LWIP_MPU_COMPATIBLE);
    CoreWork work{function, argument};
    (void)tcpip_send_msg_wait_sem(run_core_work, &work, &core_done);
#endif
}

bool resolve_host(const char* const host, ip_addr_t& address) {
    if (ipaddr_aton(host, &address))
        return true;
    on_core(start_dns, const_cast<char*>(host));
    const auto started = monotonic_milliseconds();
    auto state = dns_state.load();
    while (state == DnsState::pending && monotonic_milliseconds() - started < 1000U) {
        sleep_for_milliseconds(10U);
        state = dns_state.load();
    }
    if (state != DnsState::resolved)
        return false;
    address = dns_address;
    return true;
}

} // namespace newmota::platform
