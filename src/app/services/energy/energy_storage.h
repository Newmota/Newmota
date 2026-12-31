/*
  energy_storage.h - Energy record validation without native resources

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file energy_storage.h
 * @brief Energy record validation without native resources.
 */

#pragma once
#include "core/storage/record_file.h"
#include "services/energy/energy_types.h"

namespace newmota::energy::storage {
inline constexpr std::size_t kMaximumChannels = 32;

/** @brief Checks the whole payload of a configuration record before any field is used. */
bool valid_configuration(const std::uint8_t* payload, std::size_t size, void*);
/** @brief Checks the whole payload of a totals record before any field is used. */
bool valid_totals(const std::uint8_t* payload, std::size_t size, void*);

/** @brief The meter with its options, calibration, tariff schedule and limits. */
inline constexpr RecordSpec kConfigurationSpec{
    "/.newmota/energy.a", {'N', 'M', 'E', 'G'}, 1, RecordClass::board, 0, valid_configuration};
/**
 * @brief What was measured; it keeps its own number of channels.
 *
 * It names the reading_source() of its counter readings: without them the first poll takes the new
 * reading as it is, otherwise it adds the difference.
 */
inline constexpr RecordSpec kTotalsSpec{
    "/.newmota/energy-total.a", {'N', 'M', 'E', 'V'}, 1, RecordClass::values, 0, valid_totals};
/**
 * @brief Drops the counter readings of restored totals, which can be from another meter.
 * @return false when the record could not be read or written.
 */
[[nodiscard]] bool forget_readings();
/** @brief Bytes of one channel in the configuration record. */
inline constexpr std::size_t kChannelConfigurationSize = 40;

/** @brief The driver and its Modbus map: a counter reading only means something with both. */
std::uint16_t reading_source(const Configuration& config);
/** @brief Writes one little-endian field to a pre-sized output buffer. */
void put(std::uint8_t*& cursor, std::uint64_t value, std::size_t bytes);
/** @brief Reads one field after complete-record validation or a caller bounds check. */
std::uint64_t get(const std::uint8_t*& cursor, std::size_t bytes);
/** @brief Decodes a bounded physical identity, calibration and operating options. */
bool read_configuration(
    const std::uint8_t*& cursor, const std::uint8_t* end, Configuration& config);
/** @brief Decodes a bounded retained dated account. */
bool read_calendar(const std::uint8_t*& cursor, const std::uint8_t* end, CalendarData& calendar,
    std::uint8_t& flags);
/** @brief Encodes exact dated accounts independently of feature selection. */
void put_calendar(std::uint8_t*& cursor, const CalendarData* calendar, bool fault);
/** @brief Decodes a bounded tariff schedule. */
bool read_schedule(const std::uint8_t*& cursor, const std::uint8_t* end, TariffSchedule& schedule);
/** @brief Decodes exact directional tariff accounts. */
bool read_tariff(
    const std::uint8_t*& cursor, const std::uint8_t* end, TariffData& tariff, std::uint8_t& flags);
/** @brief Decodes exact source-compatible signed tariff accounts. */
bool read_tariff_usage(
    const std::uint8_t*& cursor, const std::uint8_t* end, TariffUsage& values, std::uint8_t& flags);
} // namespace newmota::energy::storage
