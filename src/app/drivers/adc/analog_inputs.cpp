/*
  analog_inputs.cpp - Tasmota's analog GPIO functions for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Equations, defaults and commands adapted from Tasmota xsns_02_analog.ino,
  Copyright (C) 2021 Theo Arends, GPL version 3 or later.
*/
/** @file analog_inputs.cpp
 * @brief Converts the averaged windows of the shared ADC owner into Tasmota's ANALOG values.
 */

#include "drivers/adc/analog_inputs.h"

#include "core/hardware/hardware.h"
#include "core/hardware/runtime_pin_claims.h"
#include "core/storage/driver_settings_file.h"
#include "drivers/adc/adc_service.h"
#include "drivers/sensors/sensor_service.h"
#include "newmota/log.h"
#include "newmota/platform/platform.h"
#include "support/math.h"
#include "support/number.h"
#include "support/text.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string_view>

namespace newmota::analog {
namespace {
constexpr std::size_t kInputs = 8;
constexpr std::size_t kMqSamples = 60;
constexpr float kRange = 4095.0F; // Tasmota's 12-bit scale over 3.3 V, on every platform.
constexpr std::uint32_t kStaleMs = 5000;

using Parameters = std::array<std::int32_t, 4>;

/** Stored in the settings file: append only. */
enum class Kind : std::uint8_t {
    none,
    input,
    temperature,
    light,
    button,
    range,
    ct_power,
    joystick,
    ph,
    mq,
    voltage,
    current,
    count_
};

struct KindInfo {
    PinRole role;
    std::array<std::uint8_t, 4> decimals; ///< Decimal places each stored parameter holds.
    Parameters defaults;
};

constexpr std::array<KindInfo, static_cast<std::size_t>(Kind::count_)> kKinds{{
    {PinRole::none, {}, {}},
    {PinRole::adc_input, {0, 0, 0, 0}, {0, 4095, 5, 0}},
    {PinRole::adc_temperature, {0, 0, 0, 0}, {32000, 10000, 3350, 0}},
    {PinRole::adc_light, {0, 0, 4, 4}, {10000, 12518931, -14050, 0}},
    {PinRole::adc_button, {0, 0, 4, 4}, {4095 / 8, 0, 0, 0}},
    {PinRole::adc_range, {0, 0, 0, 0}, {0, 4095, 0, 100}},
    {PinRole::adc_ct_power, {0, 0, 4, 4}, {0, 2146, 2300, 0}},
    {PinRole::adc_joystick, {0, 0, 4, 4}, {4095 / 3 + 100, 0, 0, 0}},
    {PinRole::adc_ph, {2, 0, 2, 0}, {400, 282, 918, 435}},
    {PinRole::adc_mq, {0, 2, 2, 2}, {2, 57425, -222, 1500}},
    {PinRole::energy_voltage, {0, 0, 4, 4}, {0, 4095, 0, 33000}},
    {PinRole::energy_current, {0, 0, 4, 4}, {0, 4095, 0, 33000}},
}};

/** Regression parameters for AdcParam<x> 1,<type>,0,0,0. */
constexpr std::array<Parameters, 4> kMqPresets{{
    {2, 57425, -222, 983},
    {4, 101270, -278, 440},
    {7, 9904, -151, 2750},
    {131, 2394, -111, 1500},
}};

struct Input {
    PinId pin{};
    Kind kind{};
    std::uint8_t instance{}; ///< One-based, as in the field names.
    bool inverted{}, open{};
    bool valid{}; ///< The members below hold a current measurement.
    std::uint16_t value{};
    std::uint8_t mq_next{kMqSamples}; ///< kMqSamples before the first sample.
    std::int16_t direct{-1};          ///< Last percentage in direct mode; -1 before the first.
    float amperes{};
    std::uint32_t conversion{}; ///< Last one that read_button() took.
    std::uint32_t energy_at{};
    std::uint64_t energy{}; ///< CT Power since startup, in mW*ms.
    Parameters parameters{};
    adc::Handle handle{};
    std::unique_ptr<std::array<std::uint16_t, kMqSamples>> mq;
};

/** Taken by initialize() when an analog pin is configured and kept until restart. */
std::unique_ptr<std::array<Input, kInputs>> inputs;
std::size_t input_count{};

[[nodiscard]] const KindInfo& info(const Kind kind) {
    return kKinds[static_cast<std::size_t>(kind)];
}

[[nodiscard]] std::uint16_t counts(const std::uint32_t millivolts) {
    return static_cast<std::uint16_t>(
        std::min(static_cast<float>(millivolts) / 3300.0F * kRange, kRange));
}

/** @brief Copies the last averaged window; false while there is no recent one. */
[[nodiscard]] bool sample(const Input& input, adc::Snapshot& snapshot) {
    return input.open && adc::snapshot(input.handle, snapshot) == adc::Result::success &&
           snapshot.valid && platform::monotonic_milliseconds() - snapshot.completed_at <= kStaleMs;
}

// Payload per input: kind (1), pin (1), parameters (4 each).
constexpr std::size_t kRecordSize = 18;
constexpr std::size_t kPayloadSize = kRecordSize * kInputs;
static_assert(kPayloadSize <= kDriverSettingsMaximumPayload);
using Payload = std::array<std::uint8_t, kPayloadSize>;

constexpr DriverSettingsSpec kSpec{{"/.newmota/adc.a", "/.newmota/adc.b"}, {'N', 'M', 'A', 'D'}, 1,
    kPayloadSize, [](const std::uint8_t* payload) {
        for (std::size_t i = 0; i < kInputs; ++i)
            if (payload[i * kRecordSize] >= static_cast<std::uint8_t>(Kind::count_))
                return false;
        return true;
    }};

/** @brief Takes the stored parameters of each pin that still has the same function. */
void load() {
    Payload payload{};
    (void)load_driver_settings(kSpec, payload.data());
    for (std::size_t i = 0; i < input_count; ++i) {
        auto& input = (*inputs)[i];
        input.parameters = info(input.kind).defaults;
        for (std::size_t r = 0; r < kInputs; ++r) {
            const auto* const record = &payload[r * kRecordSize];
            if (record[0] != static_cast<std::uint8_t>(input.kind) ||
                record[1] != input.pin.value())
                continue;
            for (std::size_t p = 0; p < input.parameters.size(); ++p) {
                std::uint32_t value{};
                for (std::size_t b = 0; b < 4; ++b)
                    value |= static_cast<std::uint32_t>(record[2 + 4 * p + b]) << (8U * b);
                input.parameters[p] = static_cast<std::int32_t>(value);
            }
        }
    }
}

[[nodiscard]] bool store() {
    Payload payload{};
    for (std::size_t i = 0; i < input_count; ++i) {
        const auto& input = (*inputs)[i];
        auto* const record = &payload[i * kRecordSize];
        record[0] = static_cast<std::uint8_t>(input.kind);
        record[1] = static_cast<std::uint8_t>(input.pin.value());
        for (std::size_t p = 0; p < input.parameters.size(); ++p)
            for (std::size_t b = 0; b < 4; ++b)
                record[2 + 4 * p + b] = static_cast<std::uint8_t>(
                    static_cast<std::uint32_t>(input.parameters[p]) >> (8U * b));
    }
    if (save_driver_settings(kSpec, payload.data()))
        return true;
    AddLog(LogLevel::error, "ADC: save failed");
    return false;
}

[[nodiscard]] Kind kind_of(const PinRole role) {
    for (std::size_t k = 1; k < kKinds.size(); ++k)
        if (kKinds[k].role == role)
            return static_cast<Kind>(k);
    return Kind::none;
}

/** @brief CT Power: current from the peak-to-peak value, or from the mean above a zero point. */
void measure_current(Input& input, const adc::Snapshot& snapshot, const std::uint32_t now) {
    const auto& p = input.parameters;
    const auto scale = static_cast<float>(p[1]) / 100000.0F;
    if (p[0] == 0) {
        input.amperes =
            static_cast<float>(counts(snapshot.maximum) - counts(snapshot.minimum)) * scale;
        if (input.amperes < static_cast<float>(p[3]) / 10000.0F)
            input.amperes = 0.0F;
    } else {
        const float above = static_cast<float>(input.value) - static_cast<float>(p[0]);
        input.amperes = std::max(above, 0.0F) * scale;
    }
    const float milliwatts = input.amperes * static_cast<float>(p[2]) * 100.0F; // p[2]: 0.1 V
    if (input.energy_at != 0 && milliwatts > 0.0F)
        input.energy +=
            static_cast<std::uint64_t>(milliwatts * static_cast<float>(now - input.energy_at));
    input.energy_at = now;
}

/** @brief MQ sensors report the mean of the last minute; the first sample fills it. */
void add_mq_sample(Input& input) {
    if (input.mq_next == kMqSamples) {
        input.mq->fill(input.value);
        input.mq_next = 0;
    }
    (*input.mq)[input.mq_next] = input.value;
    input.mq_next = static_cast<std::uint8_t>((input.mq_next + 1U) % kMqSamples);
}

/** @brief Frees the pins and the ADC; CT Power adds no energy for the time the driver is off. */
void reset() {
    for (std::size_t i = 0; i < input_count; ++i) {
        auto& input = (*inputs)[i];
        if (adc::close(input.handle) != adc::Result::success)
            AddLog(LogLevel::error, "ADC: GPIO%u not released", unsigned(input.pin.value()));
        input.open = input.valid = false;
        input.energy_at = 0;
    }
}

/** @brief Opens the inputs at startup and when the driver is turned on again. */
void open_inputs(std::uint32_t, const Hardware*) {
    for (std::size_t i = 0; i < input_count; ++i) {
        auto& input = (*inputs)[i];
        const auto result = adc::open(input.pin, input.handle, input.kind == Kind::ct_power);
        input.open = result == adc::Result::success;
        input.conversion = 0;
        input.direct = -1;
        input.mq_next = kMqSamples;
        if (!input.open)
            AddLog(LogLevel::error, "ADC: GPIO%u failed (%u)", unsigned(input.pin.value()),
                unsigned(result));
    }
}

/** @brief Takes over the last window of every input once per second. */
void refresh(const std::uint32_t now) {
    for (std::size_t i = 0; i < input_count; ++i) {
        auto& input = (*inputs)[i];
        adc::Snapshot snapshot{};
        input.valid = sample(input, snapshot);
        if (!input.valid) {
            input.energy_at = 0; // Nothing is known about the time without measurements.
            continue;
        }
        input.value = counts(snapshot.millivolts);
        if (input.kind == Kind::ct_power)
            measure_current(input, snapshot, now);
        else if (input.kind == Kind::mq)
            add_mq_sample(input);
    }
}

[[nodiscard]] float temperature(const Input& input) {
    const auto& p = input.parameters;
    const float adc = input.value;
    // Steinhart-Hart with the thermistor towards ground (0) or towards 3.3 V (1).
    const float resistance = p[3] != 0 ? static_cast<float>(p[0]) * (kRange - adc) / adc
                                       : static_cast<float>(p[0]) * adc / (kRange - adc);
    const float logarithm = std::log(resistance / static_cast<float>(p[1]));
    if (!std::isfinite(logarithm))
        return NAN; // Thermistor open or shorted.
    const auto beta = static_cast<float>(p[2]);
    constexpr float kZero = 273.15F;
    return beta / (beta / (25.0F + kZero) + logarithm) - kZero;
}

[[nodiscard]] float lux(const Input& input) {
    const auto& p = input.parameters;
    const float adc = input.value;
    const float resistance = (kRange - adc) / adc * static_cast<float>(p[0]);
    return static_cast<float>(p[1]) * std::pow(resistance, static_cast<float>(p[2]) / 10000.0F);
}

[[nodiscard]] float ph(const Input& input) {
    const auto& p = input.parameters;
    const float low = static_cast<float>(p[0]) / 100.0F;
    const float high = static_cast<float>(p[2]) / 100.0F;
    const auto low_count = static_cast<float>(p[1]);
    return (high - low) / (static_cast<float>(p[3]) - low_count) *
               (static_cast<float>(input.value) - low_count) +
           low;
}

[[nodiscard]] float gas(const Input& input) {
    float sum = 0.0F;
    for (const auto value : *input.mq)
        sum += value;
    const float volts = sum / static_cast<float>(kMqSamples) * 3.3F / kRange;
    // Load and clean-air resistance are 10 kOhm, as in Tasmota.
    const float ratio = std::max(0.0F, 3.3F * 10.0F / volts - 10.0F) / 10.0F;
    const auto& p = input.parameters;
    const float ppm =
        static_cast<float>(p[1]) / 100.0F * std::pow(ratio, static_cast<float>(p[2]) / 100.0F);
    return std::isnan(ppm) ? ppm : std::min(std::max(ppm, 0.0F), 100000.0F);
}

[[nodiscard]] float ranged(const Input& input) {
    const auto& p = input.parameters;
    const auto high = static_cast<float>(p[1]);
    const auto to_high = static_cast<float>(p[3]);
    return (high - static_cast<float>(input.value)) / (high - static_cast<float>(p[0])) *
               (static_cast<float>(p[2]) - to_high) +
           to_high;
}

/** @brief Milli-units of a reading, within the range of SensorReading::value. */
[[nodiscard]] std::int32_t milli(const float value) {
    constexpr float kLimit = 2147483000.0F;
    return static_cast<std::int32_t>(
        math::lround(std::min(std::max(value * 1000.0F, -kLimit), kLimit)));
}

/** @brief Bounded, terminated text of the CT Power object. */
struct ObjectText {
    std::array<char, 128> data{};
    std::size_t size{};

    static bool write(void* context, const std::string_view text) {
        auto& self = *static_cast<ObjectText*>(context);
        if (text.size() >= self.data.size() - self.size)
            return false;
        std::memcpy(self.data.data() + self.size, text.data(), text.size());
        self.size += text.size();
        return true;
    }
};

/** @brief Passes readings on and remembers when the consumer stopped. */
struct Emitter {
    SensorReadingVisitor visitor;
    void* context;
    unsigned instance;

    [[nodiscard]] bool operator()(const char* const name, const SensorQuantity quantity,
        const float value, const char* const unit = nullptr, const std::uint8_t decimals = 0,
        const bool dashboard_only = false) const {
        if (std::isnan(value))
            return true; // The parameters give no value for this input.
        std::array<char, 24> field{};
        std::snprintf(field.data(), field.size(), "%s%u", name, instance);
        SensorReading reading{"ANALOG", field.data(), quantity, milli(value), dashboard_only};
        reading.unit = unit;
        reading.decimals = decimals;
        return visitor(context, reading);
    }
};

/** @brief Emits Tasmota's CTEnergy object, and its four values as dashboard rows. */
[[nodiscard]] bool visit_ct(const Emitter& emit, const Input& input) {
    const float volts = static_cast<float>(input.parameters[2]) / 10.0F;
    const float watts = volts * input.amperes;
    const auto kilowatt_hours = static_cast<float>(static_cast<double>(input.energy) / 3.6e12);

    const struct {
        const char* name;
        SensorQuantity quantity;
        float value;
    } rows[]{
        {"Energy", SensorQuantity::energy, kilowatt_hours},
        {"Power", SensorQuantity::power, watts},
        {"Voltage", SensorQuantity::voltage, volts},
        {"Current", SensorQuantity::current, input.amperes},
    };

    ObjectText object;
    CommandOutput output{ObjectText::write, &object};
    for (const auto& row : rows) {
        if (!emit(row.name, row.quantity, row.value, nullptr, 0, true))
            return false;
        if (!output.format("%s\"%s\":", &row == rows ? "{" : ",", row.name) ||
            !sensor_service().write_value(output, row.quantity, milli(row.value)))
            return true; // Never with these bounds.
    }
    if (!output.write("}"))
        return true;
    std::array<char, 16> field{};
    std::snprintf(field.data(), field.size(), "CTEnergy%u", emit.instance);
    SensorReading reading{"ANALOG", field.data(), SensorQuantity::other, 0};
    reading.object = object.data.data();
    reading.no_history = true;
    return emit.visitor(emit.context, reading);
}

bool visit_readings(const SensorReadingVisitor visitor, void* context) {
    for (std::size_t i = 0; i < input_count; ++i) {
        const auto& input = (*inputs)[i];
        if (!input.valid)
            continue;
        const Emitter emit{visitor, context, input.instance};
        const auto& p = input.parameters;
        bool more = true;
        switch (input.kind) {
        case Kind::input:
            if (p[3] == 0) // Direct mode shows the light instead.
                more = emit("A", SensorQuantity::count, input.value);
            break;
        case Kind::temperature:
            more = emit("Temperature", SensorQuantity::temperature, temperature(input));
            break;
        case Kind::light:
            more = emit("Illuminance", SensorQuantity::illuminance, std::floor(lux(input)));
            break;
        case Kind::range:
            more = emit("Range", SensorQuantity::other, ranged(input), "",
                sensor_service().presentation().frequency_resolution);
            break;
        case Kind::ct_power:
            more = visit_ct(emit, input);
            break;
        case Kind::joystick:
            if (p[0] > 0)
                more = emit("Joy", SensorQuantity::count, static_cast<float>(input.value / p[0]));
            break;
        case Kind::ph:
            more = emit("pH", SensorQuantity::other, ph(input), "", 2);
            break;
        case Kind::mq: {
            std::array<char, 16> name{};
            std::snprintf(name.data(), name.size(), "MQ%ld_", static_cast<long>(p[0]));
            more = emit(name.data(), SensorQuantity::other, gas(input), "ppm", 2);
            break;
        }
        case Kind::voltage:
            more =
                emit("Voltage", SensorQuantity::voltage, std::max(0.0F, ranged(input) / 10000.0F));
            break;
        case Kind::current:
            more =
                emit("Current", SensorQuantity::current, std::max(0.0F, ranged(input) / 10000.0F));
            break;
        case Kind::none:
        case Kind::button:
        case Kind::count_:
            break;
        }
        if (!more)
            return false;
    }
    return true;
}

/** @brief Tasmota's changeUIntScale to 0..100, for a range in either direction. */
[[nodiscard]] std::int32_t percentage(const std::uint16_t value, const Parameters& p) {
    const std::int64_t low = std::min(p[0], p[1]);
    const std::int64_t span = std::max(p[0], p[1]) - low;
    if (span == 0)
        return 0;
    const auto above = std::min(std::max<std::int64_t>(value - low, 0), span);
    const auto scaled = static_cast<std::int32_t>((above * 200 / span + 1) / 2);
    return p[1] < p[0] ? 100 - scaled : scaled;
}

void run(CommandProcessor& processor, const char* const name, const unsigned index,
    const std::int32_t value) {
    std::array<char, 24> line{};
    const int size =
        std::snprintf(line.data(), line.size(), "%s%u %ld", name, index, static_cast<long>(value));
    CommandOutput output{[](void*, std::string_view) { return true; }, nullptr};
    (void)processor.execute(
        {line.data(), static_cast<std::size_t>(size)}, CommandSource::internal, output);
}

/** @brief Parses the parameters behind an AdcParam selector or after AdcGpio.
 * @param text Up to four values; missing ones become 0, as in Tasmota.
 */
[[nodiscard]] bool parse_parameters(
    std::string_view text, const Kind kind, Parameters& parameters) {
    Parameters parsed{};
    for (std::size_t p = 0; p < parsed.size() && !text.empty(); ++p) {
        const auto comma = text.find(',');
        if (!support::parse_fixed(
                support::trim_ascii(text.substr(0, comma)), info(kind).decimals[p], parsed[p]))
            return false;
        text = comma == text.npos ? std::string_view{} : text.substr(comma + 1);
        if (comma != std::string_view::npos && text.empty())
            return false;
    }
    if (!text.empty())
        return false;
    if (kind == Kind::mq && parsed[1] == 0 && parsed[2] == 0 && parsed[3] == 0)
        for (const auto& preset : kMqPresets)
            if (preset[0] == parsed[0])
                parsed = preset;
    parameters = parsed;
    return true;
}

[[nodiscard]] bool write_parameter(
    CommandOutput& output, const std::int32_t value, std::uint8_t decimals) {
    auto magnitude = static_cast<std::uint32_t>(value);
    if (value < 0)
        magnitude = 0U - magnitude;
    while (decimals != 0 && magnitude % 10U == 0) {
        magnitude /= 10U;
        --decimals;
    }
    std::uint32_t scale = 1;
    for (std::uint8_t i = 0; i < decimals; ++i)
        scale *= 10U;
    const char* const sign = value < 0 ? "-" : "";
    if (decimals == 0)
        return output.format("%s%lu", sign, static_cast<unsigned long>(magnitude));
    return output.format("%s%lu.%0*lu", sign, static_cast<unsigned long>(magnitude / scale),
        static_cast<int>(decimals), static_cast<unsigned long>(magnitude % scale));
}
} // namespace

void initialize(const Hardware& hardware) {
    if (inputs)
        return;
    for (std::size_t i = 0; i < hardware.active_count(); ++i) {
        const auto* const binding = hardware.function_binding(i);
        const auto kind = binding != nullptr ? kind_of(binding->role) : Kind::none;
        if (kind == Kind::none || runtime_pins::owner(binding->pin))
            continue; // An owned pin belongs to the analog energy meter.
        if (!inputs) {
            inputs.reset(new (std::nothrow) std::array<Input, kInputs>{});
            if (!inputs) {
                AddLog(LogLevel::error, "ADC: allocation failed");
                return;
            }
        }
        if (input_count == kInputs) {
            AddLog(LogLevel::error, "ADC: GPIO%u ignored, %u inputs at most",
                unsigned(binding->pin.value()), unsigned(kInputs));
            continue;
        }
        auto& input = (*inputs)[input_count];
        if (kind == Kind::mq) {
            input.mq.reset(new (std::nothrow) std::array<std::uint16_t, kMqSamples>);
            if (!input.mq) {
                AddLog(LogLevel::error, "ADC: allocation failed");
                continue;
            }
        }
        ++input_count;
        input.pin = binding->pin;
        input.kind = kind;
        input.instance = binding->instance;
        input.inverted =
            (binding->modifiers & static_cast<std::uint8_t>(PinModifier::inverted)) != 0;
    }
    if (!inputs)
        return;
    // AdcParam numbers the inputs by GPIO.
    std::sort(inputs->begin(), inputs->begin() + input_count,
        [](const Input& a, const Input& b) { return a.pin.value() < b.pin.value(); });
    load();
}

void poll(CommandProcessor& processor, const LightMode& light) {
    if (!light.available)
        return;
    std::size_t direct = 0;
    for (std::size_t i = 0; i < input_count; ++i)
        direct += (*inputs)[i].kind == Kind::input && (*inputs)[i].parameters[3] > 0;
    for (std::size_t i = 0; direct != 0 && i < input_count; ++i) {
        auto& input = (*inputs)[i];
        adc::Snapshot snapshot{};
        if (input.kind != Kind::input || input.parameters[3] <= 0 || !sample(input, snapshot))
            continue;
        const auto value = percentage(counts(snapshot.millivolts), input.parameters);
        const std::int32_t last = input.direct;
        if (last >= 0 && std::abs(value - last) <= input.parameters[2] &&
            !(value == 0 && last != 0) && !(value == 100 && last != 100))
            continue;
        input.direct = static_cast<std::int16_t>(value);
        if (last < 0)
            continue; // The position at startup leaves the light alone.
        if (light.independent) {
            run(processor, "Channel", input.instance, value);
        } else if (light.separate && direct > 1) {
            run(processor, "Dimmer", input.instance == 1 ? 1 : 2, value);
        } else {
            run(processor, "Dimmer", input.parameters[3] == 3 ? 3 : 0, value);
        }
    }
}

bool read_button(const std::uint8_t instance, bool& pressed) {
    for (std::size_t i = 0; i < input_count; ++i) {
        auto& input = (*inputs)[i];
        if (input.kind != Kind::button || input.instance != instance)
            continue;
        if (!input.open) {
            pressed = false; // A button held while the driver is turned off is released.
            return true;
        }
        adc::Snapshot snapshot{};
        if (adc::snapshot(input.handle, snapshot) != adc::Result::success ||
            snapshot.conversions == input.conversion)
            return false;
        input.conversion = snapshot.conversions;
        // ADC Button pulls the pin low, ADC Button_i high.
        const auto value = counts(snapshot.latest);
        pressed = input.inverted ? value >= input.parameters[0] : value <= input.parameters[0];
        return true;
    }
    return false;
}

#define NEWMOTA_ANALOG_COMMANDS(X)                                                                 \
    X(AdcGpio)                                                                                     \
    X(AdcParam)

NEWMOTA_LISTED_COMMAND_TABLE(AnalogCommand, kAnalogCommands, NEWMOTA_ANALOG_COMMANDS);

CommandStatus command(const CommandRequest& request, CommandOutput& output) {
    if (input_count == 0)
        return CommandStatus::unknown;
    const auto command = find_command<AnalogCommand>(kAnalogCommands, request.name);
    if (command == AnalogCommand::count_)
        return CommandStatus::unknown;
    const bool by_pin = command == AnalogCommand::AdcGpio;
    std::size_t index = 0;
    if (by_pin)
        while (index < input_count && (*inputs)[index].pin.value() != request.index)
            ++index;
    else
        index = request.index - 1U; // 0 wraps out of range.
    if (index >= input_count)
        return CommandStatus::invalid;
    auto& input = (*inputs)[index];
    if (!request.is_query()) {
        auto text = support::trim_ascii(request.payload);
        if (!by_pin) {
            // Tasmota's first value is only a selector.
            const auto comma = text.find(',');
            std::int32_t selector{};
            if (!support::parse_fixed(support::trim_ascii(text.substr(0, comma)), 0, selector))
                return CommandStatus::invalid;
            text = comma == text.npos ? std::string_view{} : text.substr(comma + 1);
        } else if (text == "1") {
            text = {};
        }
        const auto previous = input.parameters;
        // One value alone sets a threshold; for the other functions it selects the defaults.
        const bool threshold = input.kind == Kind::button || input.kind == Kind::joystick;
        if (!text.empty() && !parse_parameters(text, input.kind, input.parameters))
            return CommandStatus::invalid;
        if (text.empty() || (!threshold && text.find(',') == text.npos))
            input.parameters = info(input.kind).defaults;
        if (input.kind == Kind::ct_power && input.parameters[0] == 1) {
            input.parameters[0] = 0; // 1 only resets the energy of every CT input.
            for (auto& other : *inputs)
                other.energy = 0;
        }
        if (!store()) {
            input.parameters = previous;
            return CommandStatus::failed;
        }
    }
    bool okay = by_pin ? output.format("{\"AdcGpio%u\":[", unsigned(input.pin.value()))
                       : output.format("{\"AdcParam%u\":[%u,", unsigned(index + 1),
                             unsigned(input.pin.value()));
    for (std::size_t p = 0; okay && p < input.parameters.size(); ++p)
        okay = (p == 0 || output.write(",")) &&
               write_parameter(output, input.parameters[p], info(input.kind).decimals[p]);
    return okay && output.write("]}") ? CommandStatus::handled : CommandStatus::failed;
}
} // namespace newmota::analog

namespace newmota {
/** The inputs are open only while the driver is on, so SensorDriver ANALOG 0 frees the ADC. */
extern const SensorDriverHooks analog_driver{
    analog::reset, analog::open_inputs, analog::refresh, analog::visit_readings};
} // namespace newmota
