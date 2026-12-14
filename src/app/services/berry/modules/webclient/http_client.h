/*
  http_client.h - bounded outbound HTTP client for Berry webclient

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file http_client.h
 * @brief Owns one script's request settings and pending HTTP response.
 */
#pragma once

#include "support/http_url.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace newmota::webclient {

constexpr std::size_t kHeaderCount = 8U;
constexpr std::size_t kMaxMemoryBody = 32766U;
constexpr std::uint32_t kMaxTimeout = 60'000U;

/** @brief Copies settings and response metadata into bounded, demand-allocated storage. */
class Text final {
  public:
    [[nodiscard]] bool set(std::string_view value);
    [[nodiscard]] std::string_view view() const;

  private:
    std::unique_ptr<char[]> value_{};
};

enum class ConfigResult { ok, invalid, no_memory };

class Client final {
  public:
    Client();
    ~Client();
    [[nodiscard]] ConfigResult begin(std::string_view url);
    void close();
    [[nodiscard]] bool connected() const;
    [[nodiscard]] ConfigResult user_agent(std::string_view value);
    [[nodiscard]] ConfigResult auth(std::string_view token);
    [[nodiscard]] ConfigResult auth(std::string_view username, std::string_view password);
    [[nodiscard]] ConfigResult add_header(
        std::string_view name, std::string_view value, bool first, bool replace);
    [[nodiscard]] ConfigResult collect_headers(const std::string_view* names, std::size_t count);
    [[nodiscard]] std::string_view header(std::string_view name) const;
    [[nodiscard]] ConfigResult pin_certificate(std::string_view hex);

    /** @brief Sends one request and returns its HTTP status or a negative transport error. */
    [[nodiscard]] int request(std::string_view method, const void* input, std::size_t size);

    /** @brief Returns a declared response length, or -1 for an unknown length. */
    [[nodiscard]] int size() const { return response_size_; }

    /** @brief Returns writable storage for @p size body bytes, or nullptr when it cannot. */
    using BodyStorage = std::uint8_t* (*)(void* context, std::size_t size);

    /** @brief Consumes the response into storage requested once from @p storage.
     *
     * A declared length is requested before reading; an undeclared one after the body ends.
     */
    [[nodiscard]] int read_memory(std::size_t limit, BodyStorage storage, void* context);

    /** @brief Commits a file only after the response and all filesystem writes succeed. */
    [[nodiscard]] int write_file(std::string_view path);
    /** @brief Tracks the shared TCP slot until cancelled transport work has finished. */
    static void poll();
    std::uint32_t io_timeout{2000U};
    std::uint32_t connect_timeout{2000U};
    bool follow_redirects{};

  private:
    using Url = support::HttpUrl;
    struct Exchange;

    struct Header {
        Text name;
        Text value;
    };

    void close_transport();
    [[nodiscard]] int open(const Url& url);
    [[nodiscard]] bool expired() const;
    [[nodiscard]] bool send(std::string_view text);
    [[nodiscard]] bool fill();
    [[nodiscard]] bool line(std::string_view& text, std::size_t& budget);
    [[nodiscard]] bool send_request(const Url& url, std::string_view method, std::string_view input,
        bool original_origin, bool original_method);
    [[nodiscard]] int response();
    [[nodiscard]] int next_body(std::string_view& bytes);
    [[nodiscard]] int fail(int code);

    std::unique_ptr<Url> url_{};
    std::unique_ptr<Exchange> exchange_{};
    std::unique_ptr<std::uint8_t[]> body_{};
    std::unique_ptr<std::array<std::uint8_t, 32U>> certificate_{};
    std::array<Header, kHeaderCount> request_headers_{};
    std::array<Header, kHeaderCount> response_headers_{};
    Text agent_{};
    Text authorization_{};
    std::size_t request_header_count_{};
    std::size_t response_header_count_{};
    std::uint32_t last_progress_{};
    int response_size_{-1};
    int body_state_{-5};
};

} // namespace newmota::webclient
