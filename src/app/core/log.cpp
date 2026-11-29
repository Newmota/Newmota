/*
  log.cpp - bounded logging implementation for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "newmota/log.h"

#include "newmota_features.h"
#if USE_WEB_CONSOLE
#include "newmota/console_history.h"
#endif

#include "newmota/platform/platform.h"
#if USE_TASMOTA_STATE
#include "core/system/uptime.h"
#endif

#include <algorithm>
#include <array>
#include <initializer_list>
#include <cstdarg>
#include <cstdio>
#include <string_view>

namespace newmota {
namespace {

constexpr std::size_t kLogLineCapacity = 192;

#if USE_TIME
LogClock log_clock{};
#endif
MqttLogRoute mqtt_log_route{};

/**
 * @brief Tests whether a message passes one configured sink threshold.
 */
[[nodiscard]] constexpr bool IsEnabled(const LogLevel level, const std::uint8_t threshold) {
    return level != LogLevel::none && static_cast<std::uint8_t>(level) <= threshold;
}

/**
 * @brief Formats one bounded log line and forwards it to the enabled sinks.
 */
void WriteLog(const bool serial_enabled, [[maybe_unused]] const bool web_enabled,
    const char* const format, va_list arguments) {
    std::array<char, kLogLineCapacity> line{};
    std::size_t prefix = 0U;
#if USE_TASMOTA_STATE
    prefix = WriteLogTimestamp(line.data(), line.size());
#endif
    const int length =
        std::vsnprintf(line.data() + prefix, line.size() - prefix, format, arguments);

    if (length <= 0) {
        return;
    }

    const bool truncated = static_cast<std::size_t>(length) >= line.size() - prefix;
    if (truncated) {
        line[line.size() - 4] = '.';
        line[line.size() - 3] = '.';
        line[line.size() - 2] = '.';
    }
    const auto size = std::min(prefix + static_cast<std::size_t>(length), line.size() - 1);
    const std::string_view message{line.data(), size};
    if (serial_enabled) {
        platform::write_log(message);
    }
#if USE_WEB_CONSOLE
    if (web_enabled) {
        console_history::record_web_output(message);
    }
#endif
}

} // namespace

#if USE_TASMOTA_STATE
std::size_t WriteLogTimestamp(char* const output, const std::size_t capacity) {
    std::uint32_t seconds{};
    std::uint16_t millisecond{};
#if USE_TIME
    if (log_clock == nullptr || !log_clock(seconds, millisecond))
#endif
    {
        seconds = uptime_seconds();
        millisecond = static_cast<std::uint16_t>(platform::monotonic_milliseconds() % 1000U);
    }
    const int length = std::snprintf(output, capacity, "%02u:%02u:%02u.%03u ",
        static_cast<unsigned>(seconds / 3600U % 24U), static_cast<unsigned>(seconds / 60U % 60U),
        static_cast<unsigned>(seconds % 60U), static_cast<unsigned>(millisecond));
    return length > 0 ? static_cast<std::size_t>(length) : 0U;
}
#endif

#if USE_TIME
void SetLogClock(const LogClock clock) {
    log_clock = clock;
}
#endif

void SetMqttLogRoute(const MqttLogRoute route) {
    mqtt_log_route = route;
}

bool MqttLogged() {
    return mqtt_log_route != nullptr && mqtt_log_route();
}

void AddLog(const LogLevel level, const char* const format, ...) {
    const bool serial_enabled = IsEnabled(level, log_detail::serial_log_level);
#if USE_WEB_CONSOLE
    const bool web_enabled = IsEnabled(level, log_detail::web_log_level);
#else
    constexpr bool web_enabled = false;
#endif
    if (!serial_enabled && !web_enabled) {
        return;
    }
    va_list arguments;
    va_start(arguments, format);
    WriteLog(serial_enabled, web_enabled, format, arguments);
    va_end(arguments);
}

void AddLogParts(const LogLevel level, const std::initializer_list<std::string_view> parts) {
    const bool serial_enabled = IsEnabled(level, log_detail::serial_log_level);
#if USE_WEB_CONSOLE
    const bool web_enabled = IsEnabled(level, log_detail::web_log_level);
#else
    constexpr bool web_enabled = false;
#endif
    if (!serial_enabled && !web_enabled)
        return;
    std::array<char, kLogLineCapacity> line{};
    std::size_t size = 0U;
#if USE_TASMOTA_STATE
    size = WriteLogTimestamp(line.data(), line.size());
#endif
    const auto prefix = size;
    std::size_t total = size;
    for (const auto part : parts) {
        total += part.size();
        const auto room = line.size() - 1U - size;
        const auto count = std::min(room, part.size());
        std::copy(part.begin(), part.begin() + static_cast<std::ptrdiff_t>(count),
            line.begin() + static_cast<std::ptrdiff_t>(size));
        size += count;
    }
    const bool truncated = total >= line.size();
    if (serial_enabled) {
        if (truncated) {
            // Serial gets the whole line, as Tasmota's AddLogData; the web line stays bounded.
            (void)platform::write_console({line.data(), prefix});
            for (const auto part : parts)
                if (!part.empty())
                    (void)platform::write_console(part);
            (void)platform::write_console("\r\n");
        } else
            platform::write_log({line.data(), size});
    }
#if USE_WEB_CONSOLE
    if (web_enabled) {
        if (truncated) {
            line[line.size() - 4] = '.';
            line[line.size() - 3] = '.';
            line[line.size() - 2] = '.';
        }
        console_history::record_web_output({line.data(), size});
    }
#endif
}

void AddLogSerial(const LogLevel level, const char* const format, ...) {
    if (!IsEnabled(level, log_detail::serial_log_level)) {
        return;
    }
    va_list arguments;
    va_start(arguments, format);
    WriteLog(true, false, format, arguments);
    va_end(arguments);
}

} // namespace newmota
