/*
  matter_node.cpp - clock and certificate access for the root node of a Matter camera

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "services/matter/berry/matter_node.h"

#include "newmota/platform/platform.h"
#include "services/matter/matter_x509.h"
#include "services/time/time_service.h"

extern "C" {
#include "berry.h"
}

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string_view>

namespace newmota {
namespace {

constexpr std::uint32_t kMatterEpoch = 946'684'800U; // 2000-01-01 in Unix seconds
constexpr std::uint64_t kMicroseconds = 1'000'000U;

TimeService* time_service{};
char* controller_server{}; // The text the time service refers to; on the heap only while set.

void push_epoch(bvm* const vm, std::uint64_t value) {
    std::uint8_t bytes[8];
    for (auto& byte : bytes) {
        byte = static_cast<std::uint8_t>(value);
        value >>= 8U;
    }
    be_pushbytes(vm, bytes, sizeof(bytes));
}

[[nodiscard]] std::uint64_t epoch_argument(bvm* const vm, const int index) {
    std::size_t size = 0;
    const auto* const bytes = static_cast<const std::uint8_t*>(be_tobytes(vm, index, &size));
    std::uint64_t value = 0;
    for (std::size_t position = 0; bytes != nullptr && position < size && position < 8U; ++position)
        value |= static_cast<std::uint64_t>(bytes[position]) << (position * 8U);
    return value;
}

/** @brief Appends the value on top of the stack to the list below it. */
void append(bvm* const vm) {
    be_data_push(vm, -2);
    be_pop(vm, 1);
}

[[nodiscard]] int source_number(const TimeSource source) {
    switch (source) {
    case TimeSource::none:
        return 0;
    case TimeSource::manual:
        return 1;
    case TimeSource::ntp:
        return 2;
    case TimeSource::rtc:
        return 3;
    case TimeSource::gps:
        return 4;
    case TimeSource::controller:
        return 5;
    }
    return 0;
}

} // namespace

void matter_node_bind_time(TimeService* const time) {
    time_service = time;
}

int matter_time(bvm* const vm) {
    const auto now = platform::monotonic_milliseconds();
    const auto snapshot = time_service->snapshot(now);
    be_newobject(vm, "list");
    if (snapshot.valid)
        push_epoch(vm, (snapshot.utc_seconds - kMatterEpoch) * kMicroseconds +
                           time_service->millisecond(now) * 1000U);
    else
        be_pushnil(vm);
    append(vm);
    be_pushint(vm, snapshot.valid ? source_number(snapshot.source) : 0);
    append(vm);
    be_pop(vm, 1);
    be_return(vm);
}

int matter_time_set(bvm* const vm) {
    const std::uint64_t value = epoch_argument(vm, 1);
    const std::uint64_t seconds = value / kMicroseconds + kMatterEpoch;
    be_pushbool(vm, seconds <= UINT32_MAX &&
                        time_service->accept_controller_seconds(static_cast<std::uint32_t>(seconds),
                            static_cast<std::uint16_t>(value / 1000U % 1000U),
                            platform::monotonic_milliseconds()));
    be_return(vm);
}

int matter_time_shift(bvm* const vm) {
    push_epoch(vm, epoch_argument(vm, 1) +
                       static_cast<std::uint64_t>(static_cast<std::int64_t>(be_toint(vm, 2)) *
                                                  static_cast<std::int64_t>(kMicroseconds)));
    be_return(vm);
}

int matter_zone(bvm* const vm) {
    const auto snapshot = time_service->snapshot(platform::monotonic_milliseconds());
    const int standard = time_service->standard_offset_minutes();
    be_newobject(vm, "list");
    be_pushbool(vm, time_service->offset_held());
    append(vm);
    for (const int minutes : {standard, snapshot.valid ? int(snapshot.offset_minutes) : standard}) {
        be_pushint(vm, minutes * 60);
        append(vm);
    }
    be_pop(vm, 1);
    be_return(vm);
}

int matter_zone_hold(bvm* const vm) {
    const bool known = !be_isnil(vm, 1);
    time_service->hold_offset(known, known ? be_toint(vm, 1) : 0, be_tobool(vm, 2));
    be_return_nil(vm);
}

int matter_zone_release(bvm* const vm) {
    time_service->release_offset();
    be_return_nil(vm);
}

int matter_ntp_server(bvm* const vm) {
    char* copy = nullptr;
    if (!be_isnil(vm, 1)) {
        const char* const text = be_tostring(vm, 1);
        if (!matter::valid_server_name(text)) {
            be_pushbool(vm, false);
            be_return(vm);
        }
        const std::size_t size = std::strlen(text) + 1U;
        copy = static_cast<char*>(std::malloc(size));
        if (copy == nullptr)
            be_raise(vm, "memory_error", "NTP server name");
        std::memcpy(copy, text, size);
    }
    time_service->set_controller_server(
        copy != nullptr ? std::string_view{copy} : std::string_view{});
    std::free(controller_server);
    controller_server = copy;
    be_pushbool(vm, true);
    be_return(vm);
}

int matter_x509_key(bvm* const vm) {
    std::size_t size = 0;
    const auto* const der = static_cast<const std::uint8_t*>(be_tobytes(vm, 1, &size));
    const auto snapshot = time_service->snapshot(platform::monotonic_milliseconds());
    std::uint8_t point[matter::kP256PointSize];
    std::size_t point_size = 0;
    switch (matter::check_certificate(
        der, size, snapshot.valid ? snapshot.utc_seconds : 0U, point, point_size)) {
    case matter::CertificateCheck::valid:
        be_pushbytes(vm, point, point_size);
        be_return(vm);
    case matter::CertificateCheck::no_memory:
        be_raise(vm, "memory_error", "certificate check");
    case matter::CertificateCheck::invalid:
        break;
    }
    be_return_nil(vm);
}

} // namespace newmota
