/*
  pwm.cpp - Armino PWM adapter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file pwm.cpp
 * @brief PWM on the six timers of the BK7258.
 *
 * The chip has two PWM units with three timers each. A timer drives two pads, and in the SDK's
 * driver both take their duty from the same compare register
 * (ap/middleware/driver/pwm/v1px/pwm_driver.c, pwm_set_channel_config), so each timer serves one
 * output here, on either of its pads. The SDK driver has no lock; only the Newmota task calls it.
 */

#include "newmota/platform/pwm_detail.h"
#include "pwm_timing.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <new>

extern "C" {
#include <driver/pwm.h>
}

namespace newmota::platform::detail {
namespace {

/** @brief The pad of each SDK channel, GPIO_PWM_MAP_TABLE in the SDK's soc/gpio_map.h. */
constexpr std::uint8_t kPads[] = {18U, 19U, 8U, 9U, 24U, 25U, 32U, 33U, 34U, 35U, 36U, 37U};
constexpr std::size_t kTimerCount = std::size(kPads) / 2U;

struct NativeOutput {
    bool used{};
    bool quarantined{};
    std::uint8_t channel{};
    PwmHandle handle{};
    bool inverted{};
    std::uint32_t period{};
    std::uint16_t duty{};
};

struct PlanEntry {
    std::uint8_t channel{};
    PwmRequest request{};
    PwmHandle handle{};
    std::uint32_t period{};
};

struct NativePlan {
    PwmPlanToken token{};
    bool reconfiguration{};
    std::size_t count{};
    PlanEntry entries[kTimerCount]{};
};

bool driver_ready{};
NativeOutput g_outputs[kTimerCount]{};
// Exists from prepare until activation or discard.
std::unique_ptr<NativePlan> g_plan;

[[nodiscard]] bool same_handle(const PwmHandle left, const PwmHandle right) {
    return left.slot == right.slot && left.generation == right.generation;
}

[[nodiscard]] bool channel_for_pin(const PinId pin, std::uint8_t& channel) {
    const auto* const pad = std::find(std::begin(kPads), std::end(kPads), pin.value());
    channel = static_cast<std::uint8_t>(pad - std::begin(kPads));
    return pad != std::end(kPads);
}

[[nodiscard]] std::uint16_t failure_domain(const std::uint8_t channel) {
    return static_cast<std::uint16_t>(channel / 2U + 1U);
}

[[nodiscard]] NativeOutput* output_for_handle(const PwmHandle handle) {
    for (auto& output : g_outputs) {
        if (output.used && same_handle(output.handle, handle)) {
            return &output;
        }
    }
    return nullptr;
}

[[nodiscard]] std::uint32_t high_ticks(const NativeOutput& output, const std::uint16_t duty) {
    const auto active = pwm_duty_interval(duty, output.period);
    return output.inverted ? output.period - active : active;
}

/** @brief Changes a started output. The SDK drives 0 % and 100 % as a plain GPIO level. */
[[nodiscard]] bool set_ticks(const NativeOutput& output, const std::uint32_t ticks) {
    pwm_period_duty_config_t config{};
    config.period_cycle = output.period;
    config.duty_cycle = ticks;
    return bk_pwm_set_period_duty(output.channel, &config) == BK_OK;
}

/** @brief Connects the pad to its timer and starts the output. */
[[nodiscard]] bool start(const NativeOutput& output) {
    pwm_init_config_t config{};
    config.period_cycle = output.period;
    config.duty_cycle = high_ticks(output, output.duty);
    return bk_pwm_init(output.channel, &config) == BK_OK && bk_pwm_start(output.channel) == BK_OK;
}

/** @brief Leaves the pad as a GPIO output at its inactive level, with the timer disconnected. */
[[nodiscard]] bool stop(const NativeOutput& output) {
    return set_ticks(output, output.inverted ? output.period : 0U);
}

[[nodiscard]] PwmResult prepare_native(void*, const PwmPlanToken token, const bool reconfiguration,
    const PwmBackendActiveOutput*, std::size_t, const PwmRequest* const requests,
    const PwmHandle* const handles, const std::size_t count, PwmBackendPlanResult* const results) {
    if (!driver_ready) {
        driver_ready = bk_pwm_driver_init() == BK_OK;
        if (!driver_ready) {
            return PwmResult::native_failure;
        }
    }
    g_plan.reset(new (std::nothrow) NativePlan{});
    if (!g_plan) {
        return PwmResult::no_memory;
    }
    g_plan->token = token;
    g_plan->reconfiguration = reconfiguration;
    bool planned[kTimerCount]{};
    for (std::size_t i = 0U; i < count; ++i) {
        results[i] = {};
        std::uint8_t channel = 0U;
        if (!channel_for_pin(requests[i].pin, channel)) {
            results[i].result = PwmResult::unsupported_route;
            continue;
        }
        const auto timer = channel / 2U;
        const auto& output = g_outputs[timer];
        const bool owned = output.used && same_handle(output.handle, handles[i]);
        if (planned[timer] || (output.used && !owned)) {
            // The other pad of this timer is in use.
            results[i].result = PwmResult::resource_unavailable;
            continue;
        }
        if (reconfiguration && !owned) {
            results[i].result = PwmResult::ownership_conflict;
            continue;
        }
        Timing timing{};
        if (!plan_timing(requests[i], timing)) {
            results[i].result = PwmResult::requirements_unsatisfied;
            continue;
        }
        planned[timer] = true;
        g_plan->entries[g_plan->count++] = {channel, requests[i], handles[i], timing.period};
        results[i] = {
            PwmResult::success, {timing.frequency, timing.resolution}, failure_domain(channel)};
    }
    return PwmResult::success;
}

[[nodiscard]] PwmResult activate_native(void*, const PwmPlanToken token, const bool reconfiguration,
    const PwmRequest*, const PwmHandle* const handles, const std::size_t count,
    PwmBackendOperationResult* const results) {
    if (!g_plan || g_plan->token.slot != token.slot ||
        g_plan->token.generation != token.generation ||
        g_plan->reconfiguration != reconfiguration || g_plan->count != count) {
        return PwmResult::stale_plan;
    }
    for (std::size_t i = 0U; i < count; ++i) {
        const auto& entry = g_plan->entries[i];
        const auto domain = failure_domain(entry.channel);
        if (!same_handle(entry.handle, handles[i])) {
            results[i] = {
                PwmApplyState::failed, PwmResult::stale_plan, PwmOutputState::active, domain};
            continue;
        }
        auto& output = g_outputs[entry.channel / 2U];
        const auto duty = reconfiguration ? output.duty : entry.request.initial_duty;
        output = {
            true, false, entry.channel, entry.handle, entry.request.inverted, entry.period, duty};
        const bool applied =
            reconfiguration ? set_ticks(output, high_ticks(output, duty)) : start(output);
        if (applied) {
            results[i] = {
                PwmApplyState::applied, PwmResult::success, PwmOutputState::active, domain};
        } else if (!reconfiguration && stop(output)) {
            output = {};
            results[i] = {
                PwmApplyState::failed, PwmResult::native_failure, PwmOutputState::active, 0U};
        } else {
            output.quarantined = true;
            results[i] = {PwmApplyState::unknown, PwmResult::quarantined,
                PwmOutputState::quarantined, domain};
        }
    }
    g_plan.reset();
    return PwmResult::success;
}

[[nodiscard]] PwmResult write_batch_native(void*, const PwmDutyUpdate* const updates,
    const std::size_t count, PwmBackendOperationResult* const results) {
    for (std::size_t i = 0U; i < count; ++i) {
        auto* const output = output_for_handle(updates[i].handle);
        if (output == nullptr || output->quarantined) {
            results[i] = {
                PwmApplyState::failed, PwmResult::quarantined, PwmOutputState::quarantined, 0U};
            continue;
        }
        const auto domain = failure_domain(output->channel);
        if (!set_ticks(*output, high_ticks(*output, updates[i].duty))) {
            results[i] = {
                PwmApplyState::failed, PwmResult::native_failure, PwmOutputState::active, domain};
            continue;
        }
        output->duty = updates[i].duty;
        results[i] = {PwmApplyState::applied, PwmResult::success, PwmOutputState::active, domain};
    }
    return PwmResult::success;
}

[[nodiscard]] PwmResult release_native(
    void*, const PwmBackendActiveOutput& active, PwmBackendOperationResult& result) {
    auto* const output = output_for_handle(active.handle);
    if (output == nullptr) {
        result = {PwmApplyState::failed, PwmResult::stale_handle, PwmOutputState::active, 0U};
        return PwmResult::success;
    }
    const auto domain = failure_domain(output->channel);
    if (!stop(*output)) {
        output->quarantined = true;
        result = {
            PwmApplyState::unknown, PwmResult::quarantined, PwmOutputState::quarantined, domain};
        return PwmResult::success;
    }
    *output = {};
    result = {PwmApplyState::applied, PwmResult::success, PwmOutputState::active, domain};
    return PwmResult::success;
}

void discard_native(void*) {
    g_plan.reset();
}

const PwmBackendOps kBackend{
    prepare_native, activate_native, write_batch_native, release_native, discard_native};

} // namespace

/** @brief Returns the callbacks of the six-timer PWM backend. */
const PwmBackendOps& pwm_native_backend() {
    return kBackend;
}

/** @brief Provides the retained timer state. */
void* pwm_native_context() {
    return &g_outputs;
}

} // namespace newmota::platform::detail
