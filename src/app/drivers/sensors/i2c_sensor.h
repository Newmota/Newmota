/*
  i2c_sensor.h - Shared frame for in-house I2C sensor drivers

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file i2c_sensor.h
 * @brief Scans, claims, names, polls and visits I2C sensors described by one constant driver.
 *
 * No virtuals: a driver is a constexpr Driver in flash plus one static pointer to its slots. The
 * frame takes the slots from the heap when it scans and keeps them while a device is attached, so
 * a driver that found nothing holds no RAM. A slot starts with the 4-byte Slot header, followed
 * by `value[]` (one signed milli-unit per driver field) and then any driver state. A slot with a
 * non-zero address is the bus claim.
 * Interrupt or long-init devices keep hand-written hooks and use only the helpers below.
 */
#pragma once
#include "drivers/sensors/sensor_service.h"
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <type_traits>

namespace newmota::i2c_sensor {
/** @brief Common slot header; a driver's slot type starts with it as member `head`. */
struct Slot {
    std::uint8_t address;    ///< Seven-bit address; 0 marks a free slot.
    std::uint8_t bus : 1;    ///< Zero-based bus (two at most).
    std::uint8_t model : 3;  ///< Index into Driver::models, set by attach.
    std::uint8_t misses : 3; ///< Polls without a new reading in a row, saturating at kMaxMisses.
    std::uint8_t fresh : 1;  ///< Attached and not polled yet: the first poll only clears it.
    std::uint16_t valid; ///< Mask of fields whose value is current, bit n for Driver::fields[n].
};

static_assert(sizeof(Slot) == 4);

/** @brief Polls in a row without a new reading (wait or fail) after which the values are dropped
 * (Tasmota SENSOR_MAX_MISS). Until then the last values stay.
 */
inline constexpr std::uint8_t kMaxMisses = 5;

/** @brief Outcome of one driver read. */
enum class Read : std::uint8_t {
    fresh,   ///< Every field of the model was written to value[].
    partial, ///< Only the fields the driver left set in Slot::valid were written.
    wait,    ///< No new data yet (conversion running); counts as a silent miss.
    fail,    ///< The read failed; counts as a logged miss.
};

struct Field {
    const char* name;
    SensorQuantity quantity;
    std::uint8_t decimals{}; ///< SensorReading::decimals (VEML6070 UvIndex: two).
    bool own_unit{};         ///< SensorReading::own_unit (SGP4x TVOC, an index).
};

struct Model {
    const char* name;     ///< Sensor name, also the "found" log name.
    std::uint16_t fields; ///< Mask over Driver::fields this model reports.
};

/** @brief One driver, kept in flash. */
struct Driver {
    const std::uint8_t* addresses; ///< Candidate addresses, scanned on each active bus.
    std::uint8_t address_count;
    const Model* models;
    const Field* fields; ///< Output order; at most sixteen.
    std::uint8_t field_count;
    Slot** slots;          ///< The driver's slot pointer: its heap slots, or null without any.
    std::uint16_t stride;  ///< sizeof the driver's slot type.
    std::uint8_t capacity; ///< Slots the frame allocates.
    /** @brief Identifies the chip, sets Slot::model and configures it; false releases the address.
     */
    bool (*attach)(Slot& dev);
    /** @brief Takes one reading on the one-second poll. */
    Read (*read)(Slot& dev, std::uint32_t now);
    bool always_suffix; ///< Names carry -XX even for a single device (TC74).
    /** @brief Consecutive addresses from each candidate that one device answers on; the frame
     * claims and releases them together (VEML6070: 0x38 and 0x39).
     */
    std::uint8_t span{1};
    /** @brief Optional preformatted JSON members written after field @p field, as Tasmota's text
     * next to a value (VEML6070 UvIndexText, iAQ-Core Resistance); nullptr for none. Read during
     * the visitor call only, so a driver may format into one buffer of its own.
     */
    const char* (*members)(const Slot& dev, std::size_t field){};
};

/** @brief Checks a driver slot type: header first, then one value per field. */
template <class S> [[nodiscard]] constexpr bool layout(std::size_t fields) {
    return std::is_standard_layout_v<S> && std::is_trivially_copyable_v<S> &&
           offsetof(S, head) == 0 && offsetof(S, value) == sizeof(Slot) &&
           sizeof(S::value) == fields * sizeof(std::int32_t) && sizeof(S) <= UINT16_MAX;
}

/** @brief Returns the driver slot that starts with @p dev (its first member). */
template <class S> [[nodiscard]] S& as(Slot& dev) {
    return *reinterpret_cast<S*>(&dev);
}

/** @brief Releases every claim and frees the slots, without bus traffic. */
void reset(const Driver& driver);
/** @brief Scans bus x address: claim, attach, then keep or release. Takes the slots first and
 * frees them again when no device attached; without memory the driver stays inactive.
 */
void initialize(const Driver& driver);
/** @brief Reads each attached device once; the first poll after attach is skipped. */
void poll(const Driver& driver, std::uint32_t now);
/** @brief Visits the valid fields of each device in slot order. */
[[nodiscard]] bool visit(const Driver& driver, SensorReadingVisitor visitor, void* context);

/** @brief Generates the SensorDriverHooks of one constant driver.
 * @tparam D Must have external linkage and a unique name (`<driver>_frame` in namespace
 *         newmota). GCC emits the generated functions as COMDAT groups named after D, so two
 *         anonymous-namespace drivers of the same name would share one driver's hooks at link
 *         time; with external names a clash is a duplicate-symbol link error instead.
 */
template <const Driver& D> [[nodiscard]] constexpr SensorDriverHooks hooks() {
    return {[] { reset(D); }, [](std::uint32_t, const Hardware*) { initialize(D); },
        [](std::uint32_t now) { poll(D, now); },
        [](SensorReadingVisitor visitor, void* context) { return visit(D, visitor, context); }};
}

// Shared bus helpers: one bounded transfer each, true on success.
[[nodiscard]] bool write_bytes(const Slot& dev, const std::uint8_t* data, std::size_t size);
[[nodiscard]] bool read_bytes(const Slot& dev, std::uint8_t* data, std::size_t size);
[[nodiscard]] bool read_register(
    const Slot& dev, std::uint8_t reg, std::uint8_t* data, std::size_t size);
[[nodiscard]] bool write_register(const Slot& dev, std::uint8_t reg, std::uint8_t value);
/** @brief Sends one big-endian 16-bit Sensirion command. */
[[nodiscard]] bool sensirion_command(const Slot& dev, std::uint16_t command);
/** @brief Most words one Sensirion read returns here (SEN69C). */
inline constexpr std::size_t kMaxSensirionWords = 10;
/** @brief Waits @p wait_ms inline (at most 50 ms), then reads @p count CRC-checked words (at most
 * kMaxSensirionWords). False on a bus error or any CRC mismatch.
 */
[[nodiscard]] bool sensirion_read_words(
    const Slot& dev, std::uint16_t* words, std::size_t count, std::uint32_t wait_ms = 0);
/** @brief Decodes @p count received Sensirion words (two bytes and a CRC each); false on any CRC
 * mismatch. For drivers that read with their own transfer deadline (SCD30).
 */
[[nodiscard]] bool sensirion_words(
    const std::uint8_t* data, std::uint16_t* words, std::size_t count);

/** @brief One word of a Sensirion sensor node's measured values (SEN5x, SEN6x). */
struct NodeWord {
    std::uint8_t field;  ///< Driver field the word fills.
    bool is_signed;      ///< int16 with 0x7FFF unknown; otherwise uint16 with 0xFFFF unknown.
    std::uint16_t scale; ///< Milli-units per raw step.
};

/** @brief Starts a sensor node's continuous measurement (50 ms) and requests the first values
 * with @p read_command.
 */
[[nodiscard]] bool sensirion_node_start(const Slot& dev, std::uint16_t read_command);
/** @brief Reads a sensor node's values requested one poll earlier and requests the next ones, so
 * no poll waits for the 20 ms response time.
 * @param value The driver slot's value array.
 * @param fields Fields of the device's model; unknown values are left out.
 * @param dew_point Field of the dew point; temperature and humidity are the two fields before it,
 *        and it is left out unless both are valid.
 * @return Partial with the fields read, wait when none is known yet, or fail.
 */
[[nodiscard]] Read sensirion_node_read(Slot& dev, std::int32_t* value, std::uint16_t read_command,
    const NodeWord* words, std::size_t count, std::uint16_t fields, unsigned dew_point);
/** @brief Sensirion CRC-8: polynomial 0x31, initial value 0xFF; HTU21 and Si70xx start at 0. */
[[nodiscard]] std::uint8_t crc8_sensirion(
    const std::uint8_t* data, std::size_t size, std::uint8_t init = 0xff);

/** @brief Sensirion temperature -45 + 175 * raw / (2^16 - 1) °C (SHT3x, SHTC3, SHT4x, SCD4x) in
 * milli-units; 2^16 - 1 = 5 * 13107 keeps it within 32 bits.
 */
[[nodiscard]] constexpr std::int32_t sensirion_temperature(const std::uint16_t raw) {
    return std::int32_t(raw * 35000U / 13107U) - 45000;
}

/** @brief Sensirion relative humidity 100 * raw / (2^16 - 1) % (SHT3x, SHTC3, SCD4x) in
 * milli-units.
 */
[[nodiscard]] constexpr std::int32_t sensirion_humidity(const std::uint16_t raw) {
    return std::int32_t(raw * 20000U / 13107U);
}

[[nodiscard]] constexpr std::uint16_t be16(const std::uint8_t* data) {
    return static_cast<std::uint16_t>((unsigned(data[0]) << 8) | data[1]);
}

[[nodiscard]] constexpr std::uint16_t le16(const std::uint8_t* data) {
    return static_cast<std::uint16_t>(data[0] | (unsigned(data[1]) << 8));
}

[[nodiscard]] constexpr std::int16_t le16_signed(const std::uint8_t* data) {
    const auto value = le16(data);
    return static_cast<std::int16_t>(value < 32768 ? int(value) : int(value) - 65536);
}
} // namespace newmota::i2c_sensor
