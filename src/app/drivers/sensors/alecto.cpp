/*
  alecto.cpp - Alecto V2 weather reports on the sensor service

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file alecto.cpp
 * @brief Alecto V2 weather reports on the sensor service.
 */

#include "drivers/sensors/alecto.h"
#include "drivers/sensors/alecto_protocol.h"
#include "core/hardware/hardware.h"
#include "drivers/gpio/edge_capture_service.h"
#include "drivers/sensors/sensor_service.h"
#include "newmota/log.h"
#include "services/time/time_service.h"
#include <algorithm>
#include <cstdio>

namespace newmota::alecto {
namespace {
constexpr char kName[] = "AlectoV2";
constexpr const char* directions[]{"N", "NNE", "NE", "ENE", "E", "ESE", "SE", "SSE", "S", "SSW",
    "SW", "WSW", "W", "WNW", "NW", "NNW"};
edges::RawInput rx;
std::uint16_t consumed{};
Report last{};
Rain rain{};
std::uint32_t received_ms{}, received_local{};
bool seen{}, stale{};
const TimeService* time_source{};

void reset() {
    rx.close();
    consumed = 0;
    seen = stale = false;
    rain = {};
}

void initialize(std::uint32_t, const Hardware* hardware) {
    const auto* pin = hardware ? hardware->find_function(PinRole::rf_sensor, 1) : nullptr;
    if (!pin)
        return;
    const auto result = rx.open(pin->pin, 256);
    if (result != edges::Result::success)
        AddLog(LogLevel::error, "AlectoV2: RX %s",
            result == edges::Result::unsupported ? "unsupported" : "busy or failed");
}

void poll(std::uint32_t now) {
    if (!seen)
        return;
    if (now - received_ms >= 1800000)
        stale = true;
    const auto time = time_source->snapshot(now);
    if (time.valid)
        rain.update_day(time.local_seconds / 86400U);
}

/** @brief Use the same projected fields for unsolicited events and regular telemetry. */
bool readings(SensorReadingVisitor visit, void* context) {
    if (!seen)
        return true;
    using Q = SensorQuantity;
    char text[32]{};
    if (stale) {
        if (!received_local)
            return true;
        const auto t = TimeService::civil_time(received_local);
        std::snprintf(text, sizeof(text), "\"%04u-%02u-%02uT%02u:%02u:%02u\"", unsigned(t.year),
            unsigned(t.month), unsigned(t.day), unsigned(t.hour), unsigned(t.minute),
            unsigned(t.second));
        SensorReading timestamp{kName, "RfReceived", Q::other, 0};
        timestamp.object = text;
        timestamp.no_history = true;
        return visit(context, timestamp);
    }
    if (last.compass)
        std::snprintf(text, sizeof(text), "\"Direction\":\"%s\"", directions[last.direction]);
    // Match Tasmota's effective 1.22 km/h per wind count.
    SensorReading values[]{
        {kName, "Temperature", Q::temperature, last.temperature},
        {kName, "Humidity", Q::humidity, static_cast<std::int32_t>(last.humidity * 1000)},
        {kName, "DewPoint", Q::dew_point, 0},
        {kName, "Rain", Q::other, static_cast<std::int32_t>(rain.tips * 300), false, nullptr, false,
            "mm", 2},
        {kName, "Wind", Q::other, static_cast<std::int32_t>(last.wind * 1220), false, nullptr,
            false, "km/h", 2},
        {kName, "Gust", Q::other, static_cast<std::int32_t>(last.gust * 1220), false,
            last.compass ? text : nullptr, false, "km/h", 2},
    };
    if (!visit)
        return sensor_service().publish_event(kName, values, std::size(values), text);
    for (const auto& value : values)
        if (!visit(context, value))
            return false;
    return true;
}
} // namespace

void receive(std::uint32_t now, const TimeService& clock) {
    if (!rx)
        return;
    const auto view = rx.read(consumed);
    consumed = 0;
    if (!view.count)
        return;
    const bool idle = edges::idle_low(view, 10000);
    unsigned start = view.first_high ? 0 : 1;
    for (unsigned i = start; i <= view.count; ++i) {
        if (i == view.count ? !idle : is_pulse(view, i))
            continue;
        // A frame ends with a high. The low before an invalid high already belongs to the noise.
        const unsigned end = view.high(i) && i > start ? i - 1 : i;
        const unsigned begin = std::max(start + kMaxFrame, end) - kMaxFrame;
        Report next{};
        const bool valid = decode(view, begin, end, next);
        start = view.high(i) ? i + 2 : i + 1;
        if (!valid)
            continue;
        const bool same = seen && last.station == next.station && last.compass == next.compass;
        if (same && !stale && now - received_ms < 2000)
            continue;
        time_source = &clock;
        const auto time = clock.snapshot(now);
        received_local = time.valid ? time.local_seconds : 0;
        if (time.valid)
            rain.update_day(time.local_seconds / 86400U);
        rain.add(last, next, same);
        last = next;
        received_ms = now;
        seen = true;
        stale = false;
        (void)readings(nullptr, nullptr);
    }
    // Keep the frame that is still arriving and release everything before it.
    while (start + kMaxFrame + 1 < view.count)
        start += 2;
    consumed = static_cast<std::uint16_t>(std::min<unsigned>(start, view.count));
}
} // namespace newmota::alecto

namespace newmota {
extern const SensorDriverHooks alecto_driver{
    alecto::reset, alecto::initialize, alecto::poll, alecto::readings};
} // namespace newmota
