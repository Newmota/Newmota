/*
  mqtt_tls_stream.cpp - TLS stream adapter for the MQTT client

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file mqtt_tls_stream.cpp
 * @brief Runs MQTT over TLS on the shared plain TCP stream, with CA validation or public-key pins.
 */
#include "services/mqtt/mqtt_tls_stream.h"

#include "newmota/log.h"
#include "newmota/platform/platform.h"

#include <array>
#include <cstring>

namespace newmota {
namespace {

using platform::TcpStreamIoResult;
using platform::TcpStreamIoState;
using platform::TcpStreamOpenResult;
using platform::TcpStreamState;

// Covers the TLS handshake after TCP connects, like the stream's own DNS/connect deadline.
constexpr std::uint32_t kHandshakeTimeoutMs = 15000U;
// MqttClientConfig::kHostCapacity, with room for the terminator BearSSL's SNI needs.
constexpr std::size_t kHostCapacity = 128U;

/** @brief Formats a digest as Tasmota prints fingerprints: uppercase hex pairs and spaces. */
std::array<char, 3U * sizeof(platform::TlsDigest)> fingerprint_text(
    const platform::TlsDigest& digest) {
    constexpr char kHex[] = "0123456789ABCDEF";
    std::array<char, 3U * sizeof(platform::TlsDigest)> text{};
    for (std::size_t i = 0U; i < digest.size(); ++i) {
        text[i * 3U] = kHex[digest[i] >> 4U];
        text[i * 3U + 1U] = kHex[digest[i] & 0x0fU];
        text[i * 3U + 2U] = i + 1U < digest.size() ? ' ' : '\0';
    }
    return text;
}

/** @brief Reports whether a wrapping deadline has passed. */
bool deadline_reached(const std::uint32_t now, const std::uint32_t deadline) {
    return static_cast<std::uint32_t>(now - deadline) < 0x80000000U;
}

} // namespace

TcpStreamState MqttTlsStream::state(void* const context) {
    auto& self = *static_cast<MqttTlsStream*>(context);
    switch (self.phase_) {
    case Phase::connecting:
    case Phase::handshaking:
        return self.advance();
    case Phase::failed:
        return TcpStreamState::closing;
    case Phase::idle:
    case Phase::plain:
    case Phase::ready:
        break;
    }
    return self.inner_.state(self.inner_.context);
}

TcpStreamState MqttTlsStream::advance() {
    const auto inner = inner_.state(inner_.context);
    if (phase_ == Phase::connecting) {
        if (inner == TcpStreamState::idle || inner == TcpStreamState::connecting)
            return inner;
        if (inner != TcpStreamState::connected) {
            fail();
            return TcpStreamState::closing;
        }
        phase_ = Phase::handshaking;
        deadline_ = platform::monotonic_milliseconds() + kHandshakeTimeoutMs;
    }
    if (inner != TcpStreamState::connected) {
        AddLog(LogLevel::error, "MQT: TLS connection closed during the handshake");
        fail();
        return TcpStreamState::closing;
    }
    const auto progress = tls_.handshake();
    if (progress == TcpStreamIoState::progressed) {
        phase_ = Phase::ready;
        platform::TlsDigest key{};
        if (tls_.server_key(key))
            AddLog(LogLevel::info, "MQT: Server fingerprint: %s", fingerprint_text(key).data());
        return TcpStreamState::connected;
    }
    if (progress == TcpStreamIoState::would_block) {
        if (!deadline_reached(platform::monotonic_milliseconds(), deadline_))
            return TcpStreamState::connecting;
        AddLog(LogLevel::error, "MQT: TLS handshake timed out");
        fail();
        return TcpStreamState::closing;
    }
    fail_handshake(progress);
    return TcpStreamState::closing;
}

void MqttTlsStream::fail_handshake(const TcpStreamIoState state) {
    platform::TlsDigest key{};
    const bool key_seen = tls_.server_key(key);
    if (key_seen && mode_ == MqttTlsMode::key_pin) {
        bool pinned = false;
        for (const auto& slot : pins_.slots)
            pinned |= slot != platform::TlsDigest{} && slot == key;
        if (!pinned) {
            AddLog(LogLevel::error, "MQT: TLS fingerprint mismatch, server fingerprint: %s",
                fingerprint_text(key).data());
            fail();
            return;
        }
    }
    const int error = tls_.last_error();
    if (state == TcpStreamIoState::closed && error == 0)
        AddLog(LogLevel::error, "MQT: TLS connection closed during the handshake");
    else
        AddLog(LogLevel::error, "MQT: TLS handshake failed, error %d%s%s", error,
            key_seen ? ", server fingerprint: " : "", key_seen ? fingerprint_text(key).data() : "");
    fail();
}

void MqttTlsStream::fail() {
    tls_.close();
    inner_.close(inner_.context);
    phase_ = Phase::failed;
}

TcpStreamOpenResult MqttTlsStream::open(
    void* const context, const std::string_view host, const std::uint16_t port, const bool secure) {
    auto& self = *static_cast<MqttTlsStream*>(context);
    self.tls_.close();
    if (!secure) {
        const auto result = self.inner_.open(self.inner_.context, host, port, false);
        self.phase_ = result == TcpStreamOpenResult::accepted ? Phase::plain : Phase::idle;
        return result;
    }
    self.phase_ = Phase::idle;
    const bool pinned = self.mode_ == MqttTlsMode::key_pin;
    if (!pinned && !platform::TlsClient::ca_time_ready()) {
        if (!self.clock_wait_logged_)
            AddLog(LogLevel::info, "MQT: TLS CA validation waits for valid UTC");
        self.clock_wait_logged_ = true;
        return TcpStreamOpenResult::deferred;
    }
    self.clock_wait_logged_ = false;
    std::array<char, kHostCapacity> name{};
    if (host.empty() || host.size() >= name.size() || host.find('\0') != std::string_view::npos)
        return TcpStreamOpenResult::invalid;
    std::memcpy(name.data(), host.data(), host.size());
    // The session exists before any TCP work, so an allocation failure is a plain connect
    // error that the client retries after its normal backoff.
    const auto started = pinned ? self.tls_.start(self.inner_, name.data(), self.pins_)
                                : self.tls_.start_ca(self.inner_, name.data());
    if (started != platform::TlsStartResult::started) {
        AddLog(LogLevel::error, started == platform::TlsStartResult::no_memory
                                    ? "MQT: no memory for a TLS session"
                                    : "MQT: TLS session could not start");
        return TcpStreamOpenResult::failed;
    }
    const auto result = self.inner_.open(self.inner_.context, host, port, false);
    if (result != TcpStreamOpenResult::accepted) {
        self.tls_.close();
        return result;
    }
    self.phase_ = Phase::connecting;
    return TcpStreamOpenResult::accepted;
}

TcpStreamIoResult MqttTlsStream::read(
    void* const context, std::uint8_t* const output, const std::size_t capacity) {
    auto& self = *static_cast<MqttTlsStream*>(context);
    if (self.phase_ == Phase::plain)
        return self.inner_.read(self.inner_.context, output, capacity);
    if (self.phase_ != Phase::ready || output == nullptr || capacity == 0U)
        return {TcpStreamIoState::unavailable, 0U};
    const auto result = self.tls_.read(output, capacity);
    if (result.state == TcpStreamIoState::failed && self.tls_.last_error() != 0)
        AddLog(LogLevel::error, "MQT: TLS error %d", self.tls_.last_error());
    return result;
}

TcpStreamIoResult MqttTlsStream::write(
    void* const context, const std::uint8_t* const input, const std::size_t size) {
    auto& self = *static_cast<MqttTlsStream*>(context);
    if (self.phase_ == Phase::plain)
        return self.inner_.write(self.inner_.context, input, size);
    if (self.phase_ != Phase::ready || input == nullptr || size == 0U)
        return {TcpStreamIoState::unavailable, 0U};
    // MqttClient reads after each write attempt, which frees the shared record buffer.
    if (self.tls_.receive_pending())
        return {TcpStreamIoState::would_block, 0U};
    const auto result = self.tls_.write(input, size);
    if (result.state != TcpStreamIoState::progressed)
        return result;
    // TcpStream has no flush, so each write ends its record; a record that the inner stream
    // cannot take yet leaves with the next read or write.
    const auto flushed = self.tls_.flush();
    if (flushed != TcpStreamIoState::progressed && flushed != TcpStreamIoState::would_block)
        return {flushed, 0U};
    return result;
}

void MqttTlsStream::close(void* const context) {
    auto& self = *static_cast<MqttTlsStream*>(context);
    if (self.phase_ == Phase::ready)
        self.tls_.close_notify();
    self.tls_.close();
    self.inner_.close(self.inner_.context);
    self.phase_ = Phase::idle;
}

} // namespace newmota
