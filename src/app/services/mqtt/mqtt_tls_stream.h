/*
  mqtt_tls_stream.h - TLS stream adapter for the MQTT client

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file mqtt_tls_stream.h
 * @brief Wraps the plain MQTT TcpStream in a TLS session and is itself a TcpStream.
 */
#pragma once

#include "newmota/platform/tcp_stream.h"
#include "newmota/platform/tls_client.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace newmota {

/** @brief How a secure connection authenticates the broker (SetOption132). */
enum class MqttTlsMode : std::uint8_t {
    certificate_authority, ///< 0: chain to a trusted root with date and host name checks
    key_pin,               ///< 1: SHA-256 of the broker's SubjectPublicKeyInfo in a slot
};

/**
 * @brief Gives MqttClient one TcpStream that adds TLS when it is opened with secure set.
 *
 * A plain open passes every call to the inner stream. A secure open allocates the TLS
 * session first, then opens the inner stream as plain TCP; state() runs the handshake and
 * reports connected only after it, within the adapter's own deadline. A TLS failure closes
 * the inner stream and reports closing until the client closes; the connection never
 * continues as plain TCP. In CA mode a secure open is deferred until the clock can validate
 * certificate dates. close() sends close_notify where it can and frees the session,
 * so the record buffer lives only while a secure connection does. Calls are serialized by
 * the application loop.
 */
class MqttTlsStream final {
  public:
    /** @brief Wraps @p inner, which this adapter alone opens and closes for MQTT. */
    explicit MqttTlsStream(platform::TcpStream inner) : inner_(inner) {}

    MqttTlsStream(const MqttTlsStream&) = delete;
    MqttTlsStream& operator=(const MqttTlsStream&) = delete;

    /** @brief Copies the broker authentication that the next secure open uses. */
    void configure(MqttTlsMode mode, const platform::TlsKeyPins& pins) {
        mode_ = mode;
        pins_ = pins;
    }

    /** @brief Returns this adapter as a TcpStream; valid while the object lives. */
    [[nodiscard]] platform::TcpStream stream() {
        return {this, &MqttTlsStream::state, &MqttTlsStream::open, &MqttTlsStream::read,
            &MqttTlsStream::write, &MqttTlsStream::close};
    }

  private:
    enum class Phase : std::uint8_t { idle, plain, connecting, handshaking, ready, failed };

    static platform::TcpStreamState state(void* context);
    static platform::TcpStreamOpenResult open(
        void* context, std::string_view host, std::uint16_t port, bool secure);
    static platform::TcpStreamIoResult read(
        void* context, std::uint8_t* output, std::size_t capacity);
    static platform::TcpStreamIoResult write(
        void* context, const std::uint8_t* input, std::size_t size);
    static void close(void* context);

    /** @brief Advances a secure connection and maps it to the client-visible state. */
    [[nodiscard]] platform::TcpStreamState advance();
    /** @brief Logs why the handshake ended and closes both layers. */
    void fail_handshake(platform::TcpStreamIoState state);
    /** @brief Frees the session and closes the inner stream, keeping the failure visible. */
    void fail();

    platform::TcpStream inner_;
    platform::TlsClient tls_{};
    platform::TlsKeyPins pins_{};
    std::uint32_t deadline_{};
    MqttTlsMode mode_{MqttTlsMode::certificate_authority};
    Phase phase_{Phase::idle};
    bool clock_wait_logged_{};
};

} // namespace newmota
