/*
  http_client.cpp - bounded outbound HTTP client for Berry webclient

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file http_client.cpp
 * @brief Implements HTTP/1.x requests and incremental response framing.
 */
#include "services/berry/modules/webclient/http_client.h"

#include "core/storage/filesystem.h"
#include "newmota/platform/platform.h"
#include "newmota/platform/tcp_stream.h"
#include "newmota_features.h"
#include "services/berry/berry_service.h"
#include "support/text.h"

#if USE_BERRY_WEBCLIENT_TLS
#include "newmota/platform/webclient_tls.h"
#endif

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>
#include <new>
#include <utility>

namespace newmota::webclient {
namespace {

using platform::TcpStreamIoState;
using platform::TcpStreamState;
using support::ascii_iequals;

constexpr std::size_t kHostCapacity = 128U;
constexpr std::size_t kTargetCapacity = 768U;
constexpr std::size_t kLineCapacity = 1024U;
constexpr std::size_t kHeaderBudget = 8192U;
constexpr std::size_t kCustomFieldName = 64U;
constexpr std::size_t kCustomFieldValue = 512U;
constexpr unsigned kRedirectLimit = 5U;
constexpr unsigned kInformationalLimit = 8U;
constexpr int kConnectError = -1;
constexpr int kSendError = -2;
constexpr int kReadError = -5;
constexpr int kFramingError = -8;
constexpr int kFileError = -10;
constexpr int kTimeout = -11;
constexpr int kTlsError = -12;
constexpr int kTooLarge = -13;
constexpr int kNoMemory = -14;
constexpr char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

Client* active{};
bool reap_needed{};

bool digit(const char c) {
    return c >= '0' && c <= '9';
}

bool alphanumeric(const char c) {
    const char lower = support::ascii_lower(c);
    return digit(c) || (lower >= 'a' && lower <= 'z');
}

int hex_digit(const char c) {
    const char lower = support::ascii_lower(c);
    return digit(c) ? c - '0' : lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : -1;
}

/** @brief Parses an entire numeric field without overflow or a sign. */
bool number(
    const std::string_view text, const unsigned radix, const unsigned limit, unsigned& value) {
    if (text.empty())
        return false;
    value = 0;
    for (const char c : text) {
        const auto digit_value = hex_digit(c);
        if (digit_value < 0 || static_cast<unsigned>(digit_value) >= radix ||
            value > (limit - static_cast<unsigned>(digit_value)) / radix)
            return false;
        value = value * radix + static_cast<unsigned>(digit_value);
    }
    return true;
}

bool token(const std::string_view text) {
    if (text.empty())
        return false;
    for (const char c : text) {
        if (!alphanumeric(c) && std::string_view{"!#$%&'*+-.^`_|~"}.find(c) == text.npos)
            return false;
    }
    return true;
}

bool field_value(const std::string_view text) {
    for (const auto c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if ((byte < 0x20U && byte != '\t') || byte == 0x7fU)
            return false;
    }
    return true;
}

bool split_field(const std::string_view text, std::string_view& name, std::string_view& value) {
    const auto colon = text.find(':');
    if (colon == text.npos)
        return false;
    name = text.substr(0, colon);
    value = text.substr(colon + 1U);
    if (!token(name) || !field_value(value))
        return false;
    value = support::trim_ascii(value);
    return true;
}

bool url_characters(const std::string_view text) {
    for (const auto c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20U || byte >= 0x7fU || c == '\\' || c == '"' || c == '<' || c == '>')
            return false;
    }
    return true;
}

bool valid_path(std::string_view path) {
    if (path.empty() || path.size() >= 192U || path.front() != '/' || path.back() == '/')
        return false;
    for (const auto c : path) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20U || byte == 0x7fU || c == '\\')
            return false;
    }
    path.remove_prefix(1);
    while (!path.empty()) {
        const auto separator = path.find('/');
        const auto component = path.substr(0, separator);
        if (component.empty() || component == "." || component == ".." ||
            ascii_iequals(component, ".newmota"))
            return false;
        if (separator == path.npos)
            break;
        path.remove_prefix(separator + 1U);
    }
    return true;
}

bool elapsed(const std::uint32_t start, const std::uint32_t duration) {
    return platform::monotonic_milliseconds() - start >= duration;
}

void wait_for_network() {
    platform::sleep_for_milliseconds(1U);
}

} // namespace

/** @brief Validated IPv4/DNS authority and origin-form request target. */
struct Client::Url {
    std::array<char, kHostCapacity> host{};
    std::array<char, kTargetCapacity> target{};
    std::uint16_t port{};
    bool secure{};

    [[nodiscard]] std::uint16_t default_port() const { return secure ? 443U : 80U; }

    /** @brief Merges a redirect reference with its originating path and removes dot segments. */
    [[nodiscard]] bool set_target(std::string_view prefix, const std::string_view tail) {
        if (prefix.size() + tail.size() >= target.size())
            return false;
        if (!prefix.empty())
            std::memcpy(target.data(), prefix.data(), prefix.size());
        if (!tail.empty())
            std::memcpy(target.data() + prefix.size(), tail.data(), tail.size());
        const std::string_view merged{target.data(), prefix.size() + tail.size()};
        const auto path = merged.substr(0, merged.find('?'));
        std::size_t end = 0U;
        std::size_t start = 1U;
        while (start <= path.size()) {
            const auto slash = path.find('/', start);
            const auto component = path.substr(start, slash == path.npos ? slash : slash - start);
            if (component == ".." && end != 0U) {
                while (end != 0U && target[--end] != '/') {}
            }
            if ((component != "." && component != "..") || slash == path.npos) {
                target[end++] = '/';
                if (component != "." && component != "..") {
                    std::memmove(target.data() + end, component.data(), component.size());
                    end += component.size();
                }
            }
            if (slash == path.npos)
                break;
            start = slash + 1U;
        }
        const auto query = merged.substr(path.size());
        std::memmove(target.data() + end, query.data(), query.size());
        target[end + query.size()] = '\0';
        return true;
    }

    /** @brief Handles an absolute URL or resolves a Location reference against @p base. */
    [[nodiscard]] bool parse(std::string_view reference, const Url* base = nullptr,
        std::string_view* userinfo = nullptr) {
        if (reference.empty() || !url_characters(reference))
            return false;
        reference = reference.substr(0, reference.find('#'));
        if (ascii_iequals(reference.substr(0, 7), "http://")) {
            secure = false;
            reference.remove_prefix(7);
        } else if (ascii_iequals(reference.substr(0, 8), "https://")) {
            secure = true;
            reference.remove_prefix(8);
        } else if (base && reference.substr(0, 2) == "//") {
            secure = base->secure;
            reference.remove_prefix(2);
        } else {
            if (!base ||
                reference.substr(0, reference.find_first_of("/?")).find(':') != reference.npos)
                return false;
            host = base->host;
            secure = base->secure;
            port = base->port;
            const std::string_view previous = base->target.data();
            const auto resource = previous.substr(0, previous.find('?'));
            if (reference.empty())
                return set_target(previous, {});
            if (reference.front() == '/')
                return set_target({}, reference);
            if (reference.front() == '?')
                return set_target(resource, reference);
            return set_target(resource.substr(0, resource.rfind('/') + 1U), reference);
        }

        const auto target_start = reference.find_first_of("/?");
        auto authority = reference.substr(0, target_start);
        const auto at = authority.rfind('@');
        if (at != authority.npos) {
            // As in Tasmota, user information in the request URL becomes Basic credentials.
            if (userinfo == nullptr)
                return false;
            *userinfo = authority.substr(0, at);
            authority.remove_prefix(at + 1U);
        }
        const auto colon = authority.find(':');
        const auto name = authority.substr(0, colon);
        if (name.empty() || name.size() >= host.size())
            return false;
        for (const auto c : name) {
            if (!alphanumeric(c) && c != '.' && c != '-' && c != '_')
                return false;
        }
        unsigned port_value = default_port();
        if (colon != authority.npos &&
            (!number(authority.substr(colon + 1U), 10U, UINT16_MAX, port_value) ||
                port_value == 0U))
            return false;
        std::memcpy(host.data(), name.data(), name.size());
        host[name.size()] = '\0';
        port = static_cast<std::uint16_t>(port_value);
        const auto suffix =
            target_start == reference.npos ? std::string_view{} : reference.substr(target_start);
        return set_target(suffix.empty() || suffix.front() == '?' ? "/" : "", suffix);
    }

    [[nodiscard]] bool same_origin(const Url& other) const {
        return secure == other.secure && port == other.port &&
               ascii_iequals(host.data(), other.host.data());
    }
};

enum class BodyMode { none, fixed, until_closed, chunked };

/** @brief Allocated only while sending a request or retaining an unread response. */
struct Client::Exchange {
    std::array<std::uint8_t, 1024U> bytes{};
    std::array<char, kLineCapacity> line{};
    Text location{};
    std::size_t offset{};
    std::size_t end{};
    unsigned remaining{};
    BodyMode mode{BodyMode::none};
    bool chunk_delimiter{};
    bool eof{};
    bool secure{};
};

bool Text::set(const std::string_view text) {
    if (text.empty()) {
        value_.reset();
        return true;
    }
    std::unique_ptr<char[]> next{new (std::nothrow) char[text.size() + 1U]};
    if (!next)
        return false;
    std::memcpy(next.get(), text.data(), text.size());
    next[text.size()] = '\0';
    value_ = std::move(next);
    return true;
}

std::string_view Text::view() const {
    return value_ ? std::string_view{value_.get()} : std::string_view{};
}

Client::Client() = default;

Client::~Client() {
    close_transport();
}

ConfigResult Client::begin(const std::string_view text) {
    std::unique_ptr<Url> url{new (std::nothrow) Url};
    if (!url)
        return ConfigResult::no_memory;
    std::string_view userinfo{};
    if (!url->parse(text, nullptr, &userinfo))
        return ConfigResult::invalid;
#if !USE_BERRY_WEBCLIENT_TLS
    if (url->secure)
        return ConfigResult::invalid;
#endif
    if (!userinfo.empty()) {
        const auto colon = userinfo.find(':');
        const auto result = auth(userinfo.substr(0, colon),
            colon == userinfo.npos ? std::string_view{} : userinfo.substr(colon + 1U));
        if (result != ConfigResult::ok)
            return result;
    }
    close();
    url_ = std::move(url);
    return ConfigResult::ok;
}

void Client::close_transport() {
    if (active == this) {
#if USE_BERRY_WEBCLIENT_TLS
        platform::webclient_tls::close();
#endif
        const auto stream = platform::webclient_tcp_stream();
        stream.close(stream.context);
        active = nullptr;
        reap_needed = true;
    }
    exchange_.reset();
}

void Client::close() {
    close_transport();
    body_.reset();
    response_size_ = -1;
    body_state_ = kReadError;
    for (auto& field : response_headers_)
        (void)field.value.set({});
}

bool Client::connected() const {
    return active == this;
}

void Client::poll() {
    if (reap_needed) {
        const auto stream = platform::webclient_tcp_stream();
        reap_needed = stream.state(stream.context) != TcpStreamState::idle;
    }
}

ConfigResult Client::user_agent(const std::string_view value) {
    if (value.size() > kCustomFieldValue || !field_value(value))
        return ConfigResult::invalid;
    return agent_.set(value) ? ConfigResult::ok : ConfigResult::no_memory;
}

ConfigResult Client::auth(const std::string_view encoded) {
    if (encoded.size() > kCustomFieldValue)
        return ConfigResult::invalid;
    for (const auto c : encoded) {
        if (!alphanumeric(c) && c != '+' && c != '/' && c != '=')
            return ConfigResult::invalid;
    }
    return authorization_.set(encoded) ? ConfigResult::ok : ConfigResult::no_memory;
}

ConfigResult Client::auth(const std::string_view username, const std::string_view password) {
    constexpr std::size_t max_input = (kCustomFieldValue / 4U) * 3U;
    if (username.size() >= max_input || password.size() >= max_input - username.size() ||
        username.find(':') != username.npos || !field_value(username) || !field_value(password))
        return ConfigResult::invalid;
    // Encode the two strings and the separator without creating another plaintext copy.
    std::array<char, kCustomFieldValue> encoded{};
    unsigned bits = 0;
    unsigned accumulator = 0;
    std::size_t size = 0;
    for (std::size_t i = 0; i < username.size() + 1U + password.size(); ++i) {
        const char c = i < username.size()    ? username[i]
                       : i == username.size() ? ':'
                                              : password[i - username.size() - 1U];
        accumulator = (accumulator << 8U) | static_cast<unsigned char>(c);
        bits += 8U;
        while (bits >= 6U) {
            bits -= 6U;
            encoded[size++] = kBase64[(accumulator >> bits) & 63U];
        }
    }
    if (bits)
        encoded[size++] = kBase64[(accumulator << (6U - bits)) & 63U];
    while (size % 4U)
        encoded[size++] = '=';
    return authorization_.set({encoded.data(), size}) ? ConfigResult::ok : ConfigResult::no_memory;
}

ConfigResult Client::add_header(const std::string_view name, const std::string_view value,
    const bool first, const bool replace) {
    if (name.size() > kCustomFieldName || value.size() > kCustomFieldValue || !token(name) ||
        !field_value(value) || ascii_iequals(name, "Host") || ascii_iequals(name, "Connection") ||
        ascii_iequals(name, "Content-Length") || ascii_iequals(name, "Transfer-Encoding") ||
        ascii_iequals(name, "User-Agent") || ascii_iequals(name, "Expect") ||
        ascii_iequals(name, "Upgrade"))
        return ConfigResult::invalid;
    auto index = request_header_count_;
    if (replace) {
        for (std::size_t i = 0; i < request_header_count_; ++i) {
            if (ascii_iequals(name, request_headers_[i].name.view())) {
                index = i;
                break;
            }
        }
    }
    if (index == request_headers_.size())
        return ConfigResult::invalid;
    Header incoming{};
    if (!incoming.name.set(name) || !incoming.value.set(value))
        return ConfigResult::no_memory;
    if (index == request_header_count_)
        ++request_header_count_;
    if (first) {
        for (; index > 0U; --index)
            request_headers_[index] = std::move(request_headers_[index - 1U]);
    }
    request_headers_[index] = std::move(incoming);
    return ConfigResult::ok;
}

ConfigResult Client::collect_headers(const std::string_view* names, const std::size_t count) {
    if (count > response_headers_.size())
        return ConfigResult::invalid;
    std::array<Header, kHeaderCount> incoming{};
    for (std::size_t i = 0; i < count; ++i) {
        if (names[i].size() > kCustomFieldName || !token(names[i]))
            return ConfigResult::invalid;
        if (!incoming[i].name.set(names[i]))
            return ConfigResult::no_memory;
    }
    response_headers_ = std::move(incoming);
    response_header_count_ = count;
    return ConfigResult::ok;
}

std::string_view Client::header(const std::string_view name) const {
    for (std::size_t i = 0; i < response_header_count_; ++i) {
        if (ascii_iequals(name, response_headers_[i].name.view()))
            return response_headers_[i].value.view();
    }
    return {};
}

ConfigResult Client::pin_certificate(const std::string_view hex) {
#if USE_BERRY_WEBCLIENT_TLS
    if (hex.empty()) {
        certificate_.reset();
        return ConfigResult::ok;
    }
    platform::webclient_tls::CertificatePin pin{};
    std::size_t offset = 0U;
    for (std::size_t i = 0; i < pin.size(); ++i) {
        if (i && hex.size() == pin.size() * 3U - 1U && hex[offset++] != ':')
            return ConfigResult::invalid;
        if (hex.size() - offset < 2U)
            return ConfigResult::invalid;
        const int hi = hex_digit(hex[offset++]);
        const int lo = hex_digit(hex[offset++]);
        if (hi < 0 || lo < 0)
            return ConfigResult::invalid;
        pin[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    if (offset != hex.size())
        return ConfigResult::invalid;
    if (!certificate_)
        certificate_.reset(new (std::nothrow) platform::webclient_tls::CertificatePin);
    if (!certificate_)
        return ConfigResult::no_memory;
    *certificate_ = pin;
    return ConfigResult::ok;
#else
    (void)hex;
    return ConfigResult::invalid;
#endif
}

bool Client::expired() const {
    return berry_execution_deadline_reached() || elapsed(last_progress_, io_timeout);
}

int Client::open(const Url& url) {
    if (url.secure && !certificate_)
        return kTlsError;
    const auto stream = platform::webclient_tcp_stream();
    const auto start = platform::monotonic_milliseconds();
    while (true) {
        if (berry_execution_deadline_reached() || elapsed(start, connect_timeout))
            return kTimeout;
        if (stream.state(stream.context) == TcpStreamState::idle) {
            const auto outcome = stream.open(stream.context, url.host.data(), url.port, false);
            if (outcome != platform::TcpStreamOpenResult::busy) {
                active = this;
                reap_needed = false;
                if (outcome != platform::TcpStreamOpenResult::accepted)
                    return kConnectError;
                break;
            }
        }
        wait_for_network();
    }
    while (true) {
        if (berry_execution_deadline_reached() || elapsed(start, connect_timeout))
            return kTimeout;
        const auto state = stream.state(stream.context);
        if (state == TcpStreamState::connected)
            break;
        if (state != TcpStreamState::connecting)
            return kConnectError;
        wait_for_network();
    }
#if USE_BERRY_WEBCLIENT_TLS
    if (url.secure) {
        using platform::webclient_tls::StartResult;
        const auto started = platform::webclient_tls::start(stream, url.host.data(), *certificate_);
        if (started != StartResult::started)
            return started == StartResult::no_memory ? kNoMemory : kTlsError;
        auto state = platform::webclient_tls::handshake();
        while (state == TcpStreamIoState::would_block) {
            if (berry_execution_deadline_reached() || elapsed(start, connect_timeout))
                return kTimeout;
            wait_for_network();
            state = platform::webclient_tls::handshake();
        }
        if (state != TcpStreamIoState::progressed)
            return kTlsError;
    }
#endif
    exchange_->secure = url.secure;
    last_progress_ = platform::monotonic_milliseconds();
    return 0;
}

bool Client::send(std::string_view text) {
    const auto stream = platform::webclient_tcp_stream();
    while (!text.empty() && !expired()) {
        const auto* data = reinterpret_cast<const std::uint8_t*>(text.data());
#if USE_BERRY_WEBCLIENT_TLS
        const auto result = exchange_->secure ? platform::webclient_tls::write(data, text.size())
                                              : stream.write(stream.context, data, text.size());
#else
        const auto result = stream.write(stream.context, data, text.size());
#endif
        if (result.state == TcpStreamIoState::progressed) {
            text.remove_prefix(result.size);
            last_progress_ = platform::monotonic_milliseconds();
        } else if (result.state == TcpStreamIoState::would_block) {
            wait_for_network();
        } else {
            return false;
        }
    }
    return text.empty();
}

bool Client::send_request(const Url& url, const std::string_view method,
    const std::string_view input, const bool original_origin, const bool original_method) {
    char decimal[16];
    if (!send(method) || !send(" ") || !send(url.target.data()) || !send(" HTTP/1.1\r\nHost: ") ||
        !send(url.host.data()))
        return false;
    if (url.port != url.default_port()) {
        std::snprintf(decimal, sizeof(decimal), ":%u", static_cast<unsigned>(url.port));
        if (!send(decimal))
            return false;
    }
    if (!send("\r\nConnection: close\r\nUser-Agent: ") ||
        !send(agent_.view().empty() ? "Newmota" : agent_.view()) || !send("\r\n"))
        return false;
    bool accept_encoding = false;
    if (method != "GET") {
        std::snprintf(decimal, sizeof(decimal), "%lu", static_cast<unsigned long>(input.size()));
        if (!send("Content-Length: ") || !send(decimal) || !send("\r\n"))
            return false;
    }
    if (original_origin) {
        if (!authorization_.view().empty() &&
            (!send("Authorization: Basic ") || !send(authorization_.view()) || !send("\r\n")))
            return false;
        for (std::size_t i = 0; i < request_header_count_; ++i) {
            const auto name = request_headers_[i].name.view();
            if ((!original_method && ascii_iequals(name, "Content-Type")) ||
                (!authorization_.view().empty() && ascii_iequals(name, "Authorization")))
                continue;
            accept_encoding |= ascii_iequals(name, "Accept-Encoding");
            if (!send(name) || !send(": ") || !send(request_headers_[i].value.view()) ||
                !send("\r\n"))
                return false;
        }
    }
    if ((!accept_encoding && !send("Accept-Encoding: identity\r\n")) || !send("\r\n") ||
        !send(input))
        return false;
#if USE_BERRY_WEBCLIENT_TLS
    if (url.secure) {
        while (!expired()) {
            const auto state = platform::webclient_tls::flush();
            if (state == TcpStreamIoState::progressed)
                return true;
            if (state != TcpStreamIoState::would_block)
                break;
            wait_for_network();
        }
        return false;
    }
#endif
    return true;
}

bool Client::fill() {
    auto& exchange = *exchange_;
    if (exchange.offset != exchange.end)
        return true;
    const auto stream = platform::webclient_tcp_stream();
    // Bytes that arrived while the script was busy are delivered before the idle timeout applies.
    for (;;) {
#if USE_BERRY_WEBCLIENT_TLS
        const auto result =
            exchange.secure
                ? platform::webclient_tls::read(exchange.bytes.data(), exchange.bytes.size())
                : stream.read(stream.context, exchange.bytes.data(), exchange.bytes.size());
#else
        const auto result =
            stream.read(stream.context, exchange.bytes.data(), exchange.bytes.size());
#endif
        if (result.state == TcpStreamIoState::progressed) {
            exchange.offset = 0U;
            exchange.end = result.size;
            last_progress_ = platform::monotonic_milliseconds();
            return true;
        }
        if (result.state != TcpStreamIoState::would_block) {
            exchange.eof = result.state == TcpStreamIoState::closed;
            return false;
        }
        if (expired())
            return false;
        wait_for_network();
    }
}

bool Client::line(std::string_view& text, std::size_t& budget) {
    auto& exchange = *exchange_;
    std::size_t end = 0U;
    while (end < exchange.line.size() && budget != 0U && fill()) {
        const auto c = static_cast<char>(exchange.bytes[exchange.offset++]);
        --budget;
        if (c == '\n') {
            // Like Tasmota, accept a bare LF from minimal servers.
            text = {exchange.line.data(),
                end != 0U && exchange.line[end - 1U] == '\r' ? end - 1U : end};
            return true;
        }
        exchange.line[end++] = c;
    }
    return false;
}

int Client::response() {
    auto& exchange = *exchange_;
    std::size_t budget = kHeaderBudget;
    for (unsigned info = 0; info <= kInformationalLimit; ++info) {
        std::string_view text;
        unsigned code = 0;
        if (!line(text, budget) || text.size() < 12U ||
            (text.substr(0, 9) != "HTTP/1.1 " && text.substr(0, 9) != "HTTP/1.0 ") ||
            !number(text.substr(9U, 3U), 10U, 599U, code) || code < 100U ||
            (text.size() > 12U && (text[12U] != ' ' || !field_value(text.substr(13U)))))
            return expired() ? kTimeout : kFramingError;
        if (code == 101U)
            return kFramingError;
        const bool http11 = text[7U] == '1';
        bool chunked = false;
        int length = -1;
        do {
            if (!line(text, budget))
                return expired() ? kTimeout : kFramingError;
            if (text.empty())
                break;
            std::string_view name, value;
            if (!split_field(text, name, value))
                return kFramingError;
            if (ascii_iequals(name, "Content-Length")) {
                unsigned parsed{};
                if (!number(value, 10U, INT_MAX, parsed) ||
                    (length != -1 && static_cast<unsigned>(length) != parsed))
                    return kFramingError;
                length = static_cast<int>(parsed);
            } else if (ascii_iequals(name, "Transfer-Encoding")) {
                if (chunked || !http11 || !ascii_iequals(value, "chunked"))
                    return kFramingError;
                chunked = true;
            }
            if (code >= 200U) {
                if (follow_redirects && code >= 300U && code < 400U &&
                    ascii_iequals(name, "Location") && !exchange.location.set(value))
                    return kNoMemory;
                for (std::size_t i = 0; i < response_header_count_; ++i) {
                    if (ascii_iequals(name, response_headers_[i].name.view()) &&
                        !response_headers_[i].value.set(value))
                        return kNoMemory;
                }
            }
        } while (true);
        if ((chunked && length >= 0) || (code < 200U && (chunked || length >= 0)))
            return kFramingError;
        if (code < 200U)
            continue;
        if (code == 204U || code == 304U) {
            response_size_ = 0;
            if (code == 204U && (chunked || length > 0))
                return kFramingError;
        } else if (chunked) {
            exchange.mode = BodyMode::chunked;
        } else if (length >= 0) {
            exchange.mode = BodyMode::fixed;
            exchange.remaining = static_cast<unsigned>(length);
            response_size_ = length;
        } else {
            exchange.mode = BodyMode::until_closed;
        }
        return static_cast<int>(code);
    }
    return kFramingError;
}

int Client::fail(const int code) {
    body_state_ = code;
    close_transport();
    return code;
}

int Client::request(const std::string_view method, const void* input, const std::size_t size) {
    poll();
    if (!url_ || size > INT_MAX)
        return kConnectError;
    // All clients share one connection: a new request releases another client's unread response.
    if (active && active != this)
        (void)active->fail(kReadError);
    close();
    std::string_view verb = method;
    std::string_view payload{size ? static_cast<const char*>(input) : "", size};
    std::unique_ptr<Url> redirected{};
    const Url* target = url_.get();
    bool original_origin = true;
    for (unsigned redirects = 0;; ++redirects) {
        exchange_.reset(new (std::nothrow) Exchange);
        if (!exchange_)
            return kNoMemory;
        const auto opened = open(*target);
        if (opened != 0)
            return fail(opened);
        if (!send_request(*target, verb, payload, original_origin, verb == method))
            return fail(expired() ? kTimeout : kSendError);
        const auto status = response();
        if (status < 0) {
            close();
            return status;
        }
        body_state_ = 0;
        const auto location = exchange_->location.view();
        const bool to_get = status == 302 || status == 303;
        const bool preserve = (status == 301 || status == 307 || status == 308) && verb == "GET";
        if (!follow_redirects || location.empty() || (!to_get && !preserve) ||
            redirects >= kRedirectLimit) {
            if (exchange_->mode == BodyMode::none || response_size_ == 0)
                close_transport();
            return status;
        }
        std::unique_ptr<Url> next{new (std::nothrow) Url};
        if (!next)
            return fail(kNoMemory);
        if (!next->parse(location, target) || (target->secure && !next->secure))
            return status;
        original_origin = original_origin && target->same_origin(*next);
        redirected = std::move(next);
        target = redirected.get();
        if (to_get) {
            verb = "GET";
            payload = {};
        }
        close();
    }
}

int Client::next_body(std::string_view& bytes) {
    bytes = {};
    if (!exchange_)
        return 0;
    auto& exchange = *exchange_;
    unsigned available = exchange.remaining;
    switch (exchange.mode) {
    case BodyMode::none:
        return 0;
    case BodyMode::fixed:
        if (!available)
            return 0;
        break;
    case BodyMode::until_closed:
        available = INT_MAX;
        break;
    case BodyMode::chunked:
        if (!available) {
            std::size_t budget = kLineCapacity;
            std::string_view text;
            if (exchange.chunk_delimiter && (!line(text, budget) || !text.empty()))
                return expired() ? kTimeout : kFramingError;
            if (!line(text, budget))
                return expired() ? kTimeout : kFramingError;
            const auto semicolon = text.find(';');
            if (!number(text.substr(0, semicolon), 16U, INT_MAX, available) || !field_value(text))
                return kFramingError;
            if (!available) {
                budget = kHeaderBudget;
                while (line(text, budget)) {
                    if (text.empty())
                        return 0;
                    std::string_view name, value;
                    if (!split_field(text, name, value) || ascii_iequals(name, "Content-Length") ||
                        ascii_iequals(name, "Transfer-Encoding"))
                        return kFramingError;
                }
                return expired() ? kTimeout : kFramingError;
            }
            exchange.remaining = available;
            exchange.chunk_delimiter = true;
        }
        break;
    }
    if (!fill())
        return exchange.eof && exchange.mode == BodyMode::until_closed ? 0
               : expired()                                             ? kTimeout
                                                                       : kReadError;
    const auto amount = std::min<std::size_t>(exchange.end - exchange.offset, available);
    bytes = {reinterpret_cast<const char*>(exchange.bytes.data() + exchange.offset), amount};
    exchange.offset += amount;
    if (exchange.mode == BodyMode::fixed || exchange.mode == BodyMode::chunked)
        exchange.remaining -= static_cast<unsigned>(amount);
    return static_cast<int>(amount);
}

int Client::read_memory(
    const std::size_t limit, const BodyStorage storage, void* const context) {
    body_.reset();
    if (body_state_ < 0)
        return body_state_;
    body_state_ = kReadError;
    last_progress_ = platform::monotonic_milliseconds();
    if (response_size_ > static_cast<int>(limit))
        return fail(kTooLarge);
    // A declared length is read straight into the caller's object. Otherwise the body grows
    // here and is copied once when its size is known.
    const bool direct = response_size_ >= 0;
    std::size_t size = 0U;
    std::size_t capacity = direct ? static_cast<std::size_t>(response_size_) : 0U;
    std::uint8_t* output = direct ? storage(context, capacity) : nullptr;
    if (direct && capacity && !output)
        return fail(kNoMemory);
    for (;;) {
        std::string_view bytes;
        const auto read = next_body(bytes);
        if (read < 0) {
            body_.reset();
            close_transport();
            return read;
        }
        if (read == 0) {
            close_transport();
            if (!direct) {
                auto* const target = storage(context, size);
                if (size && !target) {
                    body_.reset();
                    return kNoMemory;
                }
                if (size)
                    std::memcpy(target, body_.get(), size);
                body_.reset();
            }
            return static_cast<int>(size);
        }
        if (bytes.size() > limit - size || bytes.size() > (direct ? capacity - size : limit)) {
            body_.reset();
            return fail(kTooLarge);
        }
        if (!direct && bytes.size() > capacity - size) {
            capacity =
                std::min(limit, std::max(capacity ? 2U * capacity : 1024U, size + bytes.size()));
            std::unique_ptr<std::uint8_t[]> next{new (std::nothrow) std::uint8_t[capacity]};
            if (!next) {
                body_.reset();
                return fail(kNoMemory);
            }
            if (size)
                std::memcpy(next.get(), body_.get(), size);
            body_ = std::move(next);
            output = body_.get();
        }
        std::memcpy(output + size, bytes.data(), bytes.size());
        size += bytes.size();
    }
}

int Client::write_file(std::string_view path) {
    using filesystem::MutationResult;
    if (body_state_ < 0)
        return body_state_;
    if (!path.empty() && path.front() != '/') {
        if (path.size() >= 191U)
            return kFileError;
        char absolute[192];
        absolute[0] = '/';
        std::memcpy(absolute + 1U, path.data(), path.size());
        return write_file({absolute, path.size() + 1U});
    }
    if (!valid_path(path))
        return kFileError;
    if (filesystem::volume(path) != filesystem::Volume::flash)
        return kFileError;
    constexpr char directory[] = "/.newmota";
    constexpr char staging[] = "/.newmota/webclient.part";
    filesystem::FileWriter writer{};
    if (filesystem::ensure_directory(directory) != MutationResult::succeeded ||
        filesystem::open_writer(staging, writer) != MutationResult::succeeded)
        return kFileError;
    body_state_ = kReadError;
    last_progress_ = platform::monotonic_milliseconds();
    int total = 0;
    int result = 0;
    for (;;) {
        std::string_view bytes;
        result = next_body(bytes);
        if (result <= 0)
            break;
        if (result > INT_MAX - total ||
            filesystem::write(writer, bytes.data(), bytes.size()) != MutationResult::succeeded) {
            result = kFileError;
            break;
        }
        total += result;
    }
    close_transport();
    const bool closed = filesystem::close(writer);
    if (result == 0 && closed && filesystem::rename(staging, path) == MutationResult::succeeded)
        return total;
    (void)filesystem::remove_if_exists(staging);
    return result < 0 ? result : kFileError;
}

} // namespace newmota::webclient
