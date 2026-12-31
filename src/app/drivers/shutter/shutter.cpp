/*
  shutter.cpp - shutter moves and reports for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  Adapted from Tasmota xdrv_27_esp32_shutter.ino,
  Copyright (C) 2023-2024 Stefan Bode, Theo Arends
  SPDX-License-Identifier: GPL-3.0-or-later

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file shutter.cpp
 * @brief The state machine that moves each shutter, and what it reports.
 */
#include "newmota_features.h"

#include "drivers/shutter/shutter_internal.h"

#include "newmota/log.h"
#include "newmota/platform/platform.h"
#include "services/settings/settings.h"
#if USE_COUNTER
#include "drivers/sensors/counter.h"
#endif
#if USE_PWM
#include "services/light/light_service.h"
#endif
#if USE_BERRY_DRIVERS
#include "services/berry/modules/newmota/drivers.h"
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>

namespace newmota::shutter {

State state;

namespace {
constexpr std::uint32_t kRelayOperationMilliseconds = 100U;
/// Four pulses at kMinimumFrequency.
constexpr std::uint32_t kPulseTimeoutMilliseconds = 2000U;
/// "Shutter16":{"Position":100,"Direction":-1,"Target":100,"Tilt":-128} and a comma.
constexpr std::size_t kPositionSize = 69U;
constexpr std::int32_t kEndStopWay = kStepsPerSecond * kResolution; // One second.

/** @brief What happens after a stop. */
enum class After : std::uint8_t {
    proceed, /**< Go on to a new target, or turn the slats back to their angle. */
    halt,    /**< Nothing: the relays were taken away or the settings change. */
};

[[nodiscard]] std::uint32_t clock() {
    return platform::monotonic_milliseconds();
}

[[nodiscard]] std::uint8_t index_of(const Shutter& shutter) {
    return static_cast<std::uint8_t>(&shutter - state.shutters.get());
}

[[nodiscard]] unsigned number(const Shutter& shutter) {
    return index_of(shutter) + 1U;
}

[[nodiscard]] bool time_based() {
    return state.mode == Mode::time || state.mode == Mode::up_down || state.mode == Mode::garage;
}

[[nodiscard]] bool uses_direction_relay() {
    return state.mode == Mode::up_down || state.mode == Mode::counter ||
           state.mode == Mode::pwm_value;
}

/** @brief Slats turn by time, so only the time-based modes have them. */
[[nodiscard]] bool has_tilt(const Shutter& shutter) {
    return time_based() && shutter.config.tilt[kTiltDuration] > 0;
}

[[nodiscard]] bool relay_on(const std::uint8_t instance) {
    bool on = false;
    return state.power->state(instance, on) && on;
}

/** @brief Whether a relay is on or blinks; Blink does not show in the logical state. */
[[nodiscard]] bool energized(const std::uint8_t instance) {
    return relay_on(instance) || state.power->blinking(instance);
}

/** @brief Switches one relay; a relay that does not exist is skipped, as in Tasmota. */
[[nodiscard]] bool switch_relay(const std::uint8_t instance, const bool on) {
    const auto result = state.power->set(
        instance, on ? PowerAction::on : PowerAction::off, PowerOperationSource::shutter);
    if (result != PowerChangeResult::failed)
        return true;
    AddLog(LogLevel::error, "SHT: Relay%u failed", unsigned(instance));
    return false;
}

/** @brief The relay that powers the motor in @p direction. */
[[nodiscard]] std::uint8_t motor_relay(const Shutter& shutter, const std::int8_t direction) {
    return static_cast<std::uint8_t>(
        shutter.config.relay + (state.mode == Mode::time && direction < 0 ? 1U : 0U));
}

/** @brief Drives the PWM output of a stepper or servo.
 * @param duty 0..65535.
 * @param frequency Hertz; 0 keeps the present one.
 */
[[nodiscard]] bool drive(
    const Shutter& shutter, const std::uint16_t duty, const std::uint32_t frequency) {
#if USE_PWM
    auto* const light = state.power->light();
    if (light != nullptr &&
        light->drive(index_of(shutter), duty, frequency) == platform::PwmResult::success)
        return true;
#endif
    AddLog(LogLevel::error, "SHT: Shutter%u PWM failed", number(shutter));
    return false;
}

[[nodiscard]] bool drive_servo(const Shutter& shutter) {
#if USE_PWM
    const std::uint32_t duty = servo_duty(shutter.config, shutter.motion, shutter.real);
    const auto* const light = state.power->light();
    const std::uint32_t range = light == nullptr ? 1023U : light->range();
    return drive(shutter,
        static_cast<std::uint16_t>(std::min<std::uint32_t>(duty, range) * 65535U / range), 0U);
#else
    return drive(shutter, 0U, 0U);
#endif
}

[[nodiscard]] std::uint32_t pulses(const Shutter& shutter) {
    std::uint32_t value = 0U;
#if USE_COUNTER
    (void)counter::read(index_of(shutter), value);
#else
    (void)shutter;
#endif
    return value;
}

void clear_pulses(const Shutter& shutter) {
#if USE_COUNTER
    std::uint32_t value = 0U;
    (void)counter::write(index_of(shutter), false, value);
#else
    (void)shutter;
#endif
}

void berry_event(const Shutter& shutter, const bool moved) {
#if USE_BERRY_DRIVERS
    queue_berry_driver_event(BerryDriverHook::shutter,
        static_cast<std::uint32_t>(
            shown(shutter, to_percent(shutter.config, shutter.motion, shutter.real)))
                << 8U |
            index_of(shutter),
        moved ? BerryDriverWord::moved : BerryDriverWord::moving);
#else
    (void)shutter;
    (void)moved;
#endif
}

/** @brief Calculates the position and slat angle of a running shutter. */
void refresh(Shutter& shutter) {
    if (shutter.motor == 0)
        return;
    if (time_based()) {
        const auto elapsed = clock() - shutter.started;
        if (has_tilt(shutter))
            shutter.tilt = timed_tilt(shutter.config, shutter.tilt_start, shutter.motor, elapsed);
        shutter.real = timed_position(shutter.config, shutter.motion, shutter.start, shutter.motor,
            elapsed, shutter.tilt_steps);
    } else if (state.mode == Mode::counter) {
        const auto before = shutter.real;
        shutter.real =
            counted_position(shutter.motion, shutter.start, shutter.motor, pulses(shutter));
        if (shutter.real != before || shutter.ramp.velocity == 0)
            shutter.started = clock();
    }
}

[[nodiscard]] bool needs_move(const Shutter& shutter) {
    return std::abs(shutter.target - shutter.real) > shutter.motion.minimum_move;
}

[[nodiscard]] bool needs_tilt(const Shutter& shutter) {
    return has_tilt(shutter) &&
           std::abs(shutter.tilt_target - shutter.tilt) > shutter.motion.minimum_tilt;
}

/** @brief Whether Blink or a failed stop drives a motor that should stand still.
 * Not for pulse motors and garage doors, where the next direction follows from the switching so
 * far.
 */
[[nodiscard]] bool motor_driven(const Shutter& shutter) {
    return !shutter.pulse && state.mode != Mode::garage &&
           (energized(motor_relay(shutter, 1)) || energized(motor_relay(shutter, -1)));
}

/** @brief Switches off each relay that drives the motor and notes the time.
 * @return false when a relay failed, so the motor may still run.
 */
[[nodiscard]] bool cut_motor(Shutter& shutter) {
    bool off = true;
    for (auto relay = motor_relay(shutter, 1); relay <= motor_relay(shutter, -1); ++relay) {
        if (!energized(relay))
            continue;
        off = switch_relay(relay, false) && off;
        shutter.stopped = clock();
    }
    return off;
}

/** @brief Switches the motor off, or sends the pulse that stops it.
 * @param pulse False when somebody else already sent that pulse.
 */
void switch_off(Shutter& shutter, const bool pulse) {
    const auto first = shutter.config.relay;
    if (!shutter.pulse && state.mode == Mode::garage) {
        if (relay_on(first))
            (void)switch_relay(first, false);
    } else if (!shutter.pulse) {
        // The motor relay goes first, so the direction relay never switches a load.
        const auto second = static_cast<std::uint8_t>(first + 1U);
        if (cut_motor(shutter) && uses_direction_relay() && energized(second))
            (void)switch_relay(second, false);
    } else {
        const auto motor = motor_relay(shutter, shutter.motor);
        if (pulse && shutter.motor != 0)
            (void)switch_relay((shutter.config.options & kStopRelay) != 0U
                                   ? static_cast<std::uint8_t>(first + 2U)
                                   : motor,
                true);
        const auto second = static_cast<std::uint8_t>(first + 1U);
        if (state.mode != Mode::garage && second != motor && relay_on(second))
            (void)switch_relay(second, false);
    }
    if (state.mode == Mode::counter)
        (void)drive(shutter, 0U, 0U);
}

[[nodiscard]] bool pursue(Shutter& shutter);

/** @brief Reports the end of a move in which the motor ran, and starts the SaveData delay once the
 * last shutter stands still. A position that did not change is not written again.
 */
void rest(Shutter& shutter) {
    if (shutter.ran) {
        shutter.ran = false;
        shutter.arrived = true;
        berry_event(shutter, true);
        AddLog(LogLevel::debug, "SHT: Shutter%u stopped at %u%%", number(shutter),
            unsigned(shutter.config.position));
    }
    if (!moving())
        state.save_countdown = state.settings->save_data_seconds();
}

/** @brief Ends a move while the motor stands still; it may have run before, as in a reversal. */
void cancel(Shutter& shutter) {
    if (shutter.phase == Phase::direction_relay)
        switch_off(shutter, false);
    shutter.phase = Phase::idle;
    shutter.direction = 0;
    shutter.target = shutter.real;
    shutter.tilt_target = shutter.tilt;
    shutter.tilt_moving = false;
    shutter.report = true;
    rest(shutter);
}

/** @brief Switches the motor off and settles the position. */
void complete(Shutter& shutter, const After after, const bool pulse = true) {
    switch_off(shutter, pulse);
    refresh(shutter); // Counts the time that switching took.
    shutter.stopped = clock();
    shutter.real = std::clamp<std::int32_t>(shutter.real, 0, shutter.motion.open_max);
    if (shutter.motor != 0)
        shutter.last_direction = shutter.motor;
    shutter.motor = 0;
    shutter.ramp = {};
    shutter.phase = Phase::idle;
    shutter.config.position = to_percent(shutter.config, shutter.motion, shutter.real);
    shutter.config.tilt_position = shutter.tilt;
    if (after == After::proceed) {
        if (shutter.restart) {
            shutter.restart = false;
            if (pursue(shutter))
                return;
        }
        shutter.target = shutter.real;
        // Slats that turned while the shutter moved go back to their angle, once.
        if (!shutter.tilt_moving && pursue(shutter)) {
            shutter.report = true;
            return;
        }
    }
    shutter.restart = false;
    shutter.direction = 0;
    shutter.target = shutter.real;
    shutter.tilt_target = shutter.tilt;
    shutter.tilt_moving = false;
    shutter.report = true;
    rest(shutter);
}

/** @brief Speed at which a ramp ends and the motor may be switched off. */
[[nodiscard]] std::int32_t stop_velocity(const Shutter& shutter) {
    return ramp_change(shutter.config, shutter.motion, shutter.motor) * 22 / 10;
}

/** @brief Stops a stepper at once, or lets it make the pulses that are left. */
void settle(Shutter& shutter) {
    if (state.mode == Mode::counter &&
        pulses_to(shutter.motion, shutter.start, shutter.target, shutter.motor) >
            static_cast<std::int32_t>(pulses(shutter))) {
        shutter.phase = Phase::settling;
        return;
    }
    complete(shutter, After::proceed);
}

/** @brief Starts to stop a running motor; a fast stepper or servo slows down first. */
void begin_stop(Shutter& shutter) {
    if (time_based()) {
        complete(shutter, After::proceed);
        return;
    }
    if (shutter.ramp.velocity > stop_velocity(shutter) &&
        shutter.ramp.velocity > kMinimumFrequency) {
        shutter.ramp.accelerator = -std::max<std::int32_t>(
            1, ramp_change(shutter.config, shutter.motion, shutter.motor) * 11 / 10);
        shutter.phase = Phase::ramping;
        return;
    }
    settle(shutter);
}

/** @brief The motor runs from now on. */
void run(Shutter& shutter) {
    shutter.start = shutter.real;
    shutter.started = shutter.phase_at = clock();
    shutter.motor = shutter.direction;
    shutter.phase = Phase::running;
    shutter.ran = true;
    berry_event(shutter, false);
    AddLog(LogLevel::debug, "SHT: Shutter%u %s from %u%% to %u%%", number(shutter),
        shutter.motor > 0 ? "opens" : "closes",
        unsigned(to_percent(shutter.config, shutter.motion, shutter.real)),
        unsigned(to_percent(shutter.config, shutter.motion, shutter.target)));
}

/** @brief Switches the motor relay on and starts to count. */
void power_up(Shutter& shutter) {
    const bool on = switch_relay(motor_relay(shutter, shutter.direction), true);
    run(shutter);
    if (!on)
        complete(shutter, After::halt);
}

/** @brief Starts one extra garage door pulse; it moves the door the wrong way for a moment. */
void begin_extra_pulse(Shutter& shutter) {
    (void)switch_relay(shutter.config.relay, true);
    shutter.phase = Phase::garage_on;
    shutter.phase_at = clock();
}

/** @brief Prepares a start once the motor stood still long enough. */
void energize(Shutter& shutter) {
    if (has_tilt(shutter)) {
        shutter.tilt = std::clamp<std::int32_t>(
            shutter.tilt, shutter.config.tilt[kTiltMinimum], shutter.config.tilt[kTiltMaximum]);
        shutter.tilt_steps =
            static_cast<std::int16_t>(tilt_steps(shutter.config, shutter.tilt, shutter.direction));
    } else {
        shutter.tilt_steps = 0;
    }
    shutter.tilt_start = shutter.tilt;
    shutter.ramp = {0, ramp_change(shutter.config, shutter.motion, 1)};
    if (state.mode == Mode::counter) {
        (void)drive(shutter, 0U, 0U);
        clear_pulses(shutter);
    }
    if (uses_direction_relay()) {
        if (!switch_relay(
                static_cast<std::uint8_t>(shutter.config.relay + 1U), shutter.direction < 0)) {
            cancel(shutter);
            return;
        }
        shutter.phase = Phase::direction_relay;
        shutter.phase_at = clock();
        return;
    }
    if (state.mode == Mode::garage) {
        if (shutter.direction == shutter.last_direction) {
            // The door would go the other way. One run and stop in between corrects that: one
            // switched period, or a start and a stop pulse.
            shutter.extra_pulses = shutter.pulse ? 2U : 1U;
            begin_extra_pulse(shutter);
            return;
        }
        power_up(shutter);
        return;
    }
    // Both relays of one motor are never on together, whatever Interlock is set to. Only a pulse
    // motor can get here with the opposite one on.
    const auto opposite = motor_relay(shutter, static_cast<std::int8_t>(-shutter.direction));
    if (energized(opposite) && !switch_relay(opposite, false)) {
        cancel(shutter);
        return;
    }
    power_up(shutter);
}

/** @brief One 50 ms step of a speed ramp.
 * A late call makes one step, not several: a motor cannot catch up on a ramp it missed.
 */
void step(Shutter& shutter) {
    const auto now = clock();
    if (now - shutter.phase_at < static_cast<std::uint32_t>(kStepMilliseconds))
        return;
    shutter.phase_at = now;
    if (shutter.phase == Phase::running)
        plan_ramp(shutter.config, shutter.motion, shutter.real, shutter.target, shutter.motor,
            shutter.ramp);
    if (state.mode == Mode::counter && shutter.ramp.accelerator == 0)
        return;
    step_ramp(shutter.config, shutter.motion, state.mode, shutter.motor, shutter.ramp);
    bool driven = false;
    if (state.mode == Mode::counter) {
        driven = drive(shutter, 32768U, static_cast<std::uint32_t>(shutter.ramp.velocity));
    } else {
        shutter.real = std::clamp<std::int32_t>(
            shutter.real + shutter.motor * shutter.ramp.velocity, 0, shutter.motion.open_max);
        driven = drive_servo(shutter);
    }
    if (!driven)
        complete(shutter, After::halt);
}

[[nodiscard]] bool arrived(const Shutter& shutter) {
    if (shutter.tilt_moving)
        return shutter.tilt * shutter.motor >= shutter.tilt_target * shutter.motor;
    if (shutter.real * shutter.motor >= shutter.target * shutter.motor)
        return true;
    if (state.mode == Mode::pwm_value && // The servo has reached an end; no end stop follows it.
        shutter.real == (shutter.motor > 0 ? shutter.motion.open_max : 0))
        return true;
    return state.mode == Mode::counter && shutter.ramp.accelerator < 0 &&
           shutter.ramp.velocity + shutter.ramp.accelerator < kMinimumFrequency;
}

/** @brief Whether somebody switched the motor relay off: FORCE_OFF, or Interlock for a relay
 * outside this driver. Blink counts too: on the motor relay it falsifies the position, on the other
 * one it would reverse the motor.
 */
[[nodiscard]] bool lost_relay(const Shutter& shutter) {
    if (shutter.pulse)
        return false;
    const auto motor = motor_relay(shutter, shutter.motor);
    const auto other = static_cast<std::uint8_t>(2U * shutter.config.relay + 1U - motor);
    bool on = true;
    return (state.power->state(motor, on) && !on) ||
           (state.mode != Mode::garage &&
               (state.power->blinking(motor) || state.power->blinking(other)));
}

/** @brief Whether the pulses of a stepper no longer come back to its counter. */
[[nodiscard]] bool stalled(const Shutter& shutter) {
    return state.mode == Mode::counter && clock() - shutter.started >= kPulseTimeoutMilliseconds;
}

/** @brief Runs the state machine of one shutter as far as it goes now. */
void advance(Shutter& shutter) {
    if (shutter.motor != 0) {
        refresh(shutter);
        if (stalled(shutter)) {
            AddLog(LogLevel::error, "SHT: Shutter%u gets no pulses on its counter. Stopped",
                number(shutter));
            complete(shutter, After::halt);
            return;
        }
        if (lost_relay(shutter)) {
            complete(shutter, After::halt);
            return;
        }
    } else if ((shutter.phase == Phase::waiting || shutter.phase == Phase::direction_relay) &&
               motor_driven(shutter)) {
        // The motor has to stand still before its direction changes, so the pause starts again.
        shutter.phase = Phase::waiting;
        if (!cut_motor(shutter))
            cancel(shutter);
        return;
    } else if (shutter.phase == Phase::direction_relay && !shutter.pulse &&
               state.power->blinking(static_cast<std::uint8_t>(shutter.config.relay + 1U))) {
        shutter.phase = Phase::waiting; // Set the direction again.
    }
    switch (shutter.phase) {
    case Phase::idle:
        return;
    case Phase::waiting:
        if (clock() - shutter.stopped >= state.motor_stop)
            energize(shutter);
        return;
    case Phase::direction_relay:
        if (clock() - shutter.phase_at >= kRelayOperationMilliseconds)
            power_up(shutter);
        return;
    case Phase::garage_on:
        if (clock() - shutter.phase_at >= state.motor_stop) {
            (void)switch_relay(shutter.config.relay, false);
            shutter.phase = Phase::garage_off;
            shutter.phase_at = clock();
        }
        return;
    case Phase::garage_off:
        if (clock() - shutter.phase_at < state.motor_stop)
            return;
        if (--shutter.extra_pulses != 0U) {
            begin_extra_pulse(shutter);
            return;
        }
        shutter.last_direction = static_cast<std::int8_t>(-shutter.last_direction);
        shutter.stopped = shutter.phase_at;
        shutter.phase = Phase::idle;
        if (shutter.direction != 0) { // Not stopped, but perhaps reversed meanwhile.
            shutter.phase = Phase::waiting;
            energize(shutter);
        } else {
            rest(shutter);
        }
        return;
    case Phase::running:
        if (!time_based()) {
            step(shutter);
            if (shutter.phase != Phase::running)
                return;
        }
        if (arrived(shutter))
            begin_stop(shutter);
        return;
    case Phase::ramping:
        step(shutter);
        if (shutter.phase == Phase::ramping && (shutter.ramp.velocity <= stop_velocity(shutter) ||
                                                   shutter.ramp.velocity <= kMinimumFrequency))
            settle(shutter);
        return;
    case Phase::settling:
        settle(shutter);
        return;
    }
}

/** @brief Heads for the target position, or for the slat angle when the position is reached.
 * @return false when neither needs the motor.
 */
bool pursue(Shutter& shutter) {
    const bool moves = needs_move(shutter);
    if (!moves && !needs_tilt(shutter))
        return false;
    shutter.tilt_moving = !moves;
    const std::int8_t direction = moves ? (shutter.real < shutter.target ? 1 : -1)
                                        : (shutter.tilt < shutter.tilt_target ? 1 : -1);
    if (shutter.motor != 0) {
        const bool stopping = shutter.phase != Phase::running;
        shutter.direction = direction;
        if (stopping || shutter.motor != direction) {
            shutter.restart = true;
            if (!stopping)
                begin_stop(shutter);
        }
        return true;
    }
    const bool turned = shutter.direction != direction;
    shutter.direction = direction;
    if (shutter.phase == Phase::idle || (shutter.phase == Phase::direction_relay && turned))
        shutter.phase = Phase::waiting;
    if (shutter.phase == Phase::waiting)
        advance(shutter);
    return true;
}

/** @brief Stops one shutter at once, without a ramp or a move after it. */
void halt(Shutter& shutter) {
    if (shutter.phase == Phase::idle)
        return;
    if (shutter.motor != 0) {
        refresh(shutter);
        complete(shutter, After::halt);
        return;
    }
    if (shutter.phase == Phase::garage_on)
        (void)switch_relay(shutter.config.relay, false);
    cancel(shutter);
}

/** @brief The mode Tasmota chooses when none is set. */
[[nodiscard]] Mode automatic_mode(const bool interlocked) {
    if (interlocked)
        return Mode::time;
#if USE_COUNTER && USE_PWM
    std::uint32_t value{};
    const auto* const light = state.power->light();
    if (light != nullptr && light->outputs().configured(0U) && counter::read(0U, value))
        return Mode::counter;
#endif
    return state.mode == Mode::undefined ? Mode::up_down : Mode::time;
}

/** @brief Whether the pins that a stepper or servo needs are configured. */
[[nodiscard]] bool pins_present(const std::uint8_t index) {
    if (time_based())
        return true;
#if USE_PWM
    const auto* const light = state.power->light();
    if (light == nullptr || !light->outputs().configured(index))
        return false;
#if USE_COUNTER
    std::uint32_t value{};
    return state.mode != Mode::counter || counter::read(index, value);
#else
    return state.mode != Mode::counter;
#endif
#else
    (void)index;
    return false;
#endif
}

[[nodiscard]] Shutter* at(const std::uint8_t index) {
    return index < state.present ? &state.shutters[index] : nullptr;
}

/** @brief Limits an angle to the range of ShutterTiltConfig. */
[[nodiscard]] std::int8_t clamp_tilt(const Config& config, const std::int32_t angle) {
    const std::int32_t low = config.tilt[kTiltMinimum];
    return static_cast<std::int8_t>(std::clamp<std::int32_t>(
        angle, low, std::max<std::int32_t>(low, config.tilt[kTiltMaximum])));
}

/** @brief Collects one message in a caller-owned buffer. */
class Text final {
  public:
    Text(char* const data, const std::size_t capacity) : data_(data), capacity_(capacity) {}

    template <std::size_t Capacity>
    explicit Text(std::array<char, Capacity>& data) : Text(data.data(), Capacity) {}

    [[nodiscard]] CommandOutput output() { return {append, this}; }

    [[nodiscard]] std::string_view view() const { return {data_, size_}; }

  private:
    static bool append(void* const context, const std::string_view text) {
        auto& self = *static_cast<Text*>(context);
        if (text.size() > self.capacity_ - self.size_)
            return false;
        std::copy(text.begin(), text.end(), self.data_ + self.size_);
        self.size_ += text.size();
        return true;
    }

    char* data_;
    std::size_t capacity_;
    std::size_t size_{};
};

/** @brief Sends all shutters in one message, as Tasmota does each second of a move.
 * @return false when the sender keeps it for later.
 */
[[nodiscard]] bool publish_all(const Sender sender, void* const context) {
    // Sixteen shutters do not fit in one message; those that stand still are left out then.
    const bool all = state.present < kMaximumShutters;
    const auto capacity =
        std::min<std::size_t>(kMaximumCommandResponseLength, state.present * kPositionSize + 2U);
    const std::unique_ptr<char[]> buffer{new (std::nothrow) char[capacity]};
    if (!buffer) {
        AddLog(LogLevel::error, "SHT: Out of memory");
        return true;
    }
    Text text(buffer.get(), capacity);
    auto output = text.output();
    bool complete = output.write("{");
    bool comma = false;
    for (std::uint8_t i = 0U; i < state.present && complete; ++i) {
        if (!all && state.shutters[i].direction == 0)
            continue;
        complete = (!comma || output.write(",")) && write_position(output, i);
        comma = true;
    }
    return !complete || !output.write("}") ||
           sender(context, Topic::result, "SHUTTER", text.view());
}
} // namespace

bool mode_supported(const Mode mode) {
    switch (mode) {
    case Mode::undefined:
    case Mode::time:
    case Mode::up_down:
    case Mode::garage:
    case Mode::autoconfigure:
        return true;
    case Mode::counter:
        return USE_COUNTER && USE_PWM;
    case Mode::pwm_value:
        return USE_PWM;
    }
    return false;
}

std::uint8_t shown(const Shutter& shutter, const std::uint8_t percent) {
    return (shutter.config.options & kInvert) != 0U ? static_cast<std::uint8_t>(100U - percent)
                                                    : percent;
}

std::uint8_t percent_now(Shutter& shutter) {
    refresh(shutter);
    return to_percent(shutter.config, shutter.motion, shutter.real);
}

void halt_all() {
    for (std::uint8_t i = 0U; i < state.present; ++i)
        halt(state.shutters[i]);
}

void initialize_shutters() {
    halt_all();
    state.present = 0U;
    if (!state.ready)
        return;
    const auto& pulse_times = state.settings->power_settings().pulse_times;
    if (state.motor_stop == 0U || state.motor_stop > 5000U)
        state.motor_stop = 500U;
    if (state.frequency == 0U) // Only a stored one; the speeds are divided by it.
        state.frequency = 1000U;
    std::uint64_t mask = 0U;
    bool usable = true;
    for (std::uint8_t i = 0U; i < state.stored_shutters && usable; ++i) {
        auto& shutter = state.shutters[i];
        auto& config = shutter.config;
        if (config.relay == 0U || config.relay > 32U)
            break;
        if (state.mode == Mode::counter && i >= 4U) // There are four counters.
            break;
        mask |= std::uint64_t{3U} << (config.relay - 1U);
        const bool interlocked = state.power->interlocked(static_cast<std::uint32_t>(mask));
        if (i == 0U && (state.mode == Mode::undefined || state.mode == Mode::autoconfigure))
            state.mode = automatic_mode(interlocked);
        shutter.pulse = pulse_times[config.relay - 1U] != 0U ||
                        (config.relay < pulse_times.size() && pulse_times[config.relay] != 0U);
        shutter.motion = derive(config, state.mode, state.frequency);
        shutter.real = std::min<std::int32_t>(
            shutter.motion.open_max, to_real(config, shutter.motion, config.position));
        shutter.start = shutter.target = shutter.real;
        shutter.tilt = shutter.tilt_target = clamp_tilt(config, config.tilt_position);
        shutter.last_direction = config.position > 50U ? 1 : -1;
        shutter.both_buttons = false;
        if (state.mode == Mode::time && !interlocked) {
            AddLog(LogLevel::error,
                "SHT: Shutter%u relays are not in an Interlock group. Shutters disabled",
                unsigned(i + 1U));
            usable = false;
        } else if (!pins_present(i)) {
            AddLog(LogLevel::error, "SHT: Shutter%u has no %s pin. Shutters disabled",
                unsigned(i + 1U), state.mode == Mode::counter ? "PWM or Counter" : "PWM");
            usable = false;
        } else {
            state.present = static_cast<std::uint8_t>(i + 1U);
        }
    }
    if (!usable)
        state.present = 0U;
    state.power->reserve_shutter_relays(
        state.present != 0U ? static_cast<std::uint32_t>(mask) : 0U);
    for (std::uint8_t i = 0U; i < state.present; ++i) {
        auto& shutter = state.shutters[i];
        // A relay that was on before runs its motor without a move. The motor relay goes first.
        const auto first = shutter.config.relay;
        for (const auto relay : {first, static_cast<std::uint8_t>(first + 1U)}) {
            if (!energized(relay))
                continue;
            (void)switch_relay(relay, false);
            shutter.stopped = clock();
        }
        if (state.mode == Mode::pwm_value)
            (void)drive_servo(shutter);
    }
    if (state.present != 0U)
        AddLog(LogLevel::info, "SHT: %u shutters, ShutterMode %u", unsigned(state.present),
            unsigned(state.mode));
}

void request(Shutter& shutter, const std::int32_t percent, const std::int16_t tilt) {
    const auto present = percent_now(shutter);
    const auto wanted =
        percent == kNoPercent ? std::int32_t{present} : std::clamp<std::int32_t>(percent, 0, 100);
    const auto& config = shutter.config;
    if (wanted == 0 && present > 0U)
        shutter.tilt_target = clamp_tilt(config, config.tilt[kTiltClosed]);
    if (wanted == 100 && present < 100U)
        shutter.tilt_target = clamp_tilt(config, config.tilt[kTiltOpen]);
    if (tilt != kNoTilt)
        shutter.tilt_target = clamp_tilt(config, tilt);
    if (percent != kNoPercent)
        shutter.target = std::min<std::int32_t>(
            to_real(config, shutter.motion, wanted), shutter.motion.open_max);
    if (!needs_move(shutter) && !needs_tilt(shutter)) {
        if (shutter.motor == 0 && shutter.direction != 0) {
            if (shutter.phase == Phase::garage_on || shutter.phase == Phase::garage_off)
                shutter.direction = 0;
            else
                cancel(shutter);
        }
        return; // A running motor stops on the next pass.
    }
    if (percent != kNoPercent && state.mode != Mode::pwm_value) {
        if (wanted == 100 && (config.options & kOpenEndStop) != 0U &&
            shutter.real < shutter.motion.open_max)
            shutter.target += kEndStopWay;
        if (wanted == 0 && (config.options & kCloseEndStop) != 0U && shutter.real > 0)
            shutter.target -= kEndStopWay;
    }
    (void)pursue(shutter);
}

void toggle(Shutter& shutter, const bool by_direction) {
    const auto direction = shutter.direction != 0 ? shutter.direction : shutter.last_direction;
    const bool close = by_direction ? direction > 0 : percent_now(shutter) > 50U;
    request(shutter, close ? 0 : 100, kNoTilt);
}

void stop(Shutter& shutter) {
    if (shutter.phase == Phase::idle)
        return;
    if (shutter.motor == 0) {
        if (shutter.phase == Phase::garage_on || shutter.phase == Phase::garage_off) {
            // The relay cycle runs to its end, so that the next direction stays known.
            shutter.direction = 0;
            shutter.target = shutter.real;
            shutter.tilt_target = shutter.tilt;
            shutter.report = true;
        } else {
            cancel(shutter);
        }
        return;
    }
    refresh(shutter);
    shutter.restart = false;
    shutter.direction = shutter.motor;
    shutter.target = shutter.real;
    if (shutter.tilt_moving)
        shutter.tilt_target = shutter.tilt;
    if (shutter.phase == Phase::running)
        begin_stop(shutter);
}

void prepare(Settings& settings, PowerService& power) {
    state.settings = &settings;
    state.power = &power;
    std::uint8_t option = 0U;
    (void)settings.option(80U, option);
    state.enabled = option != 0U;
    if (!state.enabled)
        return;
    (void)load_settings();
    state.loaded = true;
    std::uint64_t mask = 0U;
    for (std::uint8_t i = 0U; i < state.stored_shutters; ++i) {
        const auto relay = state.shutters[i].config.relay;
        if (relay == 0U || relay > 32U)
            break;
        mask |= std::uint64_t{3U} << (relay - 1U);
    }
    power.reserve_shutter_relays(static_cast<std::uint32_t>(mask));
}

void start() {
    state.ready = true;
    if (state.enabled)
        initialize_shutters();
}

void enable(const bool enabled) {
    if (enabled == state.enabled)
        return;
    if (!enabled) {
        stop_and_save();
        state.shutters.reset();
        state.buttons.reset();
        state.stored_shutters = state.stored_buttons = state.present = 0U;
        state.broadcast_shutters = 0U;
        state.button_shutter = 0U;
        state.mode = Mode::undefined;
        state.motor_stop = 500U;
        state.frequency = 1000U;
        state.loaded = false;
        state.power->reserve_shutter_relays(0U);
    }
    state.enabled = enabled;
}

void configuration_changed() {
    if (state.enabled && state.loaded)
        initialize_shutters();
}

void stop_and_save() {
    if (!state.enabled || !state.loaded)
        return;
    halt_all();
    state.save_countdown = 0U;
    if (state.stored_shutters != 0U)
        (void)save_settings();
}

void poll() {
    for (std::uint8_t i = 0U; i < state.present; ++i)
        advance(state.shutters[i]);
}

void every_second() {
    if (state.stored_buttons != 0U) {
        // The buttons stop switching relays, so that only the shutter does: SetOption73.
        std::uint8_t decoupled = 1U;
        (void)state.settings->option(73U, decoupled);
        if (decoupled == 0U &&
            std::any_of(state.buttons.get(), state.buttons.get() + state.stored_buttons,
                [](const Button& button) { return button.enabled; }))
            (void)state.settings->set_option(73U, 1U);
    }
    if (moving()) {
        state.report_all = true;
        return;
    }
    if (state.save_countdown != 0U && --state.save_countdown == 0U)
        (void)save_settings();
}

bool enabled() {
    return state.enabled;
}

bool moving() {
    for (std::uint8_t i = 0U; i < state.present; ++i)
        if (state.shutters[i].phase != Phase::idle)
            return true;
    return false;
}

std::uint8_t count() {
    return state.present;
}

bool view(const std::uint8_t index, View& result) {
    auto* const shutter = at(index);
    if (shutter == nullptr)
        return false;
    const auto& config = shutter->config;
    result = {config.relay, config.options, percent_now(*shutter),
        to_percent(config, shutter->motion, shutter->target), shutter->direction, shutter->tilt,
        shutter->tilt_target, config.tilt[kTiltMinimum], config.tilt[kTiltMaximum],
        config.tilt[kTiltOpen], config.tilt[kTiltClosed], has_tilt(*shutter)};
    return true;
}

void move(const std::uint8_t index, const std::uint8_t percent) {
    auto* const shutter = at(index);
    if (shutter == nullptr || (shutter->config.options & kLock) != 0U)
        return;
    request(*shutter, percent, kNoTilt);
    shutter->report = true;
}

void tilt(const std::uint8_t index, const std::int16_t angle) {
    auto* const shutter = at(index);
    if (shutter == nullptr || (shutter->config.options & kLock) != 0U)
        return;
    request(*shutter, kNoPercent, angle);
    shutter->report = true;
}

void stop(const std::uint8_t index) {
    auto* const shutter = at(index);
    if (shutter != nullptr && (shutter->config.options & kLock) == 0U)
        stop(*shutter);
}

bool relay_request(const std::uint8_t instance, const bool on, PowerChangeResult& result) {
    Shutter* found = nullptr;
    for (std::uint8_t i = 0U; i < state.present && found == nullptr; ++i) {
        const auto first = state.shutters[i].config.relay;
        if (instance == first || instance == first + 1U)
            found = &state.shutters[i];
    }
    if (found == nullptr)
        return false;
    auto& shutter = *found;
    const bool second = instance != shutter.config.relay;
    const bool was_on = relay_on(instance);
    result = PowerChangeResult::unchanged;

    if (state.mode == Mode::garage && second) {
        if (was_on != on)
            stop(shutter);
        return false; // This relay has no part in a move.
    }
    if (shutter.pulse) {
        if (!on)
            return false; // Ends a pulse; the motor runs on.
        if (shutter.motor != 0) {
            // This pulse is the one that stops the motor.
            refresh(shutter);
            shutter.restart = false;
            shutter.target = shutter.real;
            complete(shutter, After::proceed, false);
            return false;
        }
    }
    std::int8_t direction = 0;
    if (state.mode == Mode::garage) {
        direction = on ? static_cast<std::int8_t>(-shutter.last_direction) : 0;
    } else if (state.mode == Mode::time) {
        direction = on ? (second ? -1 : 1) : 0;
    } else if (second) {
        // The direction relay: closing when it goes on, opening when a closing motor loses it.
        direction = on ? -1 : (shutter.motor < 0 && was_on ? 1 : 0);
    } else {
        direction = on ? (relay_on(static_cast<std::uint8_t>(instance + 1U)) ? -1 : 1) : 0;
    }
    if (direction == 0) {
        if (was_on || shutter.motor == 0)
            stop(shutter);
    } else if (!was_on || direction != shutter.direction) {
        refresh(shutter);
        shutter.target = direction > 0 ? shutter.motion.open_max : 0;
        if (pursue(shutter))
            shutter.report = true;
        else
            stop(shutter); // Already there.
    }
    if (relay_on(instance) != was_on)
        result = PowerChangeResult::changed;
    if (state.power->blinking(instance)) {
        // No start or stop ended the blink, so Power does, as in Tasmota. A motor that blinks as
        // well goes off first, because its direction may change here.
        const bool off = shutter.motor != 0 || !motor_driven(shutter) || cut_motor(shutter);
        if (!off || state.power->set(instance, PowerAction::blink_stop,
                        PowerOperationSource::shutter) == PowerChangeResult::failed)
            result = PowerChangeResult::failed;
        if (instance <= motor_relay(shutter, -1))
            shutter.stopped = clock(); // The motor may have run until now.
    }
    return true;
}

bool write_position(CommandOutput& output, const std::uint8_t index) {
    auto& shutter = state.shutters[index];
    const auto position = shown(shutter, percent_now(shutter));
    const auto target = shown(shutter, to_percent(shutter.config, shutter.motion, shutter.target));
    return output.format("\"Shutter%u\":{\"Position\":%u,\"Direction\":%d,\"Target\":%u,"
                         "\"Tilt\":%d}",
        index + 1U, unsigned(position), int(shutter.direction), unsigned(target),
        int(shutter.tilt));
}

bool write_sensor_fields(CommandOutput& output, bool comma, const std::size_t room) {
    const auto start = output.size();
    for (std::uint8_t i = 0U; i < state.present; ++i) {
        if (output.size() - start + kPositionSize > room)
            return true;
        if ((comma && !output.write(",")) || !write_position(output, i))
            return false;
        comma = true;
    }
    return true;
}

bool write_status(CommandOutput& output) {
    if (!output.write("{"))
        return false;
    for (std::uint8_t i = 0U; i < state.stored_shutters; ++i) {
        const auto& config = state.shutters[i].config;
        if (config.relay == 0U)
            break;
        std::array<char, 7> options{};
        for (std::size_t bit = 0U; bit < 6U; ++bit)
            options[bit] = (config.options & (32U >> bit)) != 0U ? '1' : '0';
        const auto& factor = config.calibration;
        const auto& tilt = config.tilt;
        if (!output.format("%s\"SHT%u\":{\"Relay1\":%u,\"Relay2\":%u,\"Open\":%u,\"Close\":%u,"
                           "\"50perc\":%u,\"Delay\":%d,\"Opt\":\"%s\",",
                i != 0U ? "," : "", unsigned(i), unsigned(config.relay), config.relay + 1U,
                unsigned(config.open_time), unsigned(config.close_time), unsigned(config.halfway),
                int(config.motor_delay), options.data()) ||
            !output.format("\"Calib\":[%d,%d,%d,%d,%d],\"Mode\":\"%u\","
                           "\"TiltConfig\":[%d,%d,%d,%d,%d]}",
                int(factor[0]), int(factor[1]), int(factor[2]), int(factor[3]), int(factor[4]),
                unsigned(state.mode), int(tilt[0]), int(tilt[1]), int(tilt[2]), int(tilt[3]),
                int(tilt[4])))
            return false;
    }
    return output.write("}");
}

void report_positions() {
    for (std::uint8_t i = 0U; i < state.present; ++i)
        state.shutters[i].arrived = true;
}

void publish(const Sender sender, void* const context) {
    if (state.report_all) {
        if (!publish_all(sender, context))
            return;
        state.report_all = false;
    }
    std::array<char, 24> name{};
    for (std::uint8_t i = 0U; i < state.present; ++i) {
        auto& shutter = state.shutters[i];
        if (!shutter.arrived && !shutter.report)
            continue;
        std::array<char, 80> buffer{};
        if (shutter.arrived) {
            Text text(buffer);
            (void)text.output().format("%u", unsigned(shown(shutter, percent_now(shutter))));
            (void)std::snprintf(name.data(), name.size(), "SHUTTER%u", i + 1U);
            if (!sender(context, Topic::state, name.data(), text.view()))
                return;
            shutter.arrived = false;
        }
        if (shutter.report) {
            Text text(buffer);
            auto output = text.output();
            if (output.write("{") && write_position(output, i) && output.write("}") &&
                !sender(context, Topic::result, "SHUTTER", text.view()))
                return;
            shutter.report = false;
        }
    }
    std::array<char, 40> buffer{};
    if (state.button_shutter != 0U) {
        Text text(buffer);
        (void)text.output().format("{\"Shutter%u\":{\"Button%u\":%u}}",
            unsigned(state.button_shutter), unsigned(state.button_number),
            unsigned(state.button_count));
        if (!sender(context, Topic::result, "SHUTTER", text.view()))
            return;
        state.button_shutter = 0U;
    }
    for (std::uint8_t i = 0U; state.broadcast_shutters != 0U; ++i) {
        if ((state.broadcast_shutters & (1U << i)) == 0U)
            continue;
        Text text(buffer);
        (void)text.output().format("%u", unsigned(state.broadcast_position));
        (void)std::snprintf(name.data(), name.size(), "ShutterPosition%u", i + 1U);
        if (!sender(context, Topic::group, name.data(), text.view()))
            return;
        state.broadcast_shutters &= static_cast<std::uint16_t>(~(1U << i));
    }
}

} // namespace newmota::shutter
