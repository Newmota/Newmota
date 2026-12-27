/*
  network.cpp - Armino Wi-Fi station, SoftAP and scan adapter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file network.cpp
 * @brief Wi-Fi station, SoftAP and scan through the SDK's AP-side Wi-Fi API.
 *
 * The CP image owns the radio, the supplicant and the DHCP client and server. Each bk_wifi_* call
 * is a request to it that blocks the caller for up to two seconds (WDRV_CMDCFM_TIMEOUT,
 * ap/components/bk_wifi_driver/wdrv_tx.c). The request buffers are not locked between callers
 * (wdrv_get_cmd_buffer() in wdrv_main.c), so only the Newmota task calls this file. bk_init()
 * starts the driver, the event task and the network interface before Newmota runs.
 */

#include "newmota/platform/network.h"
#include "newmota/platform/platform.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>

extern "C" {
#include <components/event.h>
#include <components/netif.h>
#include <modules/wifi.h>

#include <net.h>

// Local copy of the station's last reported state (ap/components/bk_wifi_driver/wdrv_cntrl.c); its
// header is private to the SDK.
wifi_linkstate_reason_t mhdr_get_station_status(void);

// In the SDK's port/net.c, but not in its net.h.
void sta_set_default_netif(void);
}

namespace newmota::platform {
namespace {

constexpr char kAccessPointAddress[] = "192.168.4.1";
constexpr char kAccessPointSubnet[] = "255.255.255.0";
/** @brief The SDK's DEFAULT_CHANNEL_AP, which only its private bk_wifi_types.h declares. */
constexpr std::uint8_t kDefaultAccessPointChannel = 11U;
/**
 * @brief A scan that ends without an event, for example because a join replaced it, is given up
 * after this time. The CP waits up to 30 s for another scan to end before it starts this one
 * (wlan_sta_scan() in cp/components/bk_wifi/src/wifi_v2.c) and ends a silent scan after 10 s
 * (wpa_driver_scan2() in its driver_beken.c).
 */
constexpr std::uint32_t kScanLimitMilliseconds = 45'000U;

bool initialized{};
bool connecting{};
bool auth_failed{};
bool network_not_found{};
bool power_save{true}; // The mode Newmota asked for last.
bool scan_active{};
std::uint32_t scan_started{};
std::atomic<bool> scan_done{}; // Set by the SDK's event task.
std::array<char, kMaximumWifiSsidLength> configured_hostname{};

/** @brief One interface's address, read from the CP once because each read is a request. */
struct CachedMac final {
    std::array<std::uint8_t, 6> bytes{};
    bool valid{};
};

CachedMac station_mac;
CachedMac access_point_mac;

const std::uint8_t* read_mac(CachedMac& cache, bk_err_t (*const read)(std::uint8_t*)) {
    if (!cache.valid) {
        cache.valid = read(cache.bytes.data()) == BK_OK;
    }
    return cache.bytes.data();
}

/** @brief Runs in the SDK's event task when a requested scan ends. */
bk_err_t scan_done_callback(void*, event_module_t, int, void*) {
    scan_done.store(true);
    return BK_OK;
}

/** @brief Maps the SDK's security values to portable scan values. */
WifiEncryption encryption(const wifi_security_t security) {
    switch (security) {
    case WIFI_SECURITY_NONE:
        return WifiEncryption::open;
    case WIFI_SECURITY_WEP:
        return WifiEncryption::wep;
    case WIFI_SECURITY_WPA_TKIP:
    case WIFI_SECURITY_WPA_AES:
    case WIFI_SECURITY_WPA_MIXED:
        return WifiEncryption::wpa_psk;
    case WIFI_SECURITY_WPA2_TKIP:
    case WIFI_SECURITY_WPA2_AES:
    case WIFI_SECURITY_WPA2_MIXED:
        return WifiEncryption::wpa2_psk;
    case WIFI_SECURITY_WPA3_SAE:
        return WifiEncryption::wpa3_psk;
    case WIFI_SECURITY_WPA3_WPA2_MIXED:
        return WifiEncryption::wpa2_wpa3_psk;
    case WIFI_SECURITY_EAP:
        return WifiEncryption::wpa2_enterprise;
    case WIFI_SECURITY_TYPE_WAPI_PSK:
        return WifiEncryption::wapi_psk;
    default:
        return WifiEncryption::unknown;
    }
}

/** @brief Copies a bounded string into a null-terminated SDK field. */
template <std::size_t N> void copy_field(char (&destination)[N], const std::string_view source) {
    const auto count = std::min(source.size(), N - 1U);
    std::memcpy(destination, source.data(), count);
    destination[count] = '\0';
}

[[nodiscard]] std::int8_t bounded_rssi(const int rssi) {
    return static_cast<std::int8_t>(std::clamp(rssi, -127, 0));
}

/** @brief Fills the address fields of one interface from the AP image's own network stack. */
void read_addresses(NetworkInfo& result, const netif_if_t interface) {
    netif_ip4_config_t config{};
    if (bk_netif_get_ip4_config(interface, &config) != BK_OK) {
        return;
    }
    std::snprintf(result.address, sizeof result.address, "%s", config.ip);
    std::snprintf(result.gateway, sizeof result.gateway, "%s", config.gateway);
    std::snprintf(result.subnet, sizeof result.subnet, "%s", config.mask);
    std::snprintf(result.dns1, sizeof result.dns1, "%s", config.dns);
}

/**
 * @brief Gives the default route back to a station that has an address. A SoftAP takes it when it
 * starts, before bk_wifi_ap_start() returns.
 */
void restore_station_route() {
    if (sta_ip_is_start() != 0U) {
        sta_set_default_netif();
    }
}

} // namespace

NetworkResult initialize_wifi() {
    if (!initialized && bk_event_register_cb(EVENT_MOD_WIFI, EVENT_WIFI_SCAN_DONE,
                            &scan_done_callback, nullptr) != BK_OK) {
        return NetworkResult::failed;
    }
    initialized = true;
    return NetworkResult::success;
}

/**
 * @brief Switches the station's modem sleep. The CP ignores the request while its SoftAP runs
 * (bk_wlan_ps_enable() in cp/components/bk_wifi/src/wifi_v2.c), so stop_access_point() repeats it.
 */
NetworkResult set_wifi_power_save(const bool enabled) {
    power_save = enabled;
    const auto status = enabled ? bk_wifi_sta_pm_enable() : bk_wifi_sta_pm_disable();
    return status == BK_OK ? NetworkResult::success : NetworkResult::failed;
}

/** @brief The SDK runs both interfaces together; the SoftAP moves to the channel a station joins.
 */
WifiCapabilities wifi_capabilities() {
    return {true};
}

/**
 * @brief Joins one network. The CP disconnects a running station by itself when it gets a new
 * configuration, and joins at once.
 *
 * bk_wifi_sta_stop() is never used: it removes the station's network interface from the AP image
 * and nothing adds it again (ap/components/bk_wifi/src/wifi_api.c).
 */
NetworkResult connect_wifi(
    const std::string_view ssid, const std::string_view password, const WifiJoin /*join*/) {
    if (!initialized || ssid.empty() || ssid.size() > kMaximumWifiSsidLength ||
        password.size() > 64U) {
        return NetworkResult::failed;
    }
    wifi_sta_config_t config{};
    copy_field(config.ssid, ssid);
    copy_field(config.password, password);
    config.security = WIFI_SECURITY_AUTO;
    // The credentials stay in Newmota's settings: without this the CP also stores them in its own
    // flash records to join faster.
    config.is_not_support_auto_fci = 1U;
    // The CP repeats a failed join by itself, so a router that returns later is found. A lost
    // connection is reported instead, and Newmota connects again.
    config.disable_auto_reconnect_after_disconnect = true;
    // The CP reports no disconnection for a station that gets a new configuration.
    sta_ip_down();
    auth_failed = false;
    network_not_found = false;
    if (bk_wifi_sta_set_config(&config) != BK_OK || bk_wifi_sta_start() != BK_OK) {
        connecting = false;
        return NetworkResult::failed;
    }
    connecting = true;
    return NetworkResult::success;
}

/** @brief Starts a scan. Its done event names no scan, so only one may be pending at a time. */
NetworkResult wifi_scan_start() {
    if (!initialized) {
        return NetworkResult::unavailable;
    }
    if (scan_active || wifi_state() == WifiState::connecting) {
        return NetworkResult::busy;
    }
    scan_done.store(false);
    // Without an answer in time the CP still has the request and starts the scan later.
    if (const auto status = bk_wifi_scan_start(nullptr);
        status != BK_OK && status != BK_ERR_TIMEOUT) {
        return NetworkResult::failed;
    }
    scan_started = monotonic_milliseconds();
    scan_active = true;
    return NetworkResult::success;
}

NetworkResult wifi_scan_poll(
    WifiScanRecord* const results, const std::size_t capacity, std::size_t& count) {
    count = 0U;
    if (!scan_active) {
        return NetworkResult::unavailable;
    }
    const bool done = scan_done.load();
    if (!done && monotonic_milliseconds() - scan_started < kScanLimitMilliseconds) {
        return NetworkResult::busy;
    }
    scan_active = false;
    if (!done || (results == nullptr && capacity != 0U)) {
        return NetworkResult::failed;
    }
    // The list is in the CP's PSRAM heap until it is released. Neither image caches PSRAM.
    wifi_scan_result_t native{};
    if (bk_wifi_scan_get_result(&native) != BK_OK) {
        return NetworkResult::failed;
    }
    count = std::min(
        {static_cast<std::size_t>(std::max(native.ap_num, 0)), kMaximumWifiScanResults, capacity});
    for (std::size_t index = 0U; index < count; ++index) {
        auto& target = results[index];
        const auto& source = native.aps[index];
        const auto ssid_length = strnlen(source.ssid, target.ssid.size());
        std::memcpy(target.ssid.data(), source.ssid, ssid_length);
        target.ssid_length = static_cast<std::uint8_t>(ssid_length);
        std::memcpy(target.bssid.data(), source.bssid, target.bssid.size());
        target.channel = source.channel;
        target.rssi = bounded_rssi(source.rssi);
        target.encryption = encryption(source.security);
    }
    bk_wifi_scan_free_result(&native);
    return NetworkResult::success;
}

/**
 * @brief Cannot end a scan, because bk_wifi_scan_stop() would also end the station on the CP. The
 * scan stays pending, so its late event cannot end the next one.
 */
NetworkResult wifi_scan_cancel() {
    return scan_active ? NetworkResult::unavailable : NetworkResult::success;
}

/** @brief Reports whether the CP's DHCP client has delivered an address. */
WifiState wifi_state() {
    if (!initialized) {
        return WifiState::disabled;
    }
    if (sta_ip_is_start() != 0U) {
        connecting = false;
        return WifiState::connected;
    }
    const auto [state, reason] = mhdr_get_station_status();
    // The CP's next attempt overwrites the reason.
    if (reason == WIFI_REASON_WRONG_PASSWORD || reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT) {
        auth_failed = true;
    }
    if (reason == WIFI_REASON_NO_AP_FOUND) {
        network_not_found = true;
    }
    if (state == WIFI_LINKSTATE_STA_DISCONNECTED || state == WIFI_LINKSTATE_STA_CONNECT_FAILED) {
        connecting = false;
    }
    return connecting ? WifiState::connecting : WifiState::idle;
}

/** @brief Reports a credential refusal that wifi_state() has seen since the last connect. */
bool wifi_auth_failed() {
    return auth_failed;
}

/** @brief Reports a missing network that wifi_state() has seen since the last connect. */
bool wifi_network_not_found() {
    return network_not_found;
}

/** @brief The next connect_wifi() joins again without a radio restart. */
NetworkResult restart_wifi_radio() {
    return NetworkResult::unavailable;
}

WifiSnapshot wifi_snapshot() {
    const auto station = wifi_state();
    const bool access_point = uap_ip_is_start() != 0U;
    const bool station_on = station != WifiState::disabled;
    return {access_point ? (station_on ? WifiMode::station_access_point : WifiMode::access_point)
            : station_on ? WifiMode::station
                         : WifiMode::off,
        station, access_point ? AccessPointState::active : AccessPointState::disabled};
}

std::uint32_t device_id() {
    return device_id_from_mac(read_mac(station_mac, &bk_wifi_sta_get_mac));
}

/**
 * @brief Keeps the name for Newmota's own reports. The DHCP client runs on the CP with a fixed name
 * (cp/components/lwip_intf_v2_1/lwip-2.1.2/port/wlanif.c), and no request changes it.
 */
NetworkResult set_hostname(const std::string_view hostname) {
    if (hostname.empty() || hostname.size() >= configured_hostname.size()) {
        return NetworkResult::failed;
    }
    configured_hostname.fill('\0');
    std::memcpy(configured_hostname.data(), hostname.data(), hostname.size());
    return NetworkResult::unavailable;
}

/** @brief Starts the SoftAP beside the station; the CP runs its DHCP server. */
NetworkResult start_access_point(const std::string_view ssid, const std::string_view password) {
    if (!initialized || ssid.empty() || ssid.size() > kMaximumWifiSsidLength ||
        password.size() > 64U || (!password.empty() && password.size() < 8U)) {
        return NetworkResult::failed;
    }
    if (stop_access_point() != NetworkResult::success) {
        return NetworkResult::failed;
    }
    netif_ip4_config_t address{};
    copy_field(address.ip, kAccessPointAddress);
    copy_field(address.mask, kAccessPointSubnet);
    copy_field(address.gateway, kAccessPointAddress);
    copy_field(address.dns, kAccessPointAddress);
    wifi_ap_config_t config{};
    copy_field(config.ssid, ssid);
    copy_field(config.password, password);
    // For channel 0 the SDK would take the channel the radio is on, which a scan may have left
    // anywhere (wifi_ap_set_config() in ap/components/bk_wifi/src/wifi_api.c).
    WifiLink link{};
    config.channel = wifi_link(link) ? link.channel : kDefaultAccessPointChannel;
    config.security = password.empty() ? WIFI_SECURITY_NONE : WIFI_SECURITY_WPA2_AES;
    if (bk_netif_set_ip4_config(NETIF_IF_AP, &address) != BK_OK ||
        bk_wifi_ap_set_config(&config) != BK_OK || bk_wifi_ap_start() != BK_OK) {
        return NetworkResult::failed;
    }
    restore_station_route();
    return NetworkResult::success;
}

NetworkResult stop_access_point() {
    if (uap_ip_is_start() == 0U) {
        return NetworkResult::success;
    }
    if (bk_wifi_ap_stop() != BK_OK) {
        return NetworkResult::failed;
    }
    (void)set_wifi_power_save(power_save);
    return NetworkResult::success;
}

NetworkInfo network_info() {
    NetworkInfo result{};
    format_mac(result.mac, read_mac(station_mac, &bk_wifi_sta_get_mac));
    // Also while disconnected, as on ESP: Matter reads the name during commissioning over BLE.
    std::snprintf(result.hostname, sizeof result.hostname, "%s", configured_hostname.data());
    if (sta_ip_is_start() != 0U) {
        read_addresses(result, NETIF_IF_STA);
    }
    return result;
}

std::optional<std::int8_t> station_rssi() {
    wifi_link_status_t status{};
    if (wifi_state() != WifiState::connected || bk_wifi_sta_get_link_status(&status) != BK_OK) {
        return std::nullopt;
    }
    return bounded_rssi(status.rssi);
}

bool wifi_link(WifiLink& link) {
    wifi_link_status_t status{};
    if (wifi_state() != WifiState::connected || bk_wifi_sta_get_link_status(&status) != BK_OK) {
        return false;
    }
    std::memcpy(link.bssid, status.bssid, sizeof link.bssid);
    link.channel = status.channel;
    return true;
}

NetworkInfo access_point_info() {
    NetworkInfo result{};
    if (uap_ip_is_start() != 0U) {
        read_addresses(result, NETIF_IF_AP);
        std::snprintf(result.hostname, sizeof result.hostname, "%s", configured_hostname.data());
        format_mac(result.mac, read_mac(access_point_mac, &bk_wifi_ap_get_mac));
    }
    return result;
}

} // namespace newmota::platform
