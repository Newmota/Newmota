/*
  wget_service.cpp - bounded asynchronous HTTP file download

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
#include "services/network/wget_service.h"

#include "newmota/log.h"
#include "newmota/platform/platform.h"
#include "support/number.h"
#include "support/text.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>

namespace newmota {
namespace {
constexpr char kStagingPath[] = "/.newmota/wget.part";
constexpr std::uint32_t kIdleTimeout = 30000U;
constexpr std::uint32_t kTotalTimeout = 300000U;
constexpr unsigned kRedirectLimit = 5U;

bool is_redirect(const std::uint32_t code) {
    return code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
}
} // namespace

/** @brief Names the destination after the requested URL, also when redirects follow. */
bool WgetService::load_url(const std::string_view url) {
    auto& parsed = buffers_->url;
    if (!parsed.parse(url))
        return false;
#if !USE_WGET_TLS
    if (parsed.secure)
        return false;
#endif
    const std::string_view target{parsed.target.data()};
    const auto resource = target.substr(0, target.find('?'));
    auto basename = resource.substr(resource.find_last_of('/') + 1U);
    if (basename.empty())
        basename = "index.html";
    if (basename == ".newmota" || basename.size() + 1U >= destination_.size())
        return false;
    destination_.fill('\0');
    destination_[0] = '/';
    std::memcpy(destination_.data() + 1, basename.data(), basename.size());
    return true;
}

/** @brief Clears the previous response and formats the request for the current URL. */
void WgetService::prepare_request() {
    auto& buffers = *buffers_;
    const auto& url = buffers.url;
    std::array<char, 8> port{};
    if (url.port != url.default_port())
        (void)std::snprintf(port.data(), port.size(), ":%u", static_cast<unsigned>(url.port));
    const auto length = std::snprintf(buffers.text.data(), buffers.text.size(),
        "GET %s HTTP/1.1\r\nHost: %s%s\r\nAccept-Encoding: identity\r\n"
        "Connection: close\r\nUser-Agent: Newmota-wget\r\n\r\n",
        url.target.data(), url.host.data(), port.data());
    request_size_ = static_cast<std::size_t>(length); // Buffers::text fits every parsed URL.
    sent_ = 0;
    line_size_ = 0;
    buffers.code = 0;
    buffers.length_seen = buffers.unsupported = false;
}

/** @brief Reports retained status or reserves one transfer after checking application leases. */
CommandStatus WgetService::command(const CommandRequest& request, CommandOutput& output) {
    if (request.is_query()) {
        return output.format("{\"wget\":{\"State\":\"%s\",\"Destination\":", state_name()) &&
                       output.json_string(destination_.data()) &&
                       output.format(",\"Received\":%lu,\"Total\":%lu,\"Error\":",
                           static_cast<unsigned long>(received_),
                           static_cast<unsigned long>(expected_)) &&
                       output.json_string(error_) && output.write("}}")
                   ? CommandStatus::handled
                   : CommandStatus::failed;
    }
    if (request.payload.empty())
        return CommandStatus::invalid;
    const auto started = start(request.payload);
    if (started == StartResult::busy) {
        (void)output.write("{\"wget\":\"Busy\"}");
        return CommandStatus::failed;
    }
    if (started == StartResult::invalid_url) {
#if USE_WGET_TLS
        (void)output.write("{\"wget\":\"Invalid HTTP or HTTPS URL\"}");
#else
        (void)output.write("{\"wget\":\"Invalid HTTP URL\"}");
#endif
        return CommandStatus::invalid;
    }
    if (started == StartResult::unavailable) {
        (void)output.write("{\"wget\":\"Unavailable\"}");
        return CommandStatus::failed;
    }
    if (started == StartResult::time_unavailable) {
        (void)output.write("{\"wget\":\"TLS CA validation requires valid UTC\"}");
        return CommandStatus::failed;
    }
    if (started == StartResult::no_memory) {
        (void)output.write("{\"wget\":\"Out of memory\"}");
        return CommandStatus::failed;
    }
    return output.write("{\"wget\":\"Started\"}") ? CommandStatus::handled : CommandStatus::failed;
}

WgetService::StartResult WgetService::start(const std::string_view url) {
    if (active() || (busy_probe_ != nullptr && busy_probe_(busy_context_)))
        return StartResult::busy;
    buffers_.reset(new (std::nothrow) Buffers{});
    if (!buffers_)
        return StartResult::no_memory;
    if (!load_url(url)) {
        buffers_.reset();
        return StartResult::invalid_url;
    }
    // The status names the new destination from here on, also when a check below refuses it.
    result_ = "idle";
    error_ = "";
    received_ = expected_ = 0;
#if USE_WGET_TLS
    if (buffers_->url.secure && !platform::TlsClient::ca_time_ready()) {
        buffers_.reset();
        return StartResult::time_unavailable;
    }
#endif
    if (!filesystem::is_mounted() || stream_.state == nullptr || stream_.open == nullptr ||
        stream_.read == nullptr || stream_.write == nullptr || stream_.close == nullptr) {
        buffers_.reset();
        return StartResult::unavailable;
    }
    started_at_ = progress_at_ = polled_at_ = platform::monotonic_milliseconds();
    cleanup_timed_out_ = false;
    state_ = State::preparing;
    return StartResult::started;
}

bool WgetService::completed() const {
    return !active() && std::strcmp(result_, "completed") == 0;
}

/** @brief Discards any unfinished staging file and drains the native connection. */
void WgetService::release() {
    if (writer_.native != nullptr)
        (void)filesystem::close(writer_);
    (void)filesystem::remove_if_exists(kStagingPath);
    buffers_.reset();
    stream_.close(stream_.context);
    cleanup_started_at_ = polled_at_;
    state_ = State::draining;
}

/** @brief Records the failure without changing the previously committed destination. */
void WgetService::fail(const char* reason) {
    result_ = "failed";
    error_ = reason;
    AddLog(LogLevel::error, "WGET: failed: %s", reason);
    release();
}

/** @brief Commits only a complete synchronized staging file with LittleFS atomic rename. */
void WgetService::finish() {
    const bool closed = filesystem::close(writer_);
    if (!closed || filesystem::rename(kStagingPath, destination_.data()) !=
                       filesystem::MutationResult::succeeded) {
        fail("File commit failed");
        return;
    }
#if USE_WGET_TLS
    if (buffers_->url.secure)
        buffers_->tls.close_notify();
#endif
    result_ = "completed";
    AddLog(LogLevel::info, "WGET: saved %s (%lu bytes)", destination_.data(),
        static_cast<unsigned long>(received_));
    release();
}

/** @brief Applies one received slice within the declared response length. */
bool WgetService::consume(const std::uint8_t* bytes, std::size_t size) {
    if (size > expected_ - received_ ||
        filesystem::write(writer_, bytes, size) != filesystem::MutationResult::succeeded) {
        fail("Body length or filesystem write failed");
        return false;
    }
    received_ += static_cast<std::uint32_t>(size);
    if (received_ == expected_)
        state_ = State::checking_end;
    return true;
}

/** @brief Collects one header line. Long lines are cut: only short fields and Location matter. */
bool WgetService::header_byte(const char byte) {
    auto& text = buffers_->text;
    if (byte != '\n') {
        if (line_size_ < text.size())
            text[line_size_] = byte;
        ++line_size_;
        return true;
    }
    const bool whole = line_size_ <= text.size();
    std::string_view line{text.data(), std::min(line_size_, text.size())};
    if (whole && !line.empty() && line.back() == '\r')
        line.remove_suffix(1);
    line_size_ = 0;
    if (buffers_->code == 0)
        return status_line(line);
    if (line.empty())
        return buffers_->code == 200 ? begin_body() : follow_redirect();
    return header_field(line, whole);
}

/** @brief Accepts HTTP/1.x with status 200 or a redirect. */
bool WgetService::status_line(const std::string_view status) {
    if (status.size() < 12 || status.substr(0, 7) != "HTTP/1." ||
        (status[7] != '0' && status[7] != '1') || status[8] != ' ' ||
        (status.size() > 12 && status[12] != ' ') ||
        !support::parse_unsigned_decimal(status.substr(9, 3), 999, buffers_->code)) {
        fail("Invalid HTTP status line");
        return false;
    }
    if (buffers_->code != 200 && !is_redirect(buffers_->code)) {
        fail("HTTP status is neither 200 nor a redirect");
        return false;
    }
    return true;
}

/** @brief Keeps the framing of a 200 response, or the resolved Location of a redirect. */
bool WgetService::header_field(const std::string_view line, const bool whole) {
    auto& buffers = *buffers_;
    const auto colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0 || line.front() == ' ' ||
        line.front() == '\t') {
        fail("Invalid HTTP header");
        return false;
    }
    const auto name = line.substr(0, colon);
    const auto value = support::trim_ascii(line.substr(colon + 1));
    if (buffers.code != 200) {
        if (!support::ascii_iequals(name, "location"))
            return true;
        if (!buffers.next)
            buffers.next.reset(new (std::nothrow) support::HttpUrl);
        if (!buffers.next) {
            fail("Out of memory");
            return false;
        }
        if (!whole || !buffers.next->parse(value, &buffers.url)) {
            fail("Invalid or too long redirect location");
            return false;
        }
    } else if (support::ascii_iequals(name, "content-length")) {
        if (buffers.length_seen || !support::parse_unsigned_decimal(value,
                                       std::numeric_limits<std::uint32_t>::max(), expected_)) {
            fail("Invalid Content-Length");
            return false;
        }
        buffers.length_seen = true;
    } else if (support::ascii_iequals(name, "transfer-encoding") ||
               (support::ascii_iequals(name, "content-encoding") &&
                   !support::ascii_iequals(value, "identity"))) {
        buffers.unsupported = true;
    }
    return true;
}

/** @brief Closes this hop; the next one opens like the first, with its own TLS validation. */
bool WgetService::follow_redirect() {
    auto& buffers = *buffers_;
    const char* refused = nullptr;
    if (!buffers.next)
        refused = "HTTP redirect without a location";
    else if (buffers.redirects == kRedirectLimit)
        refused = "More than 5 HTTP redirects";
    else if (buffers.url.secure && !buffers.next->secure)
        refused = "Redirect from HTTPS to HTTP refused";
#if USE_WGET_TLS
    else if (buffers.next->secure && !platform::TlsClient::ca_time_ready())
        refused = "TLS CA validation requires valid UTC";
#else
    else if (buffers.next->secure)
        refused = "Redirect to HTTPS needs a build with USE_WGET_TLS";
#endif
    if (refused != nullptr) {
        fail(refused);
        return false;
    }
    ++buffers.redirects;
    buffers.url = *buffers.next;
    buffers.next.reset();
    AddLog(LogLevel::info, "WGET: redirect to %s://%s", buffers.url.secure ? "https" : "http",
        buffers.url.host.data());
#if USE_WGET_TLS
    buffers.tls.close();
#endif
    stream_.close(stream_.context);
    state_ = State::closing;
    progress_at_ = polled_at_;
    return false;
}

/** @brief Opens staging for an unencoded body of known length that fits the filesystem. */
bool WgetService::begin_body() {
    if (!buffers_->length_seen || buffers_->unsupported) {
        fail("HTTP requires an unencoded Content-Length body");
        return false;
    }
    filesystem::SpaceInfo space{};
    if (filesystem::remove_if_exists(kStagingPath) != filesystem::MutationResult::succeeded ||
        !filesystem::space(space) || space.used_bytes > space.total_bytes ||
        expected_ > space.total_bytes - space.used_bytes ||
        filesystem::ensure_directory("/.newmota") != filesystem::MutationResult::succeeded ||
        filesystem::open_writer(kStagingPath, writer_) != filesystem::MutationResult::succeeded) {
        fail("Insufficient storage or staging file unavailable");
        return false;
    }
    state_ = expected_ == 0 ? State::checking_end : State::body;
    return true;
}

/** @brief Keeps the last outcome queryable after the active transport phases finish. */
const char* WgetService::state_name() const {
    switch (state_) {
    case State::idle:
        return result_;
    case State::preparing:
        return "preparing";
    case State::closing:
        return "closing-connection";
    case State::connecting:
        return "connecting";
#if USE_WGET_TLS
    case State::handshaking:
        return "tls-handshake";
    case State::flushing:
        return "sending-request";
#endif
    case State::sending:
        return "sending-request";
    case State::headers:
        return "receiving-headers";
    case State::body:
        return "downloading";
    case State::checking_end:
        return "checking-response-end";
    case State::draining:
        return cleanup_timed_out_ ? "cleanup-fault" : "closing-connection";
    }
    return "failed";
}

#if USE_WGET_TLS
void WgetService::tls_progress(std::uint32_t previous, std::uint32_t now) {
    if (buffers_->tls.received() != previous)
        progress_at_ = now;
}
#endif

/** @brief Performs one nonblocking operation and bounds inactivity, total time, and cleanup. */
void WgetService::poll(std::uint32_t now, bool network_ready, bool restart_pending) {
    if (!active())
        return;
    polled_at_ = now;
    if (state_ == State::draining) {
        const auto native = stream_.state(stream_.context);
        if (native == platform::TcpStreamState::idle ||
            native == platform::TcpStreamState::unavailable) {
            state_ = State::idle;
        } else if (!cleanup_timed_out_ && now - cleanup_started_at_ >= 5000U) {
            // Native open stays busy until closure completes, even after this lease expires.
            cleanup_timed_out_ = true;
            result_ = "failed";
            error_ = "TCP cleanup timeout";
            AddLog(LogLevel::error, "WGET: failed: %s", error_);
            state_ = State::idle;
        }
        return;
    }
    if (restart_pending || now - started_at_ >= kTotalTimeout ||
        now - progress_at_ >= kIdleTimeout) {
        fail(restart_pending ? "Restart pending" : "HTTP timeout");
        return;
    }
    if (state_ == State::preparing) {
        // Allow the command response to leave before disconnecting shared MQTT.
        if (now - started_at_ < 1200U)
            return;
        stream_.close(stream_.context);
        state_ = State::closing;
        progress_at_ = now;
        return;
    }
    const auto native = stream_.state(stream_.context);
    if (state_ == State::closing) {
        if (now - progress_at_ >= 5000U) {
            fail("TCP close or network readiness timeout");
        } else if (native == platform::TcpStreamState::idle && network_ready) {
            const auto& url = buffers_->url;
            const auto opened = stream_.open(stream_.context, url.host.data(), url.port, false);
            if (opened == platform::TcpStreamOpenResult::accepted) {
                prepare_request();
#if USE_WGET_TLS
                if (url.secure) {
                    const auto started = buffers_->tls.start_ca(stream_, url.host.data());
                    if (started != platform::TlsStartResult::started) {
                        fail(started == platform::TlsStartResult::no_memory
                                 ? "Out of memory for TLS session"
                                 : "TLS session could not start");
                        return;
                    }
                }
#endif
                state_ = State::connecting;
                progress_at_ = now;
            } else if (opened != platform::TcpStreamOpenResult::busy) {
                fail("TCP open failed");
            }
        } else if (native == platform::TcpStreamState::unavailable) {
            fail("TCP unavailable");
        }
        return;
    }
    if (state_ == State::connecting) {
        if (native == platform::TcpStreamState::connected) {
#if USE_WGET_TLS
            state_ = buffers_->url.secure ? State::handshaking : State::sending;
#else
            state_ = State::sending;
#endif
            progress_at_ = now;
        } else if (native != platform::TcpStreamState::connecting) {
            fail("HTTP connection failed");
        }
        return;
    }
#if USE_WGET_TLS
    if (state_ == State::handshaking || state_ == State::flushing) {
        const bool handshake = state_ == State::handshaking;
        const auto previous = buffers_->tls.received();
        const auto result = handshake ? buffers_->tls.handshake() : buffers_->tls.flush();
        tls_progress(previous, now);
        if (result == platform::TcpStreamIoState::progressed) {
            state_ = handshake ? State::sending : State::headers;
            progress_at_ = now;
        } else if (result != platform::TcpStreamIoState::would_block) {
            AddLog(LogLevel::error, "WGET: TLS error %d", buffers_->tls.last_error());
            fail(handshake ? "TLS handshake failed" : "TLS request failed");
        }
        return;
    }
#endif
    if (state_ == State::sending) {
        const auto* data = reinterpret_cast<const std::uint8_t*>(buffers_->text.data() + sent_);
#if USE_WGET_TLS
        const auto written = buffers_->url.secure
                                 ? buffers_->tls.write(data, request_size_ - sent_)
                                 : stream_.write(stream_.context, data, request_size_ - sent_);
#else
        const auto written = stream_.write(stream_.context, data, request_size_ - sent_);
#endif
        if (written.state == platform::TcpStreamIoState::progressed && written.size > 0 &&
            written.size <= request_size_ - sent_) {
            sent_ += written.size;
            progress_at_ = now;
            if (sent_ == request_size_) {
#if USE_WGET_TLS
                state_ = buffers_->url.secure ? State::flushing : State::headers;
#else
                state_ = State::headers;
#endif
            }
        } else if (written.state != platform::TcpStreamIoState::would_block) {
            fail("HTTP request failed");
        }
        return;
    }
    std::array<std::uint8_t, 512> body{};
#if USE_WGET_TLS
    const auto previous = buffers_->url.secure ? buffers_->tls.received() : 0U;
    const auto read = buffers_->url.secure
                          ? buffers_->tls.read(body.data(), body.size())
                          : stream_.read(stream_.context, body.data(), body.size());
    if (buffers_->url.secure)
        tls_progress(previous, now);
#else
    const auto read = stream_.read(stream_.context, body.data(), body.size());
#endif
    if (read.state == platform::TcpStreamIoState::progressed && read.size > 0 &&
        read.size <= body.size()) {
        progress_at_ = now;
        std::size_t offset = 0;
        while (state_ == State::headers) {
            if (offset == read.size)
                return;
            if (!header_byte(static_cast<char>(body[offset++])))
                return;
        }
        if (offset < read.size)
            (void)consume(body.data() + offset, read.size - offset);
#if USE_WGET_TLS
        // TLS authenticates the exact length-delimited body. A peer may omit close_notify.
        if (state_ == State::checking_end && buffers_->url.secure)
            finish();
#endif
    } else if (read.state == platform::TcpStreamIoState::closed && state_ == State::checking_end) {
        finish();
    } else if (read.state != platform::TcpStreamIoState::would_block) {
        fail("HTTP response ended early");
    }
}
} // namespace newmota
