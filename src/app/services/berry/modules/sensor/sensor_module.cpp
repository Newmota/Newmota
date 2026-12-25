/*
  sensor_module.cpp - Berry sensor module for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file sensor_module.cpp
 * @brief Berry `sensor`: values of a script as readings of a native sensor driver.
 *
 * The driver owns copies of names and values, so every consumer of the reading visitor sees them
 * without running Berry. One heap block per sensor exists from `add()` to `remove()`.
 */
#include "services/berry/modules/sensor/sensor_module.h"

#include "drivers/sensors/sensor_service.h"
#include "newmota/platform/platform.h"
#include "support/math.h"

extern "C" {
#include "be_constobj.h"
#include "be_object.h"
#include "berry.h"
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {

using newmota::SensorQuantity;
using newmota::SensorReading;
using newmota::SensorReadingVisitor;

// The dashboard sends all of them in one answer, so together they must fit it.
constexpr std::size_t kMaximumSensors = 8;
constexpr std::size_t kMaximumFields = 32;
constexpr std::int32_t kExpiry = 60 * 60 * 1000; ///< As for BLE sensors.
constexpr const char* kAddUsage = "sensor.add(name, {field: quantity or [unit, decimals]})";
constexpr const char* kNameLimit = "sensor names and units have at most 31 bytes";

struct Field {
    char name[newmota::kSensorNameCapacity];
    std::int32_t value; ///< Milli-units.
    std::uint32_t at;
    SensorQuantity quantity;
    std::uint8_t valid : 1;
    std::uint8_t decimals : 2; ///< For an own unit.
    std::uint16_t unit;        ///< Position of an own unit's text in the sensor's block, or 0.
};

/** @brief One sensor; its fields and then the texts of own units follow it in the same block. */
struct Sensor {
    Sensor* next;
    bint id;
    std::size_t count;
    char name[newmota::kSensorNameCapacity];

    [[nodiscard]] Field* fields() { return reinterpret_cast<Field*>(this + 1); }
};

static_assert(alignof(Field) <= alignof(Sensor));

Sensor* sensors = nullptr; ///< In the order they were added.
bint last_id = 0;

// ---- Sensor driver

void reset() {
    for (auto* sensor = sensors; sensor != nullptr; sensor = sensor->next)
        for (std::size_t i = 0; i < sensor->count; ++i)
            sensor->fields()[i].valid = false;
}

void initialize(std::uint32_t, const newmota::Hardware*) {}

void poll(const std::uint32_t now) {
    // Signed, because a script may have set a value after the caller took `now`.
    for (auto* sensor = sensors; sensor != nullptr; sensor = sensor->next)
        for (std::size_t i = 0; i < sensor->count; ++i)
            if (static_cast<std::int32_t>(now - sensor->fields()[i].at) >= kExpiry)
                sensor->fields()[i].valid = false;
}

bool visit_sensor(Sensor& sensor, const SensorReadingVisitor visitor, void* const context) {
    for (std::size_t i = 0; i < sensor.count; ++i) {
        const auto& field = sensor.fields()[i];
        if (!field.valid)
            continue;
        SensorReading reading{sensor.name, field.name, field.quantity, field.value};
        if (field.unit != 0) {
            reading.unit = reinterpret_cast<const char*>(&sensor) + field.unit;
            reading.decimals = field.decimals;
        }
        // The script chooses the field names, so the page cannot know their units.
        reading.own_unit = true;
        reading.own_unit_history = true;
        if (!visitor(context, reading))
            return false;
    }
    return true;
}

bool visit_readings(const SensorReadingVisitor visitor, void* const context) {
    for (auto* sensor = sensors; sensor != nullptr; sensor = sensor->next)
        if (!visit_sensor(*sensor, visitor, context))
            return false;
    return true;
}

std::size_t device_count(bool) {
    std::size_t count = 0;
    for (const auto* sensor = sensors; sensor != nullptr; sensor = sensor->next)
        ++count;
    return count;
}

bool visit_device(
    std::size_t index, bool, const SensorReadingVisitor visitor, void* const context) {
    for (auto* sensor = sensors; sensor != nullptr; sensor = sensor->next)
        if (index-- == 0)
            return visit_sensor(*sensor, visitor, context);
    return true;
}

// ---- Berry module

/** @brief Tells whether a native or Berry sensor has this name now. */
bool name_used(const char* const name) {
    for (const auto* sensor = sensors; sensor != nullptr; sensor = sensor->next)
        if (std::strcmp(sensor->name, name) == 0)
            return true;
    // The visitor stops, and returns false, at a reading with this name.
    return !newmota::sensor_service().visit_readings(
        [](void* const context, const SensorReading& reading) {
            return reading.sensor == nullptr ||
                   std::strcmp(reading.sensor, static_cast<const char*>(context)) != 0;
        },
        const_cast<char*>(name));
}

/** @brief Calls @p entry for each pair of the map at @p index: key at -2, value at -1. */
template <typename Entry> void each_entry(bvm* const vm, const int index, const Entry& entry) {
    be_getmember(vm, index, ".p");
    const int map = be_absindex(vm, -1);
    be_pushiter(vm, map);
    while (be_iter_hasnext(vm, map)) {
        const int count = be_iter_next(vm, map);
        entry();
        be_pop(vm, count);
    }
    be_pop(vm, 2);
}

/** @brief Returns the link to the sensor of the handle at 1; it holds nullptr after remove(). */
Sensor** owner(bvm* const vm) {
    be_getmember(vm, 1, ".p");
    const bint id = be_toint(vm, -1);
    be_pop(vm, 1);
    auto** link = &sensors;
    while (*link != nullptr && (*link)->id != id)
        link = &(*link)->next;
    return link;
}

/** @brief What a field measures: a quantity, or `other` with its own unit and decimals. */
struct Description {
    SensorQuantity quantity;
    std::uint8_t decimals;
    const char* unit; ///< Text of the script's string, or nullptr.
};

/** @brief Reads the quantity or `[unit, decimals]` at -1; raises when it is neither. */
Description description(bvm* const vm) {
    if (be_isint(vm, -1) && be_toint(vm, -1) >= 0 &&
        be_toint(vm, -1) <= static_cast<bint>(SensorQuantity::other))
        return {static_cast<SensorQuantity>(be_toint(vm, -1)), 0, nullptr};
    if (!be_islistinstance(vm, -1))
        be_raise(vm, "type_error", kAddUsage);
    be_getmember(vm, -1, ".p");
    const int list = be_absindex(vm, -1);
    be_pushint(vm, 0);
    be_getindex(vm, list);
    be_pushint(vm, 1);
    be_getindex(vm, list);
    if (!be_isstring(vm, -3) || !be_isint(vm, -1))
        be_raise(vm, "type_error", kAddUsage);
    if (be_toint(vm, -1) < 0 || be_toint(vm, -1) > 3)
        be_raise(vm, "value_error", "a sensor value has 0 to 3 decimals");
    if (be_strlen(vm, -3) >= static_cast<int>(newmota::kSensorNameCapacity))
        be_raise(vm, "value_error", kNameLimit);
    const Description result{
        SensorQuantity::other, static_cast<std::uint8_t>(be_toint(vm, -1)), be_tostring(vm, -3)};
    be_pop(vm, 5);
    return result;
}

/** @brief Stores the number at -1 in milli-units; nil, NaN and infinity make the field invalid. */
void store(bvm* const vm, Field& field, const std::uint32_t now) {
    field.valid = !be_isnil(vm, -1);
    if (!field.valid)
        return;
    if (!be_isnumber(vm, -1))
        be_raise(vm, "type_error", "a sensor value is a number or nil");
    // Berry's `real` may be a float; the nearest milli-unit is the value the script meant.
    const double value = static_cast<double>(be_toreal(vm, -1)) * 1000.0;
    field.valid = std::isfinite(value);
    if (field.valid)
        field.value = static_cast<std::int32_t>(
            newmota::math::llround(std::clamp<double>(value, INT32_MIN, INT32_MAX)));
    field.at = now;
}

/** @brief `set({field: value, ...})`: fields not named keep their value and age. */
int Set(bvm* const vm) {
    if (be_top(vm) != 2 || !be_ismapinstance(vm, 2))
        be_raise(vm, "type_error", "set({field: value})");
    auto* const sensor = *owner(vm);
    if (sensor == nullptr)
        be_raise(vm, "value_error", "the sensor was removed");
    const auto now = newmota::platform::monotonic_milliseconds();
    each_entry(vm, 2, [&] {
        const char* const name = be_isstring(vm, -2) ? be_tostring(vm, -2) : "";
        auto* const begin = sensor->fields();
        auto* const end = begin + sensor->count;
        auto* const field = std::find_if(
            begin, end, [&](const Field& item) { return std::strcmp(item.name, name) == 0; });
        if (field == end)
            be_raise(vm, "key_error", "the sensor has no such field");
        store(vm, *field, now);
    });
    be_return_nil(vm);
}

/** @brief `remove()`: ends the sensor; a second call does nothing. */
int Remove(bvm* const vm) {
    auto** const link = owner(vm);
    if (auto* const sensor = *link) {
        *link = sensor->next;
        std::free(sensor);
        newmota::sensor_service().sensor_removed();
    }
    be_return_nil(vm);
}

} // namespace

#include "be_fixed_nm_class_sensor_handle.h"

namespace {

/** @brief `add(name, {field: quantity or [unit, decimals], ...})`: returns the handle of a new
 *  sensor. */
int Add(bvm* const vm) {
    if (be_top(vm) != 2 || !be_isstring(vm, 1) || !be_ismapinstance(vm, 2))
        be_raise(vm, "type_error", kAddUsage);
    // Everything that can raise comes first, so that no block is lost.
    std::size_t count = 0;
    std::size_t texts = 0;
    each_entry(vm, 2, [&] {
        if (!be_isstring(vm, -2))
            be_raise(vm, "type_error", kAddUsage);
        if (be_strlen(vm, -2) >= static_cast<int>(sizeof(Field::name)))
            be_raise(vm, "value_error", kNameLimit);
        if (const char* const unit = description(vm).unit)
            texts += std::strlen(unit) + 1;
        ++count;
    });
    if (be_strlen(vm, 1) >= static_cast<int>(sizeof(Sensor::name)))
        be_raise(vm, "value_error", kNameLimit);
    const char* const name = be_tostring(vm, 1);
    if (name_used(name))
        be_raise(vm, "value_error", "a sensor with this name exists");
    std::size_t total = count;
    auto** end = &sensors;
    for (; *end != nullptr; end = &(*end)->next)
        total += (*end)->count;
    if (device_count(true) == kMaximumSensors || total > kMaximumFields)
        be_raise(vm, "value_error", "at most 8 sensors with 32 fields together");
    be_pushntvclass(vm, &nm_class_sensor_handle);
    be_call(vm, 0);
    be_pushint(vm, last_id + 1);
    be_setmember(vm, -2, ".p");
    be_pop(vm, 1);

    std::size_t text = sizeof(Sensor) + count * sizeof(Field);
    auto* const sensor = static_cast<Sensor*>(std::malloc(text + texts));
    if (sensor == nullptr)
        be_raise(vm, "memory_error", "sensor allocation failed");
    *sensor = {nullptr, ++last_id, 0, {}};
    std::strcpy(sensor->name, name);
    each_entry(vm, 2, [&] {
        auto& field = sensor->fields()[sensor->count++];
        field = {};
        std::strcpy(field.name, be_tostring(vm, -2));
        const auto what = description(vm);
        field.quantity = what.quantity;
        if (what.unit != nullptr) {
            field.decimals = what.decimals;
            field.unit = static_cast<std::uint16_t>(text);
            std::strcpy(reinterpret_cast<char*>(sensor) + text, what.unit);
            text += std::strlen(what.unit) + 1;
        }
    });
    *end = sensor;
    be_return(vm);
}

} // namespace

namespace newmota {

// Constant lifecycle descriptor: no static constructor or linker discovery.
extern const SensorDriverHooks berry_sensors_driver{
    reset, initialize, poll, visit_readings, device_count, visit_device};

void remove_sensor_module() {
    while (sensors != nullptr) {
        auto* const next = sensors->next;
        std::free(sensors);
        sensors = next;
    }
    sensor_service().sensor_removed();
}

} // namespace newmota

extern "C" {
#define QUANTITY(name, value) be_native_module_int(name, static_cast<bint>(SensorQuantity::value))
be_native_module_attr_table(sensor){
    be_native_module_function("add", Add),
    QUANTITY("TEMPERATURE", temperature),
    QUANTITY("HUMIDITY", humidity),
    QUANTITY("PRESSURE", pressure),
    QUANTITY("ILLUMINANCE", illuminance),
    QUANTITY("CO2", carbon_dioxide),
    QUANTITY("VOC", volatile_organic),
    QUANTITY("VOC_PPB", volatile_organic_parts),
    QUANTITY("AIR_QUALITY", air_quality_index),
    QUANTITY("PM", particulate_tenths),
    QUANTITY("UV_INDEX", uv_index),
    QUANTITY("IRRADIANCE", irradiance),
    QUANTITY("MOISTURE", moisture),
    QUANTITY("CONDUCTIVITY", conductivity),
    QUANTITY("BATTERY", battery),
    QUANTITY("WEIGHT", weight),
    QUANTITY("DISTANCE", distance),
    QUANTITY("RESISTANCE", impedance),
    QUANTITY("VOLTAGE", voltage),
    QUANTITY("CURRENT", current),
    QUANTITY("POWER", power),
    QUANTITY("APPARENT_POWER", apparent_power),
    QUANTITY("REACTIVE_POWER", reactive_power),
    QUANTITY("POWER_FACTOR", power_factor),
    QUANTITY("ENERGY", energy),
    QUANTITY("FREQUENCY", frequency),
    QUANTITY("SIGNAL_STRENGTH", signal_strength),
    QUANTITY("COUNT", count),
};
#undef QUANTITY
extern const bntvmodule_t be_native_module_sensor = {
    "sensor", sensor_attrs, sizeof(sensor_attrs) / sizeof(sensor_attrs[0]), nullptr};
}
// clang-format off
/* @const_object_info_begin
class nm_class_sensor_handle (scope: global, name: sensor, depend: USE_BERRY_SENSOR) {
    .p, var
    set, func(Set)
    remove, func(Remove)
}
@const_object_info_end */
// clang-format on
