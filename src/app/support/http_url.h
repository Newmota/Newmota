/*
  http_url.h - http and https URLs with RFC 3986 reference resolution

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file http_url.h
 * @brief Validated request URL shared by the Berry webclient and the audio network source.
 */
#pragma once

#include "support/text.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace newmota::support {

/** @brief Validated IPv4/DNS authority and origin-form request target. */
struct HttpUrl {
    static constexpr std::size_t kHostCapacity = 128U;
    /** Fits the signed URLs of about 930 bytes that GitHub release downloads redirect to. */
    static constexpr std::size_t kTargetCapacity = 1024U;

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
    [[nodiscard]] bool parse(std::string_view reference, const HttpUrl* base = nullptr,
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
            (!decimal_port(authority.substr(colon + 1U), port_value) || port_value == 0U))
            return false;
        std::memcpy(host.data(), name.data(), name.size());
        host[name.size()] = '\0';
        port = static_cast<std::uint16_t>(port_value);
        const auto suffix =
            target_start == reference.npos ? std::string_view{} : reference.substr(target_start);
        return set_target(suffix.empty() || suffix.front() == '?' ? "/" : "", suffix);
    }

    [[nodiscard]] bool same_origin(const HttpUrl& other) const {
        return secure == other.secure && port == other.port &&
               ascii_iequals(host.data(), other.host.data());
    }

  private:
    [[nodiscard]] static bool alphanumeric(const char c) {
        const char lower = ascii_lower(c);
        return (c >= '0' && c <= '9') || (lower >= 'a' && lower <= 'z');
    }

    /** @brief Parses a whole decimal port in 0..65535 without a sign. */
    [[nodiscard]] static bool decimal_port(const std::string_view text, unsigned& value) {
        if (text.empty())
            return false;
        value = 0U;
        for (const char c : text) {
            if (c < '0' || c > '9' || value > (0xffffU - static_cast<unsigned>(c - '0')) / 10U)
                return false;
            value = value * 10U + static_cast<unsigned>(c - '0');
        }
        return true;
    }

    [[nodiscard]] static bool url_characters(const std::string_view text) {
        for (const auto c : text) {
            const auto byte = static_cast<unsigned char>(c);
            if (byte <= 0x20U || byte >= 0x7fU || c == '\\' || c == '"' || c == '<' || c == '>')
                return false;
        }
        return true;
    }
};

} // namespace newmota::support
