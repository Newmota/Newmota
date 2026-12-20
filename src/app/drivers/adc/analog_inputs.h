/*
  analog_inputs.h - Tasmota's analog GPIO functions for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file analog_inputs.h
 * @brief ADC Input, Temp, Light, Button, Range, CT Power, Joystick, pH, MQ, Voltage and Current.
 *
 * The configured pins are sampled by the shared ADC owner. The sensor service shows their values
 * as `ANALOG`; ADC buttons act as ordinary buttons. The parameters of each pin live in
 * `/.newmota/adc.a`/`.b`, created at the first start with an analog pin and then written only by
 * AdcParam and AdcGpio.
 */
#pragma once
#include "core/command/command.h"

#include <cstdint>

namespace newmota {
class Hardware;
} // namespace newmota

namespace newmota::analog {
/** @brief What the light can do for an ADC Input in direct mode (fourth parameter above 0). */
struct LightMode {
    bool available{};
    bool separate{};    ///< SetOption37 128 and up: RGB and white have a dimmer each.
    bool independent{}; ///< SetOption68: every PWM pin is a channel of its own.
};

/** @brief Finds the configured analog pins and loads their parameters; holds no memory without one.
 *
 * Call it after the energy service: pins that the analog energy meter took stay with it. The sensor
 * service then opens the pins, unless the ANALOG driver is turned off.
 */
void initialize(const Hardware& hardware);

/** @brief Moves the light with the ADC inputs in direct mode; call every 250 ms. */
void poll(CommandProcessor& processor, const LightMode& light);

/** @brief Reads one ADC button from a new conversion.
 * @param instance One-based button number.
 * @param pressed Receives the state, with the inversion of the pin function applied; false while
 * the pin is not open.
 * @return false without such a button or without a conversion since the last call.
 */
[[nodiscard]] bool read_button(std::uint8_t instance, bool& pressed);

/** @brief Handles AdcParam and AdcGpio; unknown for others and without an analog pin. */
[[nodiscard]] CommandStatus command(const CommandRequest& request, CommandOutput& output);
} // namespace newmota::analog
