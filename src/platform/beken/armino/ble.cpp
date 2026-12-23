/*
  ble.cpp - BK7258 BLE adapter over the Armino host

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file ble.cpp
 * @brief Bounded legacy BLE over Beken's host library on the AP cores.
 *
 * The controller runs in the CP image; the host runs in its own task on either AP core and calls
 * back there. The host accepts one command at a time and does not lock that slot, so one worker
 * task issues every command, waits for its completion and runs the client and server jobs.
 * Callbacks only copy bounded data, answer the host and signal the worker.
 *
 * State::mutex guards what callbacks share with the worker and the application loop. The worker
 * never holds it while it calls the host. As on ESP, an outgoing link and an accepted one may exist
 * together. ble_stop() ends the worker, then the host, and frees everything the adapter allocated.
 */
#include "newmota/platform/ble.h"
#include "newmota/platform/ble_cache.h"
#include "newmota/platform/crypto_random.h"

#include "spinlock_guard.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <new>

#include "bearssl.h"

extern "C" {
#include <FreeRTOS.h>
#include <components/bluetooth/bk_ble.h>
#include <components/bluetooth/bk_dm_bluetooth.h>
#include <bt_feature_config.h>
#include <message_buffer.h>
#include <os/os.h>
#include <semphr.h>
#include <task.h>

// In the host library without a public declaration.
std::uint8_t app_ble_get_connhdl(std::uint8_t connection);
bt_feature_struct_t* get_bt_feature_config();
void* kernel_msg_alloc(
    std::uint16_t id, std::uint16_t destination, std::uint16_t source, std::uint16_t size);
void kernel_msg_free(void* message);
void kernel_msg_send_basic(std::uint16_t id, std::uint16_t destination, std::uint16_t source);
void kernel_msg_send(void* parameters);

void __real_kernel_msg_send(void* parameters);
void __real_gattc_send_complete_evt(
    std::uint8_t connection, std::uint8_t kind, std::uint8_t status);
}

namespace newmota::platform {
namespace {
constexpr unsigned kServices = 4, kCharacteristics = 12, kSubscriptions = 8, kWatches = 8;
constexpr unsigned kBonds = 3;               ///< As NimBLE keeps on ESP.
/** @brief Four full writes, the receive window of Matter's BTP, take 258 bytes each. ESP's 1024 bytes
 *  cannot hold them; the rest is for the small events in between.
 */
constexpr std::size_t kQueueBytes = 1152;
constexpr std::uint16_t kDescriptorSearch = 8;
constexpr TickType_t kTimeout = BK_MS_TO_TICKS(5000);
constexpr TickType_t kConnectTimeout = BK_MS_TO_TICKS(10000);
constexpr TickType_t kNotifyTimeout = BK_MS_TO_TICKS(15000);
constexpr TickType_t kSecurityTimeout = BK_MS_TO_TICKS(30000);
constexpr std::uint32_t kStackBytes = 4096; // rtos_create_thread() takes bytes.
constexpr std::uint16_t kPreferredMtu = 256; // as on ESP
constexpr std::uint8_t kNoActivity = 0xFF;
constexpr std::uint16_t kClientConfiguration = 0x2902; // CCC, the descriptor of a subscription
/** @brief The key distributions of a pairing: we want the peer's identity key, and have none. */
constexpr std::uint8_t kOurKeys = BK_BLE_GAP_KDIST_ENCKEY;
constexpr std::uint8_t kPeerKeys = BK_BLE_GAP_KDIST_ENCKEY | BK_BLE_GAP_KDIST_IDKEY;
constexpr std::uint8_t kBase[16] = {
    0xFB, 0x34, 0x9B, 0x5F, 0x80, 0, 0, 0x80, 0, 0x10, 0, 0, 0, 0, 0, 0};

/** @brief ATT and host status codes, as gattc_send_complete_evt() and the encryption report them. */
constexpr std::uint8_t kAttInsufficientAuthentication = 0x05;
constexpr std::uint8_t kAttNotFound = 0x0A;
constexpr std::uint8_t kAttInsufficientEncryption = 0x0F;
constexpr std::uint8_t kPeerLostKey = 0x22;
constexpr int kNoAnswer = -2; ///< State::status after a timeout, unlike any status of the host.

/** @brief Messages to the host's connection task. */
constexpr std::uint16_t kConnectionTask = 4;
constexpr std::uint16_t kBondCommand = 3602, kEncryptCommand = 3606, kEncryptConfirmation = 3608;

/** @brief Characteristic flags that need an authorization by the application. */
constexpr std::uint16_t kReadAuthorization = 0x800, kWriteAuthorization = 0x4000;
/** @brief NimBLE's NOTIFY_INDICATE_ENC: subscribing needs an encrypted link. */
constexpr std::uint16_t kSubscribeEncrypted = 0x8000;
constexpr std::uint8_t kPropertyRead = 0x02, kPropertyWriteCommand = 0x04, kPropertyWrite = 0x08,
                       kPropertyNotify = 0x10, kPropertyIndicate = 0x20;

/** @brief One queued event; the queue takes only the bytes in use. */
struct Event {
    BleEvent event;
    std::uint8_t data[255];
};

struct Watch {
    std::uint8_t address[6], type;
};

struct Subscription {
    std::uint16_t handle, uuid;
};

namespace cache = ble_cache;

/** @brief What a cached characteristic needs to skip its discovery. */
struct CachedCharacteristic {
    std::uint16_t handle;
    std::uint8_t properties;
};

struct Characteristic {
    std::uint8_t uuid[16], service, length;
    std::uint16_t flags, index, handle;
    std::uint8_t value[255];
};

struct Service {
    std::uint8_t uuid[16];
};

/** @brief What the next advertisement uses. */
struct Advertising {
    std::uint16_t interval_min, interval_max; ///< In 0.625 ms units; both 0 is the default.
    std::uint8_t mode;                        ///< 0 not connectable, otherwise undirected connectable.
    std::uint8_t data[31], data_size, response[31], response_size;
};

/** @brief Local server, allocated by the first request that needs it. */
struct Server {
    Service services[kServices];
    Characteristic characteristics[kCharacteristics];
    std::uint8_t service_count, characteristic_count;
    Advertising advertising;
    bool frozen, registered, enabled;
    bool paused; ///< Until the next advertisement request or the end of an accepted link.
};

/** @brief One connection, under State::mutex; the atomics are also read without it. */
struct Link {
    std::atomic<bool> up{}, sending{};
    std::atomic<bool> bonded{}; ///< The host got our bond with this peer, or made one with it.
    std::atomic<std::uint8_t> index{};
    bool securing{}; ///< A pairing or encryption is under way.
    std::uint8_t peer[6]{}, peer_type{};
    std::uint8_t ccc[kCharacteristics]{}; ///< What the peer subscribed to.
    BleConnectionInfo info{};
};

static_assert(sizeof(bk_ble_key_t) <= 255, "a bond must fit one event");

/** @brief A bond, with the peer's subscriptions, which outlast a link as on ESP. */
struct Bond {
    bk_ble_key_t key;
    std::uint8_t ccc[kCharacteristics];
};

/** @brief Scan settings, which commands may change while BLE is off; a start applies them. */
struct Config {
    std::atomic<unsigned> consumers{};
    BleScanParameters scan_parameters{kBleScanDefaults};
    bool scan_dirty{}; ///< Parameters changed; restart a running scan.
    Watch watches[kWatches]{};
    unsigned watch_count{};
};

/** @brief Working state, allocated by ble_start() and freed by ble_stop(). */
struct State {
    enum class Pending { none, command, mtu, discovery, read, write, service, security };
    std::atomic<bool> ready{}, failed{}, opened{}, running{}, completed{}, closing{}, quit{};
    std::atomic<bool> connecting{}, scanning{}, advertising{}, notified{};
    Link outgoing{}, accepted{};
    std::atomic<std::uint32_t> event_drops{}, scan_drops{};
    std::atomic<std::uint32_t> cache_generation{}; ///< Advanced when cached handles may be stale.
    std::atomic<std::uint16_t> service_changed{};  ///< Its handle while indicated to us, or 0.
    std::atomic<std::uint8_t> att_status{};        ///< Of the last finished client procedure.
    std::atomic<bool> worker_exited{};
    SemaphoreHandle_t mutex{}, signal{};
    MessageBufferHandle_t events{};
    beken_thread_t worker{};
    BleRequest request{};
    BleEvent completion{};
    std::uint8_t last_operation{};
    std::uint16_t last_error{};

    // Shared with callbacks, under the mutex.
    Pending pending{Pending::none};
    ble_cmd_t command{BLE_CMD_NONE};
    int status{};
    Link* link{&outgoing}; ///< The one the current client job runs over.
    std::uint8_t local[6]{}, public_address[6]{};
    bool random_address{};
    std::uint32_t pin{};
    Bond bonds[kBonds]{}; ///< The oldest first.
    std::uint8_t bond_count{};
    BleAdvertisement advertisement{};
    bool advertisement_present{}, advertisement_waiting{}, scan_active{};
    TickType_t advertisement_time{};
    Subscription subscriptions[kSubscriptions]{};
    Server* server{};
    std::uint16_t service_start{};
    bool listing{}, found{}, overflow{};
    std::uint8_t wanted[16]{}; ///< The characteristic a non-listing discovery looks for.
    std::uint16_t first{}, last{}, handle{}, ccc{}, properties{};
    std::uint32_t next{};
    std::uint8_t count{};
    std::uint8_t* output{};
    std::size_t used{}, capacity{};

    // The worker's own.
    std::uint8_t scan_index{kNoActivity}, advertising_index{kNoActivity};
    bool connectable{}; ///< What the created advertising is.
    std::uint8_t peer[6]{}, peer_type{}; ///< Of the outgoing link, as the script staged it.
    bool watching{};
    TickType_t rssi_time{};
    cache::Cache<CachedCharacteristic> cache{};
    ble_attm_desc_t* attributes{}; ///< The host reads it until it has built the service.
};

Config config;
SPINLOCK_SECTION volatile spinlock_t config_lock = SPIN_LOCK_INIT;
State* st{};

/** @brief Holds State::mutex. */
struct Lock {
    Lock() { xSemaphoreTake(st->mutex, portMAX_DELAY); }

    ~Lock() { xSemaphoreGive(st->mutex); }

    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
};

void reverse(const std::uint8_t* from, std::uint8_t* to) {
    for (unsigned i = 0; i < 6; ++i)
        to[i] = from[5 - i];
}

std::uint16_t short_uuid(const std::uint8_t* uuid) {
    return static_cast<std::uint16_t>(uuid[12] | (uuid[13] << 8));
}

bool short_form(const std::uint8_t* uuid) {
    return std::memcmp(uuid, kBase, 12) == 0 && uuid[14] == 0 && uuid[15] == 0;
}

/** @brief Expands a UUID the host reported to 128 bits. */
void expand_uuid(const std::uint8_t* from, std::uint8_t size, std::uint8_t* uuid) {
    if (size == 16) {
        std::memcpy(uuid, from, 16);
        return;
    }
    std::memcpy(uuid, kBase, 16);
    std::memcpy(uuid + 12, from, std::min<std::size_t>(size, 4));
}

/** @brief Polls for what callbacks or the worker change, in steps of 10 ms. */
template <class Condition> bool wait_until(Condition condition, TickType_t timeout = kTimeout) {
    const auto started = xTaskGetTickCount();
    while (!condition()) {
        if (xTaskGetTickCount() - started >= timeout)
            return false;
        vTaskDelay(BK_MS_TO_TICKS(10));
    }
    return true;
}

/** @brief Queues an event. Needs the mutex. */
void post(std::uint8_t operation, std::uint16_t uuid = 0, std::uint16_t handle = 0,
    const void* data = nullptr, std::size_t size = 0, std::uint16_t error = 0) {
    if (!st->opened || st->failed)
        return;
    if (size > 255) {
        ++st->event_drops;
        return;
    }
    Event event{{error, operation, uuid, handle, static_cast<std::uint16_t>(size)}, {}};
    if (size != 0)
        std::memcpy(event.data, data, size);
    const auto bytes = offsetof(Event, data) + size;
    if (xMessageBufferSend(st->events, &event, bytes, 0) != bytes)
        ++st->event_drops;
}

/** @brief Adds to the reply of the running job. Needs the mutex. */
void append(const void* bytes, std::size_t size) {
    if (size == 0 || st->output == nullptr)
        return;
    if (size > st->capacity - st->used) {
        st->overflow = true;
        return;
    }
    std::memcpy(st->output + st->used, bytes, size);
    st->used += size;
}

void append_uuid(const std::uint8_t* uuid) {
    const std::uint8_t size = short_form(uuid) ? 2 : 16;
    const std::uint8_t bits = size * 8;
    append(&bits, 1);
    append(size == 2 ? uuid + 12 : uuid, size);
}

/** @brief Ends the worker's wait if it waits for this. Needs the mutex. */
void finish(int status, State::Pending pending) {
    if (st->pending != pending)
        return;
    st->status = status;
    st->pending = State::Pending::none;
    xSemaphoreGive(st->signal);
}

void begin(State::Pending pending, ble_cmd_t command = BLE_CMD_NONE) {
    Lock lock;
    xSemaphoreTake(st->signal, 0);
    st->status = -1;
    st->pending = pending;
    st->command = command;
}

void cancel() {
    Lock lock;
    st->pending = State::Pending::none;
}

/** @brief Waits for finish(). Closing ends the waits that are longer than the default. */
bool await(TickType_t timeout = kTimeout) {
    const auto started = xTaskGetTickCount();
    while (xSemaphoreTake(st->signal, BK_MS_TO_TICKS(100)) != pdTRUE) {
        if (xTaskGetTickCount() - started < timeout && !(st->closing && timeout > kTimeout))
            continue;
        cancel(); // a late callback finds nothing to finish
        st->status = kNoAnswer;
        return false;
    }
    return st->status == 0;
}

/** @brief Runs one host command to its completion. A lost completion leaves the host's only
 *  command slot taken, so it disables the adapter until the next start.
 */
template <class Function> bool command(ble_cmd_t command, Function function) {
    if (st->failed)
        return false;
    begin(State::Pending::command, command);
    if (function() != BK_ERR_BLE_SUCCESS) {
        cancel();
        return false;
    }
    if (xSemaphoreTake(st->signal, kTimeout) != pdTRUE) {
        cancel();
        st->failed = true;
        return false;
    }
    return st->status == 0;
}

void command_done(ble_cmd_t command, ble_cmd_param_t* result) {
    Lock lock;
    if (command == st->command)
        finish(static_cast<int>(result->status), State::Pending::command);
}

// ---- Bond and security

/** @brief Whether a resolvable private address was made with this identity key. */
bool resolves(const std::uint8_t* irk, const std::uint8_t* address) {
    if ((address[5] & 0xC0) != 0x40)
        return false;
    std::uint8_t key[16], block[16]{}, vector[16]{};
    std::reverse_copy(irk, irk + 16, key);
    block[13] = address[5];
    block[14] = address[4];
    block[15] = address[3];
    br_aes_small_cbcenc_keys context;
    br_aes_small_cbcenc_init(&context, key, sizeof(key));
    br_aes_small_cbcenc_run(&context, vector, block, sizeof(block));
    return block[13] == address[2] && block[14] == address[1] && block[15] == address[0];
}

bool has_identity(const bk_ble_key_t& key) {
    return std::any_of(key.pirk.irk, key.pirk.irk + 16, [](std::uint8_t byte) { return byte != 0; });
}

/** @brief The bond with this peer, or null. Needs the mutex. */
Bond* find_bond(const std::uint8_t* address, std::uint8_t type) {
    for (auto* bond = st->bonds; bond != st->bonds + st->bond_count; ++bond) {
        const auto& key = bond->key;
        if (key.peer_addr_type == type && std::memcmp(key.peer_addr, address, 6) == 0)
            return bond;
        if (has_identity(key) &&
            ((key.pirk.addr_type == type && std::memcmp(key.pirk.id_addr, address, 6) == 0) ||
                (type == 1 && resolves(key.pirk.irk, address))))
            return bond;
    }
    return nullptr;
}

/** @brief Removes a bond. Needs the mutex. */
void remove_bond(Bond* bond) {
    std::move(bond + 1, st->bonds + st->bond_count, bond);
    --st->bond_count;
}

/** @brief Keeps a bond in place of the peer's last one, or of the oldest when all places are taken,
 *  as on ESP. Needs the mutex.
 */
Bond& keep_bond(const bk_ble_key_t& key) {
    auto* known = find_bond(key.peer_addr, key.peer_addr_type);
    if (known == nullptr && has_identity(key))
        known = find_bond(key.pirk.id_addr, key.pirk.addr_type);
    if (known == nullptr) {
        if (st->bond_count == kBonds)
            remove_bond(st->bonds);
        known = &st->bonds[st->bond_count++];
        *known = {};
    }
    known->key = key;
    return *known;
}

/** @brief Drops the bond before the peer pairs again, as on ESP. Needs the mutex. */
void forget_bond(Link& link) {
    if (auto* bond = find_bond(link.peer, link.peer_type))
        remove_bond(bond);
    link.bonded = false;
}

std::uint16_t connection_task(std::uint8_t connection) {
    return static_cast<std::uint16_t>((app_ble_get_connhdl(connection) << 8) | kConnectionTask);
}

/** @brief Pairs as the central, or asks the central for it. With a bond it encrypts instead. */
bool start_security(std::uint8_t connection) {
    return bk_ble_create_bond_ext(connection, GAP_AUTH_REQ_SEC_CON_BOND,
               BK_BLE_GAP_IO_CAP_KB_DISPLAY, GAP_NO_SEC, GAP_OOB_AUTH_DATA_NOT_PRESENT, kOurKeys,
               kPeerKeys) == BK_ERR_BLE_SUCCESS;
}

/** @brief Pairs as the central although the host has a bond for the link, for which the SDK has no
 *  call. This is the message that bk_ble_create_bond_ext() sends without a bond.
 */
bool start_new_pairing(std::uint8_t connection) {
    const std::uint8_t command[8] = {10, BK_BLE_GAP_IO_CAP_KB_DISPLAY,
        GAP_OOB_AUTH_DATA_NOT_PRESENT, GAP_AUTH_REQ_SEC_CON_BOND, 16, kOurKeys, kPeerKeys,
        GAP_NO_SEC};
    auto* message =
        kernel_msg_alloc(kBondCommand, connection_task(connection), 0, sizeof(command));
    std::memcpy(message, command, sizeof(command));
    kernel_msg_send(message);
    return true;
}

/** @brief Copies the peer's identity into the connection snapshot. Needs the mutex. */
void describe_bond(Link& link) {
    auto& info = link.info;
    const auto* bond = find_bond(link.peer, link.peer_type);
    info.has_irk = bond != nullptr && has_identity(bond->key);
    if (info.has_irk) {
        std::memcpy(info.irk, bond->key.pirk.irk, sizeof(info.irk));
        reverse(bond->key.pirk.id_addr, info.peer_id_address);
    }
}

// ---- Links

/** @brief The open link with this index of the host, or null. */
Link* find_link(std::uint8_t connection) {
    for (auto* link : {&st->outgoing, &st->accepted})
        if (link->up && link->index == connection)
            return link;
    return nullptr;
}

/** @brief The link client jobs run over: the accepted central if any, else the outgoing link. */
Link& active_link() {
    return st->accepted.up ? st->accepted : st->outgoing;
}

/** @brief A link came or went: nothing learned about the previous peer's database still holds. */
void link_changed() {
    st->service_changed = 0;
    ++st->cache_generation;
}

/** @brief Clears an ended link and fails the procedure that ran over it. Needs the mutex. */
void link_ended(Link& link) {
    link.up = false;
    link.sending = false;
    link.bonded = false;
    link.securing = false;
    link.info = {};
    link_changed();
    for (auto& subscription : st->subscriptions)
        subscription = {};
    if (&link != st->link)
        return;
    for (const auto pending : {State::Pending::mtu, State::Pending::discovery, State::Pending::read,
             State::Pending::write, State::Pending::security})
        finish(-1, pending);
}

/** @brief Asks for other connection parameters; intervals count 1.25 ms, the timeout 10 ms. */
void update_parameters(
    const Link& link, std::uint16_t minimum, std::uint16_t maximum, std::uint16_t timeout) {
    ble_conn_param_t parameters{};
    parameters.intv_min = minimum;
    parameters.intv_max = maximum;
    parameters.sup_to = timeout;
    (void)bk_ble_update_param(link.index, &parameters);
}

// ---- Host callbacks, on the host's task and under the mutex

void on_report(const ble_recv_adv_t& report) {
    const auto type = report.evt_type & REPORT_INFO_REPORT_TYPE_MASK;
    const bool response = type == REPORT_TYPE_SCAN_RSP_LEG;
    if (type != REPORT_TYPE_ADV_LEG && !response)
        return;
    bool watched;
    {
        armino::SpinlockGuard guard{config_lock};
        watched = config.watch_count == 0;
        for (unsigned i = 0; i < config.watch_count; ++i)
            watched |= (config.watches[i].type & 1) == (report.adv_addr_type & 1) &&
                       std::memcmp(config.watches[i].address, report.adv_addr, 6) == 0;
    }
    if (!watched)
        return;
    auto& advertisement = st->advertisement;
    const auto length = std::min<std::uint8_t>(report.data_len, 31);
    std::uint8_t address[6];
    reverse(report.adv_addr, address);
    if (st->advertisement_present) {
        if (st->advertisement_waiting && response &&
            advertisement.address_type == report.adv_addr_type &&
            std::memcmp(advertisement.address, address, 6) == 0) {
            std::memcpy(advertisement.payload + advertisement.length, report.data, length);
            advertisement.length += length;
        } else {
            ++st->scan_drops;
        }
        st->advertisement_waiting = false;
        return;
    }
    std::memcpy(advertisement.address, address, 6);
    advertisement.address_type = report.adv_addr_type;
    advertisement.rssi = report.rssi;
    advertisement.length = length;
    std::memcpy(advertisement.payload, report.data, length);
    st->advertisement_present = true;
    st->advertisement_waiting =
        st->scan_active && !response && (report.evt_type & REPORT_INFO_SCAN_ADV_BIT) != 0;
    st->advertisement_time = xTaskGetTickCount();
}

void on_connect(const ble_conn_ind_t& connection, bool master) {
    auto& link = master ? st->outgoing : st->accepted;
    // One link per role. An attempt that was given up may still have connected.
    if (!st->opened || st->failed || st->closing || link.up || (master && !st->connecting)) {
        bk_ble_disconnect(connection.conn_idx);
        return;
    }
    link.index = connection.conn_idx;
    std::memcpy(link.peer, connection.peer_addr, 6);
    link.peer_type = connection.peer_addr_type;
    link.bonded = find_bond(link.peer, link.peer_type) != nullptr;
    link.sending = false;
    link.securing = false;
    std::fill(std::begin(link.ccc), std::end(link.ccc), 0);
    link.info = {};
    link.info.present = true;
    link.info.master = master;
    link.info.mtu = 23;
    reverse(connection.peer_addr, link.info.peer_address);
    reverse(connection.peer_addr, link.info.peer_id_address);
    describe_bond(link);
    link_changed();
    link.up = true;
    if (master) {
        st->connecting = false;
        return;
    }
    post(227, 0, 0, connection.peer_addr, 6);
    if (st->server == nullptr)
        return;
    const auto& advertising = st->server->advertising;
    if (advertising.interval_min != 0 && advertising.interval_max != 0) // 0.625 ms to 1.25 ms units
        update_parameters(link, advertising.interval_min >> 1, advertising.interval_max >> 1, 400);
}

void on_disconnect(const ble_discon_ind_t& event) {
    auto* link = find_link(event.conn_idx);
    if (link == nullptr)
        return;
    link_ended(*link);
    if (link == &st->outgoing) {
        if (!st->running)
            post(5, 0, 0, nullptr, 0, event.reason);
        return;
    }
    post(228);
    if (st->server != nullptr)
        st->server->paused = false;
}

/** @brief What a peer subscribed to on a local characteristic: bit 0 notifications, 1 indications. */
std::uint8_t& subscribed(Link& link, const Characteristic& characteristic) {
    return link.ccc[&characteristic - st->server->characteristics];
}

Characteristic* local_characteristic(std::uint16_t service, std::uint16_t index) {
    if (st->server != nullptr)
        for (unsigned i = 0; i < st->server->characteristic_count; ++i) {
            auto& characteristic = st->server->characteristics[i];
            if (characteristic.service == service && characteristic.index != 0 &&
                (characteristic.index == index ||
                    (characteristic.index + 1 == index && (characteristic.flags & 0x30) != 0)))
                return &characteristic;
        }
    return nullptr;
}

/** @brief Answers every read: an unanswered one would block the peer's ATT channel. */
void on_read(const ble_read_req_t& request) {
    auto* characteristic = local_characteristic(request.prf_id, request.att_idx);
    std::uint8_t* value = nullptr;
    std::uint8_t ccc[2]{};
    std::uint32_t size = 0;
    auto* link = find_link(request.conn_idx);
    if (characteristic != nullptr && characteristic->index == request.att_idx) {
        value = characteristic->value;
        size = characteristic->length;
        post(221, short_uuid(characteristic->uuid), characteristic->handle);
    } else if (characteristic != nullptr && link != nullptr) {
        ccc[0] = subscribed(*link, *characteristic);
        value = ccc;
        size = sizeof(ccc);
    }
    bk_ble_read_response_value(
        request.conn_idx, size, value != nullptr ? value : ccc, request.prf_id, request.att_idx);
}

/** @brief The host has already accepted the write towards the peer. */
void on_write(const ble_write_req_t& request) {
    auto* characteristic = local_characteristic(request.prf_id, request.att_idx);
    auto* link = find_link(request.conn_idx);
    if (link == nullptr || characteristic == nullptr || request.len > 255)
        return;
    if (characteristic->index != request.att_idx) {
        if (request.len == 0)
            return;
        auto& bits = subscribed(*link, *characteristic);
        bits = request.value[0] & 3;
        if (link->bonded && link->info.encrypted)
            if (auto* bond = find_bond(link->peer, link->peer_type))
                bond->ccc[characteristic - st->server->characteristics] = bits;
        post(static_cast<std::uint8_t>(223 + bits), short_uuid(characteristic->uuid),
            characteristic->handle);
        return;
    }
    if (request.len != 0)
        std::memcpy(characteristic->value, request.value, request.len);
    characteristic->length = static_cast<std::uint8_t>(request.len);
    post(222, short_uuid(characteristic->uuid), characteristic->handle, request.value, request.len);
}

void on_sent(const bk_ble_gatt_cmp_evt_t& event) {
    auto* link = find_link(event.conn_idx);
    if (link == nullptr)
        return;
    link->sending = false;
    if (const auto* characteristic = local_characteristic(event.prf_id, event.att_id)) {
        const int status = event.status;
        post(229, short_uuid(characteristic->uuid), characteristic->handle, &status, sizeof(status));
    }
}

/** @brief A central wants to pair, on its own or because secure() asked for it. As on ESP it may,
 *  and an old bond goes first.
 */
void on_pairing_request(std::uint8_t connection) {
    auto* link = find_link(connection);
    if (link == nullptr) { // on_connect() is closing it
        bk_ble_reject_pairing(connection);
        return;
    }
    forget_bond(*link);
    link->securing = true;
    bk_ble_sec_send_auth_mode_ext(connection, GAP_AUTH_REQ_SEC_CON_BOND,
        BK_BLE_GAP_IO_CAP_KB_DISPLAY, GAP_NO_SEC, GAP_OOB_AUTH_DATA_NOT_PRESENT, kPeerKeys, kOurKeys);
}

/** @brief A peripheral without a bond asks for security: pair, as on ESP. */
void on_security_request(std::uint8_t connection) {
    auto* link = find_link(connection);
    if (link != nullptr && !link->securing)
        link->securing = start_security(connection);
}

/** @brief A pairing or encryption ended. Needs the mutex. */
void security_done(Link& link, int status) {
    link.securing = false;
    if (&link == st->link)
        finish(status, State::Pending::security);
}

/** @brief Decides about host messages that use a stored key: only a bond of ours with the peer
 *  counts. Without the mutex, because the host also sends from inside callbacks.
 *  @return Whether the message may be sent.
 */
bool admit_message(std::uint16_t id, std::uint16_t destination, std::uint16_t source,
    std::uint8_t* parameters) {
    if (id != kEncryptConfirmation && (id != kEncryptCommand || source != 0))
        return true; // the host also sends itself the command, with a source, for a central
    bool bonded = false;
    if (st != nullptr)
        for (const auto* link : {&st->outgoing, &st->accepted})
            bonded |= link->up && link->bonded && connection_task(link->index) == destination;
    // Encrypting as the central: from secure(), or from the host when a bonded peripheral asks.
    if (id == kEncryptCommand)
        return bonded;
    // The answer to a central that encrypts. For a key the host does not know it offers an all-zero
    // one of size 0, which anyone could use.
    if (!bonded || parameters[17] == 0)
        parameters[0] = 0;
    return true;
}

/** @brief A link is encrypted with its bond: operation 230, and the peer's subscriptions hold again.
 *  Needs the mutex.
 */
void bond_used(Link& link) {
    const auto* bond = find_bond(link.peer, link.peer_type);
    if (bond == nullptr)
        return;
    post(230, 0, 0, &bond->key, sizeof(bond->key));
    if (st->server == nullptr)
        return;
    for (unsigned c = 0; c < st->server->characteristic_count; ++c) {
        if (bond->ccc[c] == 0 || bond->ccc[c] == link.ccc[c])
            continue;
        link.ccc[c] = bond->ccc[c];
        const auto& characteristic = st->server->characteristics[c];
        post(static_cast<std::uint8_t>(223 + link.ccc[c]), short_uuid(characteristic.uuid),
            characteristic.handle);
    }
}

/** @brief A pairing made a bond. The key names its link by the peer's address. */
void on_key(const bk_ble_key_t& key) {
    for (auto* link : {&st->outgoing, &st->accepted}) {
        if (!link->up || link->peer_type != key.peer_addr_type ||
            std::memcmp(link->peer, key.peer_addr, 6) != 0)
            continue;
        auto& bond = keep_bond(key);
        std::copy(std::begin(link->ccc), std::end(link->ccc), bond.ccc);
        link->bonded = true;
        link->info.authenticated = (key.auth & GAP_AUTH_MITM) != 0;
        describe_bond(*link);
        bond_used(*link);
        return;
    }
}

void on_notice(ble_notice_t notice, void* parameter) {
    Lock lock;
    switch (notice) {
    case BLE_5_REPORT_ADV:
        on_report(*static_cast<const ble_recv_adv_t*>(parameter));
        break;
    case BLE_5_ADV_STOPPED_EVENT:
        // Also when a peer connected; the activity stays and can start again.
        st->advertising = false;
        break;
    case BLE_5_SCAN_STOPPED_EVENT:
        st->scanning = false;
        break;
    case BLE_5_CONNECT_EVENT:
    case BLE_5_INIT_CONNECT_EVENT:
        on_connect(*static_cast<const ble_conn_ind_t*>(parameter), notice == BLE_5_INIT_CONNECT_EVENT);
        break;
    case BLE_5_INIT_CONNECT_FAILED_EVENT:
        st->connecting = false;
        break;
    case BLE_5_DISCONNECT_EVENT:
    case BLE_5_INIT_DISCONNECT_EVENT:
        on_disconnect(*static_cast<const ble_discon_ind_t*>(parameter));
        break;
    case BLE_5_MTU_CHANGE: {
        const auto& change = *static_cast<const ble_mtu_change_t*>(parameter);
        if (auto* link = find_link(change.conn_idx))
            link->info.mtu = change.mtu_size;
        break;
    }
    case BLE_5_READ_RSSI_CMPL_EVENT: {
        const auto& result = *static_cast<const ble_read_rssi_rsp_t*>(parameter);
        if (auto* link = find_link(result.conn_idx)) {
            link->info.has_rssi = true;
            link->info.rssi = result.rssi;
        }
        break;
    }
    case BLE_5_GAP_CMD_CMP_EVENT: {
        const auto& result = *static_cast<const ble_cmd_cmp_evt_t*>(parameter);
        if (result.cmd == BLE_SET_MAX_MTU) {
            if (st->command == BLE_SET_MAX_MTU)
                finish(result.status, State::Pending::command);
        } else if (auto* link = find_link(result.conn_idx)) {
            if (result.cmd == BLE_CONN_UPDATE_MTU && link == st->link)
                finish(result.status, State::Pending::mtu);
            else if (result.cmd == BLE_CONN_ENCRYPT && result.status != 0)
                security_done(*link, result.status);
        }
        break;
    }
    case BLE_5_CREATE_DB: {
        const auto& result = *static_cast<const ble_create_db_t*>(parameter);
        st->service_start = result.start_hdl;
        finish(result.status, State::Pending::service);
        break;
    }
    case BLE_5_READ_EVENT:
        on_read(*static_cast<const ble_read_req_t*>(parameter));
        break;
    case BLE_5_WRITE_EVENT:
        on_write(*static_cast<const ble_write_req_t*>(parameter));
        break;
    case BLE_5_ATT_INFO_REQ: {
        // Only prepared writes ask. The host joins their parts and checks the size of the value, but
        // on_write() does not learn the offset: a length of 0 makes the host refuse all but 0.
        auto& request = *static_cast<ble_att_info_req_t*>(parameter);
        request.length = 0;
        request.status = 0;
        break;
    }
    case BLE_5_TX_DONE:
        on_sent(*static_cast<const bk_ble_gatt_cmp_evt_t*>(parameter));
        break;
    case BLE_5_BOND_INFO_REQ_EVENT: {
        // The host keeps no bond of its own and asks before it reports the connection.
        auto& request = *static_cast<bk_ble_bond_info_req_t*>(parameter);
        if (const auto* bond = find_bond(request.key.peer_addr, request.key.peer_addr_type)) {
            request.key_found = 1;
            request.key = bond->key;
        }
        break;
    }
    case BLE_5_PAIRING_REQ:
        on_pairing_request(static_cast<const ble_smp_ind_t*>(parameter)->conn_idx);
        break;
    case BLE_5_PAIRING_SECURITY_REQ_EVENT:
        on_security_request(static_cast<const ble_smp_ind_t*>(parameter)->conn_idx);
        break;
    case BLE_5_PARING_PASSKEY_REQ: {
        const auto connection = static_cast<const ble_smp_ind_t*>(parameter)->conn_idx;
        bk_ble_passkey_send(connection, find_link(connection) != nullptr, st->pin);
        break;
    }
    case BLE_5_PARING_NUMBER_COMPARE_REQ_EVENT: {
        // Match ESP's noninteractive numeric-confirmation policy.
        const auto connection = static_cast<const ble_smp_ind_t*>(parameter)->conn_idx;
        bk_ble_number_compare_send(connection, find_link(connection) != nullptr);
        break;
    }
    case BLE_5_PAIRING_SUCCEED:
        if (auto* link = find_link(static_cast<const ble_smp_ind_t*>(parameter)->conn_idx)) {
            link->info.encrypted = true;
            security_done(*link, 0);
        }
        break;
    case BLE_5_KEY_EVENT:
        on_key(*static_cast<const bk_ble_key_t*>(parameter));
        break;
    case BLE_5_PAIRING_FAILED:
        // The host closes the link next.
        if (auto* link = find_link(static_cast<const ble_smp_ind_t*>(parameter)->conn_idx))
            security_done(*link, -1);
        break;
    case BLE_5_ENCRYPT_EVENT: {
        // The status is the level the link reached.
        const auto& result = *static_cast<const ble_smp_ind_t*>(parameter);
        if (auto* link = find_link(result.conn_idx)) {
            link->info.encrypted = true;
            link->info.authenticated = (result.status & GAP_AUTH_MITM) != 0;
            if (link->bonded)
                bond_used(*link);
            security_done(*link, 0);
        }
        break;
    }
    default:
        break;
    }
}

/** @brief Reads and writes of the client, and what subscribed peers send. */
void on_value(CHAR_TYPE type, std::uint8_t connection, std::uint16_t handle, std::uint16_t size,
    std::uint8_t* value) {
    Lock lock;
    switch (type) {
    case CHARAC_READ:
        if (st->pending == State::Pending::read)
            append(value, size);
        return;
    case CHARAC_READ_DONE:
        finish(st->att_status, State::Pending::read);
        return;
    case CHARAC_WRITE_DONE:
        finish(st->att_status, State::Pending::write);
        return;
    default:
        break;
    }
    // The host derives the index from the task that created the link, so it is right only for an
    // outgoing one; for an accepted link it is that of no connection.
    auto& link = st->outgoing.up && (!st->accepted.up || st->outgoing.index == connection)
                     ? st->outgoing
                     : st->accepted;
    if (!link.up)
        return;
    const bool notify = type == CHARAC_NOTIFY;
    const Subscription* selected = nullptr;
    for (const auto& subscription : st->subscriptions)
        if (subscription.handle == handle)
            selected = &subscription;
    // Service Changed may also arrive on a configuration the peer kept from an earlier bond or
    // that a script subscribed. Erring towards forgetting costs one rediscovery.
    const bool watched = handle == st->service_changed;
    if (watched || (!notify && (selected == nullptr || selected->uuid == cache::kServiceChangedUuid)))
        ++st->cache_generation;
    if (!watched || selected != nullptr) { // else only our own watch asked for it
        st->notified = true;
        post(103, selected != nullptr ? selected->uuid : 0, handle, value, size);
    }
    if (!notify) {
        // The host leaves the confirmation to the application but exports no call for it. This is
        // GATTC_EVENT_CFM to its GATT client task (3 in the low byte) of the connection.
        constexpr std::uint16_t kEventConfirmation = 3086;
        const auto task = static_cast<std::uint16_t>((app_ble_get_connhdl(link.index) << 8) | 3);
        kernel_msg_send_basic(kEventConfirmation, task, 0);
    }
}

void on_discovered(const std::uint8_t* uuid, std::uint16_t first, std::uint16_t last,
    std::uint16_t handle, std::uint8_t properties, bool characteristic) {
    if (st->listing) {
        append_uuid(uuid);
        if (characteristic) {
            append(&properties, 1);
            append(&handle, 2);
        }
        ++st->count;
    } else if (!characteristic) {
        if (!st->found) {
            st->first = first;
            st->last = last;
            st->found = true;
        }
    } else {
        // Unfiltered enumeration also finds the next declaration, bounding CCC search.
        if (first > st->handle && first < st->next)
            st->next = first;
        if (!st->found && std::memcmp(uuid, st->wanted, 16) == 0) {
            st->handle = handle;
            st->properties = properties;
            st->found = true;
        }
    }
}

void on_discovery(MASTER_COMMON_TYPE type, std::uint8_t, void* parameter) {
    Lock lock;
    if (st->pending != State::Pending::discovery)
        return;
    std::uint8_t uuid[16];
    switch (type) {
    case MST_TYPE_DISCOVER_PRI_SERVICE_RSP:
    case MST_TYPE_DISCOVER_PRI_SERVICE_BY_UUID_RSP:
    case MST_TYPE_DISCOVER_PRI_SERVICE_BY_128_UUID_RSP: {
        const auto& result = *static_cast<const ble_sdp_svc_ind*>(parameter);
        expand_uuid(result.uuid, result.uuid_len, uuid);
        on_discovered(uuid, result.start_hdl, result.end_hdl, 0, 0, false);
        break;
    }
    case MST_TYPE_DISCOVER_CHAR_RSP:
    case MST_TYPE_DISCOVER_CHAR_BY_UUID_RSP:
    case MST_TYPE_DISCOVER_CHAR_BY_128_UUID_RSP: {
        const auto& result = *static_cast<const ble_sdp_char_inf*>(parameter);
        expand_uuid(result.uuid, result.uuid_len, uuid);
        on_discovered(uuid, result.char_hdl, 0, result.val_hdl, result.prop, true);
        break;
    }
    case MST_TYPE_DISCOVER_CHAR_DESC: {
        const auto& result = *static_cast<const ble_sdp_char_desc_inf*>(parameter);
        expand_uuid(result.uuid, result.uuid_len, uuid);
        if (!st->found && short_form(uuid) && short_uuid(uuid) == kClientConfiguration) {
            st->ccc = result.desc_hdl;
            st->found = true;
        }
        break;
    }
    case MST_TYPE_DISCOVER_COMPLETED: {
        // A discovery ends at the first handle the peer does not have.
        const int status = st->att_status;
        finish(status == kAttNotFound ? 0 : status, State::Pending::discovery);
        break;
    }
    default:
        break;
    }
}

// ---- Scanning and advertising, on the worker

/** @brief Ends an activity of the host and gives its slot back. */
void remove_scan() {
    if (st->scan_index == kNoActivity)
        return;
    if (st->scanning)
        (void)command(BLE_STOP_SCAN, [] { return bk_ble_stop_scaning(st->scan_index, command_done); });
    if (command(
            BLE_DELETE_SCAN, [] { return bk_ble_delete_scaning(st->scan_index, command_done); }))
        st->scan_index = kNoActivity;
    st->scanning = false;
}

/** @brief Creates and starts a scan with the current parameters. */
void start_scan() {
    BleScanParameters scan;
    {
        armino::SpinlockGuard guard{config_lock};
        scan = config.scan_parameters;
        config.scan_dirty = false;
    }
    const auto index = bk_ble_get_idle_actv_idx_handle();
    if (index >= bk_ble_get_max_actv_idx_count())
        return;
    ble_scan_param_t parameters{};
    parameters.own_addr_type = OWN_ADDR_TYPE_PUBLIC_ADDR;
    parameters.scan_phy = INIT_PHY_TYPE_LE_1M;
    parameters.scan_intv = scan.interval;
    parameters.scan_wd = scan.window;
    parameters.scan_type = scan.active ? ACTIVE_SCANNING : PASSIVE_SCANNING;
    parameters.scan_filter = BASIC_UNFILTER_SCAN_POLICY;
    if (!command(BLE_CREATE_SCAN,
            [&] { return bk_ble_create_scaning(index, &parameters, command_done); }))
        return;
    st->scan_index = index;
    {
        Lock lock;
        st->scan_active = scan.active;
    }
    st->scanning = true;
    if (!command(BLE_START_SCAN, [] { return bk_ble_start_scaning(st->scan_index, command_done); }))
        st->scanning = false;
}

void remove_advertising() {
    if (st->advertising_index == kNoActivity)
        return;
    if (st->advertising)
        (void)command(BLE_STOP_ADV,
            [] { return bk_ble_stop_advertising(st->advertising_index, command_done); });
    if (command(BLE_DELETE_ADV,
            [] { return bk_ble_delete_advertising(st->advertising_index, command_done); }))
        st->advertising_index = kNoActivity;
    st->advertising = false;
}

/** @brief Starts the created activity; a connection stops it, a later call starts it again. */
bool start_advertising() {
    st->advertising = true; // before the stop event of an immediate connection
    if (command(BLE_START_ADV,
            [] { return bk_ble_start_advertising(st->advertising_index, 0, command_done); }))
        return true;
    st->advertising = false;
    return false;
}

/** @brief Builds the activity from the server's settings, which the host takes only once. While a
 *  central holds the accepted link, it advertises without accepting another.
 *  @return False when the host refuses the data.
 */
bool advertise() {
    remove_advertising();
    // ble_configure() may change these at any time.
    Advertising server;
    std::uint8_t address[6];
    bool random;
    {
        Lock lock;
        if (!st->opened || !st->server->enabled || st->server->paused)
            return true;
        server = st->server->advertising;
        random = st->random_address;
        std::memcpy(address, st->local, 6);
    }
    st->connectable = server.mode != 0 && !st->accepted.up;
    if (server.interval_min == 0 && server.interval_max == 0) { // NimBLE's defaults
        server.interval_min = st->connectable ? 48 : 160;
        server.interval_max = st->connectable ? 96 : 240;
    }
    const auto index = bk_ble_get_idle_actv_idx_handle();
    ble_adv_param_t parameters{};
    parameters.own_addr_type = random ? OWN_ADDR_TYPE_RANDOM_ADDR : OWN_ADDR_TYPE_PUBLIC_ADDR;
    parameters.adv_type = ADV_TYPE_LEGACY;
    parameters.chnl_map = ADV_ALL_CHNLS;
    parameters.adv_prop = ADV_PROP_PROP_LEGACY_BIT | ADV_PROP_SCANNABLE_BIT |
                          (st->connectable ? ADV_PROP_CONNECTABLE_BIT : 0);
    parameters.adv_intv_min = server.interval_min;
    parameters.adv_intv_max = server.interval_max;
    parameters.prim_phy = PHY_TYPE_LE_1M;
    parameters.second_phy = PHY_TYPE_LE_1M;
    bool started = false, valid = true;
    if (st->advertising_index == kNoActivity && index < bk_ble_get_max_actv_idx_count() &&
        command(BLE_CREATE_ADV,
            [&] { return bk_ble_create_advertising(index, &parameters, command_done); })) {
        st->advertising_index = index;
        valid = command(BLE_SET_ADV_DATA,
                    [&] {
                        return bk_ble_set_adv_data(
                            index, server.data, server.data_size, command_done);
                    }) &&
                command(BLE_SET_RSP_DATA, [&] {
                    return bk_ble_set_scan_rsp_data(
                        index, server.response, server.response_size, command_done);
                });
        started = valid &&
                  (!random || command(BLE_SET_ADV_RANDOM_ADDR,
                                  [&] {
                                      return bk_ble_set_adv_random_addr(index, address, command_done);
                                  })) &&
                  start_advertising();
    }
    if (!started) {
        remove_advertising();
        Lock lock;
        st->server->paused = true;
    }
    return valid;
}

[[nodiscard]] bool scan_dirty() {
    armino::SpinlockGuard guard{config_lock};
    return config.scan_dirty;
}

/** @brief Brings scanning and advertising to what is asked for, between jobs. */
void reconcile() {
    if (st->failed)
        return;
    const auto& active = active_link();
    if (active.up && xTaskGetTickCount() - st->rssi_time >= BK_MS_TO_TICKS(1000)) {
        st->rssi_time = xTaskGetTickCount();
        bk_ble_read_rssi(active.index);
    }
    const bool scan = config.consumers != 0 && !active.up;
    if (st->scan_index != kNoActivity && (!scan || !st->scanning || scan_dirty()))
        remove_scan();
    if (scan && st->scan_index == kNoActivity)
        start_scan();
    bool enabled = false, connectable = false;
    {
        Lock lock;
        if (const auto* server = st->server) {
            enabled = st->opened && server->enabled && !server->paused;
            connectable = server->advertising.mode != 0 && !st->accepted.up;
        }
    }
    if (!enabled)
        remove_advertising();
    else if (st->advertising_index == kNoActivity || st->connectable != connectable)
        (void)advertise();
    else if (!st->advertising)
        (void)start_advertising();
}

// ---- Client, on the worker

/** @brief Closes a link. Like ESP it forgets one whose end the host never reports. */
void disconnect(Link& link) {
    if (!link.up)
        return;
    bk_ble_disconnect(link.index);
    if (wait_until([&] { return !link.up; }))
        return;
    Lock lock;
    if (link.up)
        link_ended(link);
}

/** @brief Selects the link of the current job. The cache and the Service Changed handle belong to the
 *  link selected before, even when they were learned after the other one came up.
 */
void select(Link& link) {
    Lock lock;
    if (st->link != &link)
        link_changed();
    st->link = &link;
}

/** @brief Makes a link available: the accepted central, or an outgoing connection. */
bool connect(const BleRequest& request) {
    if (st->accepted.up) {
        select(st->accepted);
        return true;
    }
    auto& link = st->outgoing;
    select(link);
    std::uint8_t address[6];
    reverse(request.address, address);
    if (link.up) {
        if (st->peer_type == request.address_type && std::memcmp(st->peer, address, 6) == 0)
            return true;
        disconnect(link);
    }
    remove_scan();
    const auto index = bk_ble_get_idle_conn_idx_handle();
    if (index >= bk_ble_get_max_conn_idx_count())
        return false;
    ble_conn_param_t parameters{};
    parameters.intv_min = 24;
    parameters.intv_max = 40;
    parameters.sup_to = 256;
    parameters.init_phys = INIT_PHY_TYPE_LE_1M;
    parameters.conn_idx = index;
    if (!command(BLE_INIT_CREATE,
            [&] { return bk_ble_create_init(index, &parameters, command_done); }))
        return false;
    bd_addr_t peer{};
    std::memcpy(peer.addr, address, 6);
    // Types 2 and 3 are the identity variants of 0 and 1.
    if (bk_ble_init_set_connect_dev_addr(index, &peer,
            (request.address_type & 1) != 0 ? OWN_ADDR_TYPE_RANDOM_ADDR
                                            : OWN_ADDR_TYPE_PUBLIC_ADDR) != BK_ERR_BLE_SUCCESS)
        return false;
    std::memcpy(st->peer, address, 6);
    st->peer_type = request.address_type;
    st->connecting = true;
    if (!command(
            BLE_INIT_START_CONN, [&] { return bk_ble_init_start_conn(index, command_done); })) {
        st->connecting = false;
        return false;
    }
    (void)wait_until([] { return !st->connecting || st->closing; }, kConnectTimeout);
    if (st->connecting) {
        // The host gives up after the same time and then refuses this command, which is fine.
        (void)command(
            BLE_INIT_STOP_CONN, [&] { return bk_ble_init_stop_conn(index, command_done); });
        (void)wait_until([] { return !st->connecting; }, BK_MS_TO_TICKS(1000));
        st->connecting = false; // on_connect() closes a link that still comes up
    }
    if (!link.up)
        return false;
    update_parameters(link, 8, 16, 1000);
    // The host asks for no larger MTU by itself. A peer may refuse one.
    begin(State::Pending::mtu);
    if (bk_ble_gatt_mtu_change(link.index) != BK_ERR_BLE_SUCCESS)
        cancel();
    else if (!await() && st->status == kNoAnswer)
        disconnect(link);
    return link.up;
}

/** @brief Runs one pairing or encryption to its end, or waits for the one already under way. */
template <class Function> bool secure_with(Function function) {
    auto& link = *st->link;
    begin(State::Pending::security);
    bool up, start;
    {
        Lock lock;
        up = link.up;
        start = !link.securing;
        link.securing = up;
    }
    if (up && (!start || function(link.index)) && await(kSecurityTimeout))
        return true;
    cancel();
    Lock lock;
    link.securing = false;
    return false;
}

/** @brief Pairs with the peer, or encrypts with the bond of this link. */
bool secure() {
    if (secure_with(start_security))
        return true;
    if (st->status != kPeerLostKey)
        return false;
    {
        // The peer lost the bond: drop ours and pair anew, as on ESP.
        Lock lock;
        forget_bond(*st->link);
    }
    return secure_with(start_new_pairing);
}

template <class Function>
bool procedure(Function function, State::Pending pending = State::Pending::discovery) {
    for (unsigned attempt = 0; attempt < 2 && st->link->up; ++attempt) {
        begin(pending);
        if (function() != BK_ERR_BLE_SUCCESS) {
            cancel();
            return false;
        }
        if (await())
            return true;
        const int status = st->status;
        if (status == kNoAnswer) {
            disconnect(*st->link); // a late answer would end the next procedure
            return false;
        }
        if (attempt != 0 || st->watching ||
            (status != kAttInsufficientAuthentication && status != kAttInsufficientEncryption) ||
            !secure())
            return false;
    }
    return false;
}

bool read_value(std::uint16_t handle) {
    // The host collects a long value itself.
    return procedure(
        [&] { return bk_ble_gattc_read(st->link->index, handle, 0); }, State::Pending::read);
}

/** @brief The host copies the value. It also completes a command, once it is on its way. */
bool write_value(std::uint16_t handle, const std::uint8_t* data, std::uint16_t size, bool confirm) {
    return procedure(
        [&] {
            return bk_ble_gattc_write(
                st->link->index, handle, const_cast<std::uint8_t*>(data), size, confirm ? 0 : 1);
        },
        State::Pending::write);
}

bool discover_service(const BleRequest& request, bool listing) {
    st->found = false;
    st->listing = listing;
    return procedure([&] {
        if (listing)
            return bk_ble_discover_primary_service(st->link->index, 1, 0xFFFF);
        if (short_form(request.service))
            return bk_ble_discover_primary_service_by_uuid(
                st->link->index, 1, 0xFFFF, short_uuid(request.service));
        return bk_ble_discover_primary_service_by_128uuid(
            st->link->index, 1, 0xFFFF, const_cast<std::uint8_t*>(request.service));
    });
}

bool enumerate_characteristics(std::uint16_t first, std::uint16_t last) {
    return procedure(
        [&] { return bk_ble_discover_characteristic(st->link->index, first, last); });
}

bool discover_characteristics(bool listing, const std::uint8_t* wanted = nullptr) {
    if (wanted != nullptr)
        std::memcpy(st->wanted, wanted, 16);
    st->found = false;
    st->listing = listing;
    st->handle = 0;
    st->next = 65536;
    return enumerate_characteristics(st->first, st->last);
}

/** @brief Finds the first CCC in a handle range. The host reports no declaration there, so the
 *  range must end before the next characteristic.
 */
bool discover_ccc(std::uint16_t first, std::uint16_t last) {
    st->listing = false;
    st->found = false;
    st->ccc = 0;
    return first <= last && procedure([&] {
        return bk_ble_discover_characteristic_descriptor(st->link->index, first, last);
    }) && st->found;
}

/** @brief Empties the cache when the link changed since it was filled, or on request. */
void cache_forget(bool always = false) {
    st->cache.forget(st->cache_generation, always);
}

/** @brief Makes the peer indicate database changes to us, unless its database is fixed.
 *  Never pairs.
 */
cache::Watch watch_database() {
    if (st->service_changed != 0)
        return cache::Watch::valid;
    std::memcpy(st->wanted, kBase, 16);
    st->wanted[12] = static_cast<std::uint8_t>(cache::kServiceChangedUuid);
    st->wanted[13] = static_cast<std::uint8_t>(cache::kServiceChangedUuid >> 8);
    st->watching = true;
    st->listing = false;
    st->found = false;
    st->handle = 0;
    st->next = 65536;
    auto watch = cache::Watch::failed;
    if (procedure([] {
            return bk_ble_discover_characteristic_by_uuid(
                st->link->index, 1, 0xFFFF, cache::kServiceChangedUuid);
        })) {
        if (!st->found) {
            watch = cache::Watch::valid;
        } else {
            const auto handle = st->handle;
            // Its CCC follows the value directly; a short range keeps the search to one exchange.
            const auto end = static_cast<std::uint16_t>(std::min(0xFFFF, handle + kDescriptorSearch));
            if (handle < end && discover_ccc(handle + 1, end)) {
                constexpr std::uint8_t kIndications[2] = {2, 0};
                // Set before the write: the first indication may follow at once.
                st->service_changed = handle;
                if (write_value(st->ccc, kIndications, sizeof(kIndications), true))
                    watch = cache::Watch::rediscover;
                else
                    st->service_changed = 0;
            }
        }
    }
    st->watching = false;
    return watch;
}

/** @brief Settles once per link whether cached entries may be used; drops them if not. */
void cache_check() {
    cache_forget();
    if (!st->cache.unchecked())
        return;
    const auto watch = watch_database();
    cache_forget(); // a change during the check leaves an empty, unchecked cache
    st->cache.settle(watch);
}

/** @brief Selects a service range in st->first/st->last, asking the peer only on a cache miss.
 *  @return Its cache index, or -1.
 */
int find_service(const BleRequest& request) {
    cache_check();
    int index = st->cache.find_service(request.service);
    if (index < 0) {
        if (!discover_service(request, false) || !st->found)
            return -1;
        index = st->cache.add_service(request.service, {st->first, st->last});
    }
    st->first = st->cache.services[index].range.start;
    st->last = st->cache.services[index].range.end;
    return index;
}

/** @brief Op 7 once, discarding any reply from an earlier attempt. */
BleError list_characteristics_once(const BleRequest& request) {
    st->used = 0;
    st->count = 0;
    st->overflow = false;
    if (find_service(request) < 0)
        return BleError::no_service;
    const std::uint8_t zero = 0;
    append(&zero, 1);
    const bool ok = discover_characteristics(true);
    st->output[0] = st->count;
    return ok ? BleError::none : BleError::no_characteristic;
}

/** @brief Selects the staged characteristic in st->handle and st->properties once. */
BleError resolve_once(const BleRequest& request, BleEvent& event) {
    if (request.has_arg1) {
        st->handle = static_cast<std::uint16_t>(request.arg1);
        // Read the declaration before the supplied value handle for its properties.
        std::uint8_t declaration[19]{};
        auto* output = st->output;
        const auto capacity = st->capacity;
        const auto redirect = [](std::uint8_t* buffer, std::size_t size) {
            Lock lock;
            st->output = buffer;
            st->capacity = size;
            st->used = 0;
        };
        redirect(declaration, sizeof(declaration));
        const bool ok = st->handle > 1 && read_value(st->handle - 1);
        const auto size = st->used;
        redirect(output, capacity);
        if (!ok || (size != 5 && size != 19) ||
            (declaration[1] | (declaration[2] << 8)) != st->handle)
            return BleError::no_characteristic;
        st->properties = declaration[0];
        const unsigned uuid_offset = size == 5 ? 3 : 15;
        event.uuid = static_cast<std::uint16_t>(
            declaration[uuid_offset] | (declaration[uuid_offset + 1] << 8));
        st->last = 0xFFFF; // of an unknown service
        return BleError::none;
    }
    const int index = find_service(request);
    if (index < 0)
        return BleError::no_service;
    if (const auto* cached = st->cache.find_characteristic(index, request.characteristic)) {
        st->handle = cached->handle;
        st->properties = cached->properties;
    } else if (!discover_characteristics(false, request.characteristic) || !st->found) {
        return BleError::no_characteristic;
    } else {
        st->cache.add_characteristic(
            index, request.characteristic, {st->handle, static_cast<std::uint8_t>(st->properties)});
    }
    return BleError::none;
}

/** @brief Ops 3 and 4 on the resolved characteristic. */
BleError subscribe(const BleRequest& request, const BleEvent& event) {
    const bool enable = request.operation == 3;
    if ((st->properties & (kPropertyNotify | kPropertyIndicate)) == 0)
        return BleError::cannot_notify;
    Subscription* slot = nullptr;
    for (auto& subscription : st->subscriptions)
        if (subscription.handle == st->handle)
            slot = &subscription;
    if (enable && slot == nullptr)
        for (auto& subscription : st->subscriptions)
            if (subscription.handle == 0) {
                slot = &subscription;
                break;
            }
    if (enable && slot == nullptr)
        return BleError::cannot_notify;
    const auto assign = [&](Subscription value) {
        Lock lock;
        if (slot != nullptr)
            *slot = value;
    };
    const auto previous = slot != nullptr ? *slot : Subscription{};
    const auto handle = st->handle;
    st->notified = false; // before the write: the first notification may follow at once
    // Unsubscribing from the Service Changed we watch only ends delivery to the script.
    if (enable || handle != st->service_changed) {
        const auto properties = st->properties;
        const auto limit =
            static_cast<std::uint16_t>(std::min<unsigned>(st->last, handle + kDescriptorSearch));
        // The descriptors end before the next declaration, which their search does not report.
        st->listing = false;
        st->found = true;
        st->next = 65536;
        if (handle >= limit || !enumerate_characteristics(handle + 1, limit))
            return BleError::cannot_notify;
        const auto end = std::min<std::uint32_t>(limit, st->next - 1);
        if (!discover_ccc(handle + 1, static_cast<std::uint16_t>(end)))
            return BleError::cannot_notify;
        const std::uint8_t bits[2] = {
            static_cast<std::uint8_t>(enable ? ((properties & kPropertyNotify) != 0 ? 1 : 2) : 0),
            0};
        if (enable)
            assign({handle, event.uuid});
        if (!write_value(st->ccc, bits, sizeof(bits), request.confirm)) {
            assign(previous);
            return BleError::cannot_notify;
        }
    }
    if (!enable)
        assign({});
    const std::uint8_t reply[2] = {
        static_cast<std::uint8_t>(handle >> 8), static_cast<std::uint8_t>(handle)};
    append(reply, sizeof(reply)); // legacy: high byte first
    return BleError::none;
}

/** @brief Ops 1 to 7 except 5, on the selected link. */
BleError client_job(const BleRequest& request, BleEvent& event) {
    if (request.operation == 6) {
        st->count = 0;
        const std::uint8_t zero = 0;
        append(&zero, 1);
        const bool ok = discover_service(request, true);
        st->output[0] = st->count;
        return ok ? BleError::none : BleError::no_service;
    }
    const auto generation = [] { return st->cache_generation.load(); };
    if (request.operation == 7)
        return cache::settled(generation, [&] { return list_characteristics_once(request); });
    const BleError resolved =
        cache::settled(generation, [&] { return resolve_once(request, event); });
    if (resolved != BleError::none)
        return resolved;
    event.handle = st->handle;
    if (!request.has_arg1)
        event.uuid = short_uuid(request.characteristic);
    if (request.operation == 1)
        return (st->properties & kPropertyRead) != 0 && read_value(st->handle)
                   ? BleError::none
                   : BleError::cannot_read;
    if (request.operation == 2) {
        const bool with_response = (st->properties & kPropertyWrite) != 0;
        const bool without_response = (st->properties & kPropertyWriteCommand) != 0;
        if (!with_response && !without_response)
            return BleError::cannot_write;
        // Legacy rule: a requested confirmation needs a confirmable characteristic; otherwise
        // confirm only when write-without-response is unavailable.
        const bool confirmed = request.confirm ? with_response : !without_response;
        return write_value(st->handle, request.data, request.length, confirmed)
                   ? BleError::none
                   : BleError::write_failed;
    }
    return subscribe(request, event);
}

// ---- Server, on the worker

Server* ensure_server() {
    Lock lock;
    if (st->server == nullptr)
        st->server = new (std::nothrow) Server{};
    return st->server;
}

/** @brief The security a read or write needs, in the host's permission levels. */
std::uint16_t security_level(bool encrypted, bool authenticated) {
    return authenticated ? BK_BLE_PERM_RIGHT_AUTH
           : encrypted   ? BK_BLE_PERM_RIGHT_UNAUTH
                         : BK_BLE_PERM_RIGHT_NO_AUTH;
}

ble_attm_desc_t value_attribute(const Characteristic& characteristic) {
    const auto flags = characteristic.flags;
    ble_attm_desc_t value{};
    const bool brief = short_form(characteristic.uuid);
    std::memcpy(value.uuid, brief ? characteristic.uuid + 12 : characteristic.uuid, brief ? 2 : 16);
    // The upper byte holds the characteristic's properties. Bit 7, extended properties, stands for
    // reliable and auxiliary writes, as in NimBLE.
    value.perm = static_cast<std::uint16_t>(
        ((flags & 0x7F) | ((flags & 0x180) != 0 ? 0x80 : 0)) << BK_BLE_BROADCAST_POS);
    // The host knows no authorization. On ESP nothing grants it either, so such an access fails.
    if ((flags & kReadAuthorization) != 0)
        value.perm &= ~BK_BLE_PERM_SET(RD, ENABLE);
    if ((flags & kWriteAuthorization) != 0)
        value.perm &=
            ~(BK_BLE_PERM_SET(WRITE_REQ, ENABLE) | BK_BLE_PERM_SET(WRITE_COMMAND, ENABLE));
    value.perm |= security_level((flags & 0x200) != 0, (flags & 0x400) != 0) << BK_BLE_RP_POS;
    value.perm |= security_level((flags & 0x1000) != 0, (flags & 0x2000) != 0) << BK_BLE_WP_POS;
    // Every read comes to on_read().
    value.ext_perm = BK_BLE_PERM_SET(RI, ENABLE) | (brief ? BK_BLE_PERM_SET(UUID_LEN, UUID_16)
                                                          : BK_BLE_PERM_SET(UUID_LEN, UUID_128));
    value.max_size = sizeof(characteristic.value);
    return value;
}

ble_attm_desc_t plain_attribute(std::uint16_t uuid, std::uint16_t permission) {
    ble_attm_desc_t value{};
    value.uuid[0] = static_cast<std::uint8_t>(uuid);
    value.uuid[1] = static_cast<std::uint8_t>(uuid >> 8);
    value.perm = permission;
    return value;
}

/** @brief Builds the host's database once, before the first advertisement. */
bool register_services() {
    auto& server = *st->server;
    if (server.frozen)
        return server.registered;
    st->attributes = new (std::nothrow) ble_attm_desc_t[1 + 3 * kCharacteristics]{};
    if (st->attributes == nullptr)
        return false;
    // The SDK reports no end of a service's removal, so a failure here is not tried again.
    server.frozen = true;
    for (std::uint8_t s = 0; s < server.service_count; ++s) {
        std::uint8_t count = 0;
        st->attributes[count++] = plain_attribute(0x2800, BK_BLE_PERM_SET(RD, ENABLE));
        for (unsigned c = 0; c < server.characteristic_count; ++c) {
            auto& characteristic = server.characteristics[c];
            if (characteristic.service != s)
                continue;
            st->attributes[count++] = plain_attribute(0x2803, BK_BLE_PERM_SET(RD, ENABLE));
            characteristic.index = count;
            st->attributes[count++] = value_attribute(characteristic);
            if ((characteristic.flags & (kPropertyNotify | kPropertyIndicate)) != 0)
                st->attributes[count++] = plain_attribute(kClientConfiguration,
                    BK_BLE_PERM_SET(RD, ENABLE) | BK_BLE_PERM_SET(WRITE_REQ, ENABLE) |
                        (security_level((characteristic.flags & kSubscribeEncrypted) != 0, false)
                            << BK_BLE_WP_POS));
        }
        const auto* uuid = server.services[s].uuid;
        const bool brief = short_form(uuid);
        bk_ble_db_cfg database{};
        database.prf_task_id = s;
        std::memcpy(database.uuid, brief ? uuid + 12 : uuid, brief ? 2 : 16);
        database.att_db_nb = count;
        database.att_db = st->attributes;
        database.svc_perm = brief ? BK_BLE_PERM_SET(SVC_UUID_LEN, UUID_16)
                                  : BK_BLE_PERM_SET(SVC_UUID_LEN, UUID_128);
        begin(State::Pending::service);
        if (bk_ble_create_db(&database) != BK_ERR_BLE_SUCCESS) {
            cancel();
            return false;
        }
        if (!await())
            return false; // the host may still read the attributes, so they stay
        for (unsigned c = 0; c < server.characteristic_count; ++c)
            if (server.characteristics[c].service == s)
                server.characteristics[c].handle =
                    static_cast<std::uint16_t>(st->service_start + server.characteristics[c].index);
    }
    delete[] st->attributes;
    st->attributes = nullptr;
    server.registered = true;
    return true;
}

/** @brief Sends the value to a peer that subscribed. The host copies each value into its own small
 *  heap and restarts the chip when that is full, so the next one waits for the last.
 */
void notify_peer(Link& link, const Characteristic& characteristic) {
    if (!link.up || !wait_until([&] { return !link.sending; }))
        return;
    std::uint8_t value[sizeof(characteristic.value)], length, bits;
    {
        // The peer may write the characteristic at any time.
        Lock lock;
        bits = subscribed(link, characteristic);
        if (!link.up || bits == 0)
            return;
        length = characteristic.length;
        std::memcpy(value, characteristic.value, length);
        link.sending = true;
    }
    const auto send = (bits & 1) != 0 ? bk_ble_send_noti_value : bk_ble_send_ind_value;
    if (send(link.index, length, value, characteristic.service, characteristic.index) !=
        BK_ERR_BLE_SUCCESS)
        link.sending = false;
}

/** @brief Op 211: define a service and characteristic before the server starts, or set its value. */
BleError server_characteristic(const BleRequest& request, BleEvent& event) {
    auto* server = ensure_server();
    if (server == nullptr)
        return BleError::no_service;
    unsigned s = 0;
    while (s < server->service_count &&
           std::memcmp(server->services[s].uuid, request.service, 16) != 0)
        ++s;
    if (s == server->service_count) {
        if (server->frozen || s == kServices)
            return BleError::no_service;
        std::memcpy(server->services[s].uuid, request.service, 16);
        ++server->service_count;
    }
    unsigned c = 0;
    while (c < server->characteristic_count &&
           (server->characteristics[c].service != s ||
               std::memcmp(server->characteristics[c].uuid, request.characteristic, 16) != 0))
        ++c;
    if (c == server->characteristic_count && (server->frozen || c == kCharacteristics))
        return BleError::no_characteristic;
    auto& characteristic = server->characteristics[c];
    if (c == server->characteristic_count) {
        std::memcpy(characteristic.uuid, request.characteristic, 16);
        characteristic.service = s;
        // Default to "all", as the legacy driver does; arg1 replaces the flag set.
        characteristic.flags = static_cast<std::uint16_t>(
            request.has_arg1 ? request.arg1 : 2 | 0x10 | 0x20 | (request.confirm ? 8 : 4));
        ++server->characteristic_count;
    }
    if (request.length > sizeof(characteristic.value))
        return BleError::buffer_too_small;
    event.handle = characteristic.handle;
    event.uuid = short_uuid(characteristic.uuid);
    {
        Lock lock;
        if (request.length != 0)
            std::memcpy(characteristic.value, request.data, request.length);
        characteristic.length = static_cast<std::uint8_t>(request.length);
    }
    for (auto* link : {&st->outgoing, &st->accepted})
        notify_peer(*link, characteristic);
    return BleError::none;
}

/** @brief Ops 201 and 202: set the advertisement or scan response; the first 201 builds the server.
 */
BleError server_advertisement(const BleRequest& request) {
    auto* server = ensure_server();
    if (server == nullptr)
        return BleError::no_service;
    if (request.length > 31)
        return BleError::buffer_too_small;
    const bool advertisement = request.operation == 201;
    const bool first = advertisement && !server->registered;
    if (first && !register_services())
        return BleError::no_service;
    {
        Lock lock;
        auto& advertising = server->advertising;
        if (request.has_arg1)
            advertising.mode = request.arg1 == 0 ? 0 : 2;
        if (request.length != 0)
            std::memcpy(advertisement ? advertising.data : advertising.response, request.data,
                request.length);
        (advertisement ? advertising.data_size : advertising.response_size) =
            static_cast<std::uint8_t>(request.length);
        if (advertisement) {
            server->enabled = true;
            server->paused = false;
        }
    }
    if (!advertise())
        return BleError::cannot_write;
    if (first) // legacy: the handles of all characteristics, high byte first
        for (unsigned c = 0; c < server->characteristic_count; ++c) {
            const auto handle = server->characteristics[c].handle;
            const std::uint8_t bytes[]{
                static_cast<std::uint8_t>(handle >> 8), static_cast<std::uint8_t>(handle)};
            append(bytes, 2);
        }
    return BleError::none;
}

// ---- Worker

void close_connection() {
    remove_advertising();
    disconnect(st->outgoing);
    disconnect(st->accepted);
    {
        Lock lock;
        if (st->server != nullptr)
            st->server->enabled = false;
        st->output = nullptr;
        (void)xMessageBufferReset(st->events);
    }
    st->completed = false;
    st->running = false;
    st->closing = false;
}

void run_job() {
    const auto request = st->request;
    BleEvent event{0, request.operation, 0, 0, 0};
    {
        Lock lock;
        st->pin = request.pin;
        st->output = request.reply;
        st->capacity = request.reply_capacity;
        st->used = 0;
        st->overflow = false;
    }
    BleError error = BleError::none;
    if (request.operation == 201 || request.operation == 202) {
        error = server_advertisement(request);
    } else if (request.operation == 211) {
        error = server_characteristic(request, event);
    } else if (request.operation == 5) {
        disconnect(st->outgoing);
        disconnect(st->accepted);
    } else if (!connect(request)) {
        error = BleError::no_connect;
    } else {
        error = client_job(request, event);
        if (error != BleError::none)
            cache_forget(true); // a changed peer database must not fail the next job too
        if (error == BleError::none && request.one_shot && request.operation == 3) {
            (void)wait_until(
                [] { return st->notified || !st->link->up || st->closing; }, kNotifyTimeout);
            if (!st->notified)
                error = BleError::notify_timeout;
        }
        if (error != BleError::none && !st->link->up)
            error = BleError::disconnected;
        // With a server present the accepted link and the outgoing link stay up.
        if (request.one_shot && st->server == nullptr)
            disconnect(st->outgoing);
    }
    if (error == BleError::none && st->overflow)
        error = BleError::buffer_too_small;
    {
        // No callback may keep the caller's reply after this.
        Lock lock;
        st->output = nullptr;
    }
    event.error = static_cast<std::uint16_t>(error);
    event.length = error == BleError::none ? static_cast<std::uint16_t>(st->used) : 0;
    st->completion = event;
    st->last_operation = event.operation;
    st->last_error = event.error;
    st->completed = true;
    st->running = false;
}

void worker(void*) {
    (void)command(BLE_SET_MAX_MTU, [] { return bk_ble_set_max_mtu(kPreferredMtu); });
    while (!st->quit) {
        // The timeout paces scanning and advertising, whose settings change without a signal.
        ulTaskNotifyTake(pdTRUE, BK_MS_TO_TICKS(100));
        if (st->closing)
            close_connection();
        else if (st->running)
            run_job();
        else
            reconcile();
    }
    remove_scan();
    remove_advertising();
    st->worker_exited = true;
    rtos_delete_thread(nullptr);
}

/** @brief Frees the state once no callback and no worker is left. */
void release() {
    if (st->mutex != nullptr)
        vSemaphoreDelete(st->mutex);
    if (st->signal != nullptr)
        vSemaphoreDelete(st->signal);
    if (st->events != nullptr)
        vMessageBufferDelete(st->events);
    delete[] st->attributes;
    delete st->server;
    delete st;
    st = nullptr;
}
} // namespace

void ble_prepare(bool) {}

bool ble_change_needs_restart() {
    return false;
}

bool ble_start() {
    if (st != nullptr)
        return st->ready && !st->failed;
    st = new (std::nothrow) State;
    if (st == nullptr)
        return false;
    st->mutex = xSemaphoreCreateMutex();
    st->signal = xSemaphoreCreateBinary();
    st->events = xMessageBufferCreate(kQueueBytes);
    // Waits for the controller in the CP image and for the host's own start.
    if (st->mutex == nullptr || st->signal == nullptr || st->events == nullptr ||
        bk_bluetooth_init() != BK_OK) {
        release();
        return false;
    }
    bk_bluetooth_get_address(st->public_address);
    std::memcpy(st->local, st->public_address, 6);
    // Each start clears the flags. A peer that lost its bond may pair again, and a peripheral's
    // request to pair comes to on_notice(), which pairs with the script's PIN as on ESP.
    auto* features = get_bt_feature_config();
    features->_ignore_smp_already_pair = 1;
    features->_enable_smp_sec_req_evt = 1;
    std::uint8_t name[] = {'n', 'e', 'w', 'm', 'o', 't', 'a'};
    bk_ble_appm_set_dev_name(sizeof(name), name);
    bk_ble_register_app_sdp_common_callback(on_discovery);
    bk_ble_register_app_sdp_charac_callback(on_value);
    bk_ble_set_notice_cb(on_notice);
    if (rtos_create_thread(&st->worker, BEKEN_APPLICATION_PRIORITY, "ble_job", worker, kStackBytes,
            nullptr) != kNoErr) {
        st->worker = nullptr;
        (void)ble_stop();
        return false;
    }
    st->ready = true;
    return true;
}

bool ble_stop() {
    if (st == nullptr)
        return true;
    if (st->worker != nullptr) {
        ble_connection_close();
        if (!wait_until([] { return !st->closing && !st->running; }, BK_MS_TO_TICKS(8000)))
            return false;
        st->ready = false;
        st->quit = true; // seen within 100 ms; the task may be gone before a notification
        while (!st->worker_exited)
            vTaskDelay(BK_MS_TO_TICKS(10));
        st->worker = nullptr;
    }
    // This only asks the host's task to end. Until it has, callbacks may run, and without them the
    // host would answer a pairing itself.
    if (bk_bluetooth_deinit() != BK_OK ||
        !wait_until([] { return xTaskGetHandle("ble_host") == nullptr; }))
        return false;
    bk_ble_set_notice_cb(nullptr);
    bk_ble_register_app_sdp_common_callback(nullptr);
    bk_ble_register_app_sdp_charac_callback(nullptr);
    release();
    return true;
}

bool ble_ready() {
    return st != nullptr && st->ready && !st->failed;
}

void ble_scan_set(BleScanConsumer consumer, bool on) {
    const auto bit = static_cast<unsigned>(consumer);
    if (on)
        config.consumers.fetch_or(bit);
    else
        config.consumers.fetch_and(~bit);
}

bool ble_scan_configure(const BleScanParameters& parameters) {
    if (!ble_scan_valid(parameters))
        return false;
    armino::SpinlockGuard guard{config_lock};
    config.scan_parameters = parameters;
    config.scan_dirty = true;
    return true;
}

BleScanParameters ble_scan_parameters() {
    armino::SpinlockGuard guard{config_lock};
    return config.scan_parameters;
}

bool ble_scan_watch(const std::uint8_t* address, std::uint8_t type) {
    Watch watch{};
    reverse(address, watch.address);
    watch.type = type;
    armino::SpinlockGuard guard{config_lock};
    for (unsigned i = 0; i < config.watch_count; ++i)
        if (std::memcmp(&config.watches[i], &watch, sizeof(watch)) == 0)
            return true;
    if (config.watch_count == kWatches)
        return false;
    config.watches[config.watch_count++] = watch;
    return true;
}

void ble_scan_unwatch() {
    armino::SpinlockGuard guard{config_lock};
    config.watch_count = 0;
}

bool ble_scan_watched(std::size_t index, std::uint8_t* address, std::uint8_t& address_type) {
    Watch entry{};
    {
        armino::SpinlockGuard guard{config_lock};
        if (index >= config.watch_count)
            return false;
        entry = config.watches[index];
    }
    reverse(entry.address, address);
    address_type = entry.type;
    return true;
}

namespace {
/** @brief A report waits up to 30 ms for its scan response, as on ESP. Needs the mutex. */
bool advertisement_complete() {
    return st->advertisement_present &&
           (!st->advertisement_waiting ||
               xTaskGetTickCount() - st->advertisement_time >= BK_MS_TO_TICKS(30));
}
} // namespace

bool ble_scan_pending() {
    if (st == nullptr)
        return false;
    Lock lock;
    return advertisement_complete();
}

bool ble_scan_take(BleAdvertisement& advertisement) {
    if (st == nullptr)
        return false;
    Lock lock;
    if (!advertisement_complete())
        return false;
    advertisement = st->advertisement;
    st->advertisement_present = false;
    st->advertisement_waiting = false;
    return true;
}

std::uint32_t ble_scan_dropped() {
    return st == nullptr ? 0 : st->scan_drops.load();
}

bool ble_connection_open() {
    if (!ble_ready() || st->closing)
        return false;
    st->opened = true;
    return true;
}

void ble_connection_close() {
    if (st == nullptr || st->worker == nullptr)
        return;
    st->opened = false;
    st->closing = true;
    xTaskNotifyGive(static_cast<TaskHandle_t>(st->worker));
}

bool ble_connection_busy() {
    return st != nullptr && (st->running || st->completed || st->closing);
}

bool ble_connection_request(const BleRequest& request) {
    if (!ble_ready() || !st->opened || ble_connection_busy())
        return false;
    st->request = request;
    st->running = true;
    xTaskNotifyGive(static_cast<TaskHandle_t>(st->worker));
    return true;
}

bool ble_connection_pending() {
    if (st == nullptr)
        return false;
    return st->completed || (!st->running && xMessageBufferIsEmpty(st->events) == pdFALSE);
}

bool ble_connection_poll(BleEvent& event, std::uint8_t* payload, std::size_t capacity) {
    if (st == nullptr || !st->opened || st->closing || st->running)
        return false;
    if (st->completed) {
        event = st->completion;
        st->completed = false;
        return true;
    }
    Event item{};
    {
        Lock lock; // close_connection() empties the queue under it
        if (xMessageBufferReceive(st->events, &item, sizeof(item), 0) == 0)
            return false;
    }
    event = item.event;
    if (event.length > capacity) {
        event.length = 0;
        event.error = static_cast<std::uint16_t>(BleError::buffer_too_small);
    } else if (event.length != 0) {
        std::memcpy(payload, item.data, event.length);
    }
    return true;
}

std::uint32_t ble_connection_dropped() {
    return st == nullptr ? 0 : st->event_drops.load();
}

bool ble_configure(const BleRequest& request) {
    if (!ble_ready())
        return false;
    switch (request.operation) {
    case 231: { // own address
        std::uint8_t address[6];
        reverse(request.address, address);
        const bool random = request.address_type != 0;
        // NimBLE takes the same two kinds of random address: static and non-resolvable.
        if (random && (address[5] & 0xC0) != 0xC0 && (address[5] & 0xC0) != 0)
            return false;
        // As on ESP this ends advertising until the next request; the worker does it.
        Lock lock;
        if (st->server != nullptr)
            st->server->paused = true;
        st->random_address = random;
        std::memcpy(st->local, random ? address : st->public_address, 6);
        return true;
    }
    case 232: { // advertising parameters: mode, minimum and maximum interval
        if (request.length != 5 || ensure_server() == nullptr)
            return false;
        Lock lock;
        auto& advertising = st->server->advertising;
        advertising.mode = request.data[0] == 0 ? 0 : 2;
        advertising.interval_min =
            static_cast<std::uint16_t>(request.data[1] | (request.data[2] << 8));
        advertising.interval_max =
            static_cast<std::uint16_t>(request.data[3] | (request.data[4] << 8));
        return true;
    }
    case 233: // device name
        if (request.length == 0 || request.length >= BK_BLE_APP_DEVICE_NAME_MAX_LEN)
            return false;
        return bk_ble_appm_set_dev_name(static_cast<std::uint8_t>(request.length),
                   const_cast<std::uint8_t*>(request.data)) == request.length;
    default:
        return false;
    }
}

bool ble_store_bond(const std::uint8_t* record, std::size_t size) {
    bk_ble_key_t key;
    if (!ble_ready() || size != sizeof(key))
        return false;
    std::memcpy(&key, record, sizeof(key));
    Lock lock;
    (void)keep_bond(key);
    return true;
}

void ble_info(BleInfo& info) {
    info = {};
    if (st == nullptr)
        return;
    info.version = 4; // legacy advertising only, as on ESP without extended advertising
    info.mtu = kPreferredMtu;
    info.ready = ble_ready() && st->opened && !ble_connection_busy();
    info.pending = ble_connection_pending() || ble_connection_busy();
    info.last_operation = st->last_operation;
    info.last_error = st->last_error;
    info.dropped_events = st->event_drops;
    info.dropped_advertisements = st->scan_drops;
    {
        Lock lock;
        info.roles = (st->scanning ? 1 : 0) | (st->outgoing.up ? 2 : 0) |
                     (st->server != nullptr ? 4 : 0) | (st->advertising ? 8 : 0);
        info.bonds = st->bond_count;
        reverse(st->local, info.local_address);
        const auto& link = active_link();
        info.connection = link.info;
        info.connection.bonded = link.bonded && link.info.encrypted;
    }
    if (st->worker != nullptr)
        info.connection_stack_free = static_cast<std::uint16_t>(
            uxTaskGetStackHighWaterMark(static_cast<TaskHandle_t>(st->worker)) *
            sizeof(StackType_t));
}
} // namespace newmota::platform

extern "C" {

/** @brief The linker sends the host's calls here (CMakeLists.txt). Its callbacks report only
 *  whether a client procedure failed; this keeps the ATT error, which tells when to pair.
 *  Kind 1 is a client request, 2 a discovery.
 */
void __wrap_gattc_send_complete_evt(
    std::uint8_t connection, std::uint8_t kind, std::uint8_t status) {
    if (newmota::platform::st != nullptr && (kind == 1 || kind == 2))
        newmota::platform::st->att_status = status;
    __real_gattc_send_complete_evt(connection, kind, status);
}

/** @brief The linker sends the host's calls here (CMakeLists.txt), so that no stored key is used
 *  without the adapter. The header before the parameters is 12 bytes: next, id, destination, source
 *  and length.
 */
void __wrap_kernel_msg_send(void* parameters) {
    auto* bytes = static_cast<std::uint8_t*>(parameters);
    std::uint16_t id, destination, source;
    std::memcpy(&id, bytes - 8, sizeof(id));
    std::memcpy(&destination, bytes - 6, sizeof(destination));
    std::memcpy(&source, bytes - 4, sizeof(source));
    if (newmota::platform::admit_message(id, destination, source, bytes))
        __real_kernel_msg_send(parameters);
    else
        kernel_msg_free(bytes - 12);
}

/** @brief The host makes its pairing keys from rand(), which it seeds with the time; the linker
 *  sends its calls to the hardware generator instead (CMakeLists.txt).
 */
int __wrap_rand() {
    unsigned value = 0;
    (void)newmota::platform::crypto_random(&value, sizeof(value));
    return static_cast<int>(value & 0x7FFFFFFFU);
}
}
