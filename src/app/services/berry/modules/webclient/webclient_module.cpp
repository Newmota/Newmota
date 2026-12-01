/*
  webclient_module.cpp - global Berry webclient class for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file webclient_module.cpp
 * @brief Binds the synchronous Tasmota-shaped HTTP API to Berry.
 */
#include "services/berry/modules/webclient/webclient_module.h"

#include "newmota_features.h"
#include "services/berry/modules/webclient/http_client.h"

extern "C" {
#include "be_object.h"
#include "be_string.h"
#include "be_vm.h"
#include "berry.h"
}

#include <algorithm>
#include <new>
#include <string_view>

namespace newmota {
namespace {

using webclient::Client;
using webclient::ConfigResult;

int destroy(bvm* vm) {
    delete static_cast<Client*>(be_tocomptr(vm, 1));
    be_return_nil(vm);
}

Client* find_client(bvm* vm) {
    be_getmember(vm, 1, ".p");
    const auto* object =
        be_iscomobj(vm, -1) ? static_cast<bcommomobj*>(var_toobj(be_indexof(vm, -1))) : nullptr;
    be_pop(vm, 1);
    return object && object->destroy == destroy ? static_cast<Client*>(object->data) : nullptr;
}

Client* client(bvm* vm) {
    auto* value = find_client(vm);
    if (!value)
        be_raise(vm, "value_error", "webclient is not initialized");
    return value;
}

std::string_view string(bvm* vm, int index) {
    if (index > be_top(vm) || !be_isstring(vm, index))
        be_raise(vm, "type_error", "expected a string");
    return {be_tostring(vm, index), static_cast<std::size_t>(be_strlen(vm, index))};
}

void config(bvm* vm, ConfigResult result, const char* message) {
    if (result == ConfigResult::invalid)
        be_raise(vm, "value_error", message);
    if (result == ConfigResult::no_memory)
        be_raise(vm, "memory_error", "webclient allocation failed");
}

int self(bvm* vm) {
    be_pushvalue(vm, 1);
    be_return(vm);
}

int init(bvm* vm) {
    be_newcomobj(vm, nullptr, destroy);
    auto* value = new (std::nothrow) Client;
    if (!value)
        be_raise(vm, "memory_error", "webclient allocation failed");
    static_cast<bcommomobj*>(var_toobj(be_indexof(vm, -1)))->data = value;
    be_setmember(vm, 1, ".p");
    be_return_nil(vm);
}

int close(bvm* vm) {
    client(vm)->close();
    be_return_nil(vm);
}

/** @brief Never raises: the collector also finalizes an instance whose init failed. */
int deinit(bvm* vm) {
    if (auto* value = find_client(vm))
        value->close();
    be_return_nil(vm);
}

int begin(bvm* vm) {
    const auto url = string(vm, 2);
    config(vm, client(vm)->begin(url), "unsupported or invalid HTTP URL");
    return self(vm);
}

std::uint32_t timeout(bvm* vm, int index) {
    if (!be_isint(vm, index))
        be_raise(vm, "type_error", "expected a timeout in milliseconds");
    const auto value = be_toint(vm, index);
    if (value < 1 || value > static_cast<bint>(webclient::kMaxTimeout))
        be_raise(vm, "value_error", "timeout must be 1..60000 ms");
    return static_cast<std::uint32_t>(value);
}

int set_timeouts(bvm* vm) {
    auto* value = client(vm);
    const auto count = be_top(vm);
    const auto io_timeout = count >= 2 ? timeout(vm, 2) : value->io_timeout;
    const auto connect_timeout = count >= 3 ? timeout(vm, 3) : value->connect_timeout;
    value->io_timeout = io_timeout;
    value->connect_timeout = connect_timeout;
    return self(vm);
}

int set_useragent(bvm* vm) {
    const auto agent = string(vm, 2);
    config(vm, client(vm)->user_agent(agent), "invalid or oversized User-Agent");
    return self(vm);
}

int set_follow_redirects(bvm* vm) {
    if (be_top(vm) < 2 || !be_isbool(vm, 2))
        be_raise(vm, "type_error", "expected a boolean");
    client(vm)->follow_redirects = be_tobool(vm, 2);
    return self(vm);
}

int set_auth(bvm* vm) {
    const auto username = string(vm, 2);
    auto* value = client(vm);
    const auto result =
        be_top(vm) >= 3 ? value->auth(username, string(vm, 3)) : value->auth(username);
    config(vm, result, "invalid or oversized HTTP credentials");
    return self(vm);
}

int add_header(bvm* vm) {
    const auto name = string(vm, 2);
    const auto value = string(vm, 3);
    const bool first = be_top(vm) >= 4 && be_tobool(vm, 4);
    const bool replace = be_top(vm) < 5 || be_tobool(vm, 5);
    config(vm, client(vm)->add_header(name, value, first, replace),
        "invalid, reserved, or oversized HTTP header");
    be_return_nil(vm);
}

int collect_headers(bvm* vm) {
    const auto count = static_cast<std::size_t>(be_top(vm) - 1);
    if (count > webclient::kHeaderCount)
        be_raise(vm, "value_error", "too many response headers");
    std::array<std::string_view, webclient::kHeaderCount> names{};
    for (std::size_t i = 0; i < count; ++i)
        names[i] = string(vm, static_cast<int>(i + 2U));
    config(vm, client(vm)->collect_headers(names.data(), count), "invalid response header name");
    return self(vm);
}

int get_header(bvm* vm) {
    const auto name = string(vm, 2);
    const auto value = client(vm)->header(name);
    be_pushnstring(vm, value.empty() ? "" : value.data(), value.size());
    be_return(vm);
}

int connected(bvm* vm) {
    be_pushbool(vm, client(vm)->connected());
    be_return(vm);
}

int get_size(bvm* vm) {
    be_pushint(vm, client(vm)->size());
    be_return(vm);
}

#if USE_BERRY_WEBCLIENT_TLS
int tls_pin_certificate(bvm* vm) {
    const auto hex = string(vm, 2);
    config(vm, client(vm)->pin_certificate(hex), "expected a SHA-256 certificate fingerprint");
    return self(vm);
}
#endif

int request(bvm* vm, const std::string_view method) {
    std::size_t size = 0U;
    const void* input = nullptr;
    if (method != "GET") {
        if (be_top(vm) >= 2 && be_isbytes(vm, 2)) {
            input = be_tobytes(vm, 2, &size);
        } else {
            const auto body = string(vm, 2);
            input = body.data();
            size = body.size();
        }
    }
    const auto result = client(vm)->request(method, input, size);
    be_pushint(vm, result);
    be_return(vm);
}

int get(bvm* vm) {
    return request(vm, "GET");
}

int post(bvm* vm) {
    return request(vm, "POST");
}

int put(bvm* vm) {
    return request(vm, "PUT");
}

int patch(bvm* vm) {
    return request(vm, "PATCH");
}

int remove(bvm* vm) {
    return request(vm, "DELETE");
}

/** @brief Receives a response body directly in the Berry object returned to the script. */
struct BodyTarget {
    bvm* vm;
    bool as_bytes;
    bool short_text{};
    char text[SHORT_STR_MAX_LEN];
};

std::uint8_t* body_storage(void* const context, const std::size_t size) {
    auto& target = *static_cast<BodyTarget*>(context);
    if (target.as_bytes)
        return static_cast<std::uint8_t*>(be_pushbytes(target.vm, nullptr, size));
    // Short strings are interned by content, so they are created from a finished native copy.
    if (size <= sizeof(target.text)) {
        target.short_text = true;
        return reinterpret_cast<std::uint8_t*>(target.text);
    }
    return static_cast<std::uint8_t*>(be_pushbuffer(target.vm, size));
}

int read_memory(bvm* vm, const bool as_bytes) {
    auto* value = client(vm);
    const auto limit =
        as_bytes ? std::min(webclient::kMaxMemoryBody, static_cast<std::size_t>(vm->bytesmaxsize))
                 : webclient::kMaxMemoryBody;
    BodyTarget target{vm, as_bytes, false, {}};
    const auto size = value->read_memory(limit, body_storage, &target);
    if (size < 0)
        be_raise(vm, "value_error", be_pushfstring(vm, "unable to read response body (%d)", size));
    if (target.short_text)
        be_pushnstring(vm, target.text, static_cast<std::size_t>(size));
    be_return(vm);
}

int get_string(bvm* vm) {
    return read_memory(vm, false);
}

int get_bytes(bvm* vm) {
    return read_memory(vm, true);
}

int write_file(bvm* vm) {
    const auto path = string(vm, 2);
    const auto result = client(vm)->write_file(path);
    be_pushint(vm, result);
    be_return(vm);
}

bool unescaped(const unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '=';
}

int url_encode(bvm* vm) {
    constexpr char hex[] = "0123456789ABCDEF";
    const auto text = string(vm, 1);
    std::size_t size = 0U;
    for (const auto c : text) {
        size += unescaped(static_cast<unsigned char>(c)) ? 1U : 3U;
        if (size > webclient::kMaxMemoryBody)
            be_raise(vm, "value_error", "encoded URL is too large");
    }
    char small[SHORT_STR_MAX_LEN];
    auto* const result =
        size <= sizeof(small) ? small : static_cast<char*>(be_pushbuffer(vm, size));
    auto* out = result;
    for (const auto c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (unescaped(byte)) {
            *out++ = c;
        } else {
            *out++ = '%';
            *out++ = hex[byte >> 4U];
            *out++ = hex[byte & 15U];
        }
    }
    if (result == small)
        be_pushnstring(vm, result, size);
    be_return(vm);
}

const bnfuncinfo methods[] = {{".p", nullptr}, {"init", init}, {"deinit", deinit}, {"begin", begin},
    {"close", close}, {"connected", connected}, {"set_timeouts", set_timeouts},
    {"set_useragent", set_useragent}, {"set_follow_redirects", set_follow_redirects},
    {"set_auth", set_auth}, {"addheader", add_header}, {"add_header", add_header},
    {"collect_headers", collect_headers}, {"get_header", get_header}, {"GET", get}, {"POST", post},
    {"PUT", put}, {"PATCH", patch}, {"DELETE", remove}, {"get_size", get_size},
    {"get_string", get_string}, {"get_bytes", get_bytes}, {"write_file", write_file},
#if USE_BERRY_WEBCLIENT_TLS
    {"tls_pin_certificate", tls_pin_certificate},
#endif
    {"url_encode", url_encode}, {nullptr, nullptr}};

} // namespace

void install_webclient_module(bvm* vm) {
    be_pushclass(vm, "webclient", methods);
    be_pushntvfunction(vm, url_encode);
    var_markstatic(be_indexof(vm, -1));
    be_setmember(vm, -2, "url_encode");
    be_pop(vm, 1);
    be_setglobal(vm, "webclient");
    be_pop(vm, 1);
}

void poll_webclient_module() {
    Client::poll();
}

} // namespace newmota
