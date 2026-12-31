/*
  berry_service.cpp - Berry runtime service for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file berry_service.cpp
 * @brief Owns the persistent VM, native module registration and bounded script execution.
 */
#include "services/berry/berry_service.h"

#include "newmota_features.h"
#include "support/text.h"
#include "services/berry/berry_port.h"
#include "services/berry/newmota_module.h"
#if USE_BERRY_GPIO
#include "services/berry/modules/gpio/gpio_module.h"
#endif
#if USE_BERRY_SPI
#include "services/berry/modules/spi/spi_module.h"
#endif
#if USE_DISPLAY_FONTS
#include "services/berry/modules/font/font_module.h"
#endif
#if USE_BERRY_PIXMAT
#include "services/berry/modules/pixmat/pixmat_module.h"
#endif
#if USE_BERRY_IMAGE
#include "services/berry/modules/img/img_module.h"
#endif
#if USE_BERRY_UDP
#include "services/berry/modules/udp/udp_module.h"
#endif
#if USE_BERRY_TCP
#include "services/berry/modules/tcp/tcp_module.h"
#endif
#if USE_BERRY_WEBCLIENT
#include "services/berry/modules/webclient/webclient_module.h"
#endif
#if USE_MATTER
#include "services/matter/berry/matter_module.h"
#endif
#if USE_DISPLAY
#include "services/berry/modules/display/display_module.h"
#endif
#if defined(USE_LVGL) && USE_LVGL
#include "services/berry/modules/lvgl/lvgl_runtime.h"
#endif
#if USE_TIMERS
#include "services/timers/timer_service.h"
#endif
#if defined(USE_BERRY_PERSIST) && USE_BERRY_PERSIST
#include "services/berry/modules/persist/persist_module.h"
#endif
#if USE_BERRY_LED_STRIP
#include "services/berry/modules/led_strip/led_strip_module.h"
#endif
#if USE_SERIAL
#include "services/berry/modules/serial/serial_module.h"
#endif
#if USE_BERRY_ENERGY_API
#include "services/berry/modules/energy/energy_module.h"
#endif
#if USE_I2C
#include "services/berry/modules/wire/wire_module.h"
#endif
#if USE_BERRY_AUDIO
#include "services/berry/modules/audio/audio_module.h"
#endif
#if USE_BERRY_TF_LITE
#include "services/berry/modules/tfl/tfl_module.h"
#endif
#if USE_CAMERA
#include "services/berry/modules/cam/cam_module.h"
#endif
#if USE_BLE
#include "services/berry/modules/ble/ble_module.h"
#endif
#if USE_BERRY_DRIVERS
#include "services/berry/modules/newmota/commands.h"
#include "services/berry/modules/newmota/drivers.h"
#endif
#if USE_BERRY_EXTENSIONS
#include "services/berry/extensions.h"
#endif
#if USE_MQTT
#include "services/mqtt/berry/mqtt_module.h"
#endif
#if USE_PWM || USE_WS2812
#include "services/light/berry/light_module.h"
#endif

#include "newmota/log.h"
#include "newmota/platform/platform.h"
#if USE_WEB_CONSOLE
#include "newmota/console_history.h"
#endif
#if USE_WEB
#include "services/web/berry/widget_module.h"
#endif
#if USE_BERRY_SENSOR
#include "services/berry/modules/sensor/sensor_module.h"
#endif

extern "C" {
#include "be_vm.h"
#include "berry.h"
}
#if USE_BERRY_EXTENSIONS
extern "C" {
#include "be_gc.h"
}
extern "C" const bclass be_class_Extensions;
#endif
#if USE_DISPLAY_DRAW
extern "C" const bclass be_class_draw;
#endif

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

namespace newmota {
namespace {

constexpr std::uint32_t kExecutionTimeoutMilliseconds = 4000;
/** @brief Tasmota's BERRY_MAX_BYTES_SIZE_PSRAM; without PSRAM BE_BYTES_MAX_SIZE applies. */
constexpr std::size_t kBytesLimitWithPsram = 1024U * 1024U;
constexpr std::uint32_t kHalfTimerRange = 1U << 31;
constexpr std::size_t kExpressionCapacity = 256;
constexpr std::size_t kBerryConsoleSourceCapacity = NEWMOTA_WEB_REQUEST_BODY_SIZE;
constexpr std::string_view kBerryExpressionPrefix{"return ("};
static_assert(kBerryConsoleBufferOverhead >= kBerryExpressionPrefix.size() + 1U);
/** Tasmota's USE_BERRY_FAST_LOOP_SLEEP_MS: the fast-loop period during the Sleep wait. */
constexpr std::uint32_t kFastLoopSleepMilliseconds = 5;
std::uint32_t execution_deadline = 0;
bool execution_active = false;
bool psram_present = false;
std::uint32_t fast_loop_called = 0;

/** @brief Tests a wrapping millisecond deadline. */
[[nodiscard]] bool DeadlineReached(const std::uint32_t now, const std::uint32_t deadline) {
    return now - deadline < kHalfTimerRange;
}

/** @brief Tightens the next collection at high memory use, as Tasmota: Berry's own threshold is
 * twice the live heap. */
void LimitGarbage(bvm* const vm) {
    const std::size_t limit = (psram_present ? 200U : 20U) * 1024U;
    const std::size_t headroom = (psram_present ? 100U : 10U) * 1024U;
    if (vm->gc.threshold > limit)
        vm->gc.threshold = vm->gc.usage + headroom;
}

/** @brief Interrupts Berry bytecode after the bounded command deadline and limits garbage. */
void ObserveBerry(bvm* vm, const int event, ...) {
    if (event == BE_OBS_VM_HEARTBEAT)
        check_berry_execution_deadline(vm);
    else if (event == BE_OBS_GC_END)
        LimitGarbage(vm);
}

/** @brief Removes every value left on the Berry API stack. */
void ClearStack(bvm* vm) {
    const int top = be_top(vm);
    if (top > 0) {
        be_pop(vm, top);
    }
}

#if USE_BERRY_DRIVERS
/** @brief Protected call of a native driver function; true when it failed. The function holds a
 * driver's extension marker, so the outer one comes back afterwards, also after an error. */
bool DriverCallFailed(bvm* const vm, const int argc) {
#if USE_BERRY_EXTENSIONS
    const std::uint32_t outer_marker = active_extension_marker();
    const bool failed = be_pcall(vm, argc) != BE_OK;
    set_active_extension_marker(outer_marker);
    return failed;
#else
    return be_pcall(vm, argc) != BE_OK;
#endif
}
#endif

/** @brief Executes a compiled closure and converts its result inside one pcall.
 *
 * Conversion may invoke user-defined tostring bytecode or raise an allocation
 * error. Keep it under the same exception handler and deadline as execution.
 */
int ExecuteAndStringify(bvm* vm) {
    be_call(vm, 0);
    (void)be_tostring(vm, 1);
    be_pushvalue(vm, 1);
    be_return(vm);
}

/** @brief Executes REPL source and records its non-nil result only in Berry. */
int ExecuteAndCaptureReplResult(bvm* vm) {
    be_call(vm, 0);
    if (!be_isnil(vm, 1)) {
        const char* const value = be_tostring(vm, 1);
        const int length = be_strlen(vm, 1);
#if USE_WEB_CONSOLE
        console_history::record_berry_output({value, static_cast<std::size_t>(length)});
#else
        (void)value;
        (void)length;
#endif
    }
    be_return_nil(vm);
}

/** @brief Adds a short Berry console message to its output history. */
void BerryConsoleMessage(const LogLevel level, const char* const message) {
    const char* const text = message == nullptr ? "Berry execution failed" : message;
#if USE_WEB_CONSOLE
    console_history::record_berry_output(text);
#endif
    AddLog(level, "BRY: %s", text);
}

/** @brief Compiles expression-first source and releases upload bytes before execution. */
BerryReplResult RunReplSource(bvm* const vm, const std::string_view expression,
    const std::string_view source, char** const owned_source) {
    if (execution_active) {
        BerryConsoleMessage(LogLevel::error, "Berry VM is already executing");
        return BerryReplResult::failed;
    }
    if (vm == nullptr) {
        return BerryReplResult::unavailable;
    }

    ClearStack(vm);
    be_pushntvfunction(vm, ExecuteAndCaptureReplResult);
    int result = be_loadbuffer(vm, "console", expression.data(), expression.size());
    if (be_getexcept(vm, result) == BE_SYNTAX_ERROR) {
        ClearStack(vm);
        be_pushntvfunction(vm, ExecuteAndCaptureReplResult);
        result = be_loadbuffer(vm, "console", source.data(), source.size());
    }
    if (result == BE_OK) {
        // Compiled Berry bytecode no longer refers to the source allocation.
        if (owned_source != nullptr && *owned_source != nullptr) {
            delete[] *owned_source;
            *owned_source = nullptr;
        }
        execution_deadline = platform::monotonic_milliseconds() + kExecutionTimeoutMilliseconds;
        execution_active = true;
        result = be_pcall(vm, 1);
    }

    if (result == BE_OK) {
        execution_active = false;
        ClearStack(vm);
        return BerryReplResult::executed;
    }
    if (result != BE_MALLOC_FAIL) {
        begin_berry_exception_report();
        be_dumpexcept(vm);
        end_berry_exception_report();
    } else {
        BerryConsoleMessage(LogLevel::error, "Berry memory allocation failed");
    }
    execution_active = false;
    ClearStack(vm);
    return BerryReplResult::failed;
}

/** @brief Writes a successful or failed Br value as escaped JSON. */
[[nodiscard]] bool WriteResponse(CommandOutput& output, const char* const value) {
    return output.write("{\"Br\":") && output.json_string(value == nullptr ? "" : value) &&
           output.write("}");
}

/** @brief Logs a Berry compile or runtime exception from the VM stack. */
void LogScriptError(bvm* const vm, const char* const path) {
    const int top = be_top(vm);
    const char* const exception =
        top >= 2 && be_isstring(vm, -2) ? be_tostring(vm, -2) : "exception";
    const char* const message =
        top >= 1 && be_isstring(vm, -1) ? be_tostring(vm, -1) : "Berry execution failed";
    AddLog(LogLevel::error, "BRY: %s failed [%s] %s", path, exception, message);
}

#if USE_BERRY_EXTENSIONS
/** @brief One method call on the Extensions instance with up to three string arguments. */
struct ExtensionCall final {
    const char* method;
    std::array<const char*, 3> arguments;
    int count;
    CommandOutput* output; ///< Receives `{"Ext":<result>}` when the method returns a string.
    bool written;
    bool returned_true;           ///< The method returned a true value.
    std::string_view last_active; ///< Added to the `Ext` answer when not empty.
};

/** @brief The Extensions instance, rooted natively so that no script can replace it; Tasmota
 * keeps its registry on the tasmota object. */
bgcobject* extensions_root{};

/** @brief Calls one method of the Extensions instance, creating it first; argument: comptr. */
int CallExtensions(bvm* const vm) {
    auto& call = *static_cast<ExtensionCall*>(be_tocomptr(vm, 1));
    if (extensions_root == nullptr) {
        be_pushntvclass(vm, &be_class_Extensions);
        be_call(vm, 0);
        extensions_root = static_cast<bgcobject*>(var_toobj(be_indexof(vm, -1)));
        be_gc_fix(vm, extensions_root);
    } else {
        be_pushnil(vm);
        var_setinstance(be_indexof(vm, -1), extensions_root);
    }
    const int extensions = be_absindex(vm, -1);
    be_getmember(vm, extensions, call.method);
    be_pushvalue(vm, extensions);
    for (int i = 0; i < call.count; ++i) {
        be_pushstring(vm, call.arguments[static_cast<std::size_t>(i)]);
    }
    be_call(vm, call.count + 1);
    // be_call leaves the result in the method's slot, below self and the arguments.
    const int result = -(call.count + 2);
    call.returned_true = be_tobool(vm, result);
    if (call.output != nullptr && be_isstring(vm, result)) {
        call.written =
            write_extension_list(*call.output, be_tostring(vm, result), call.last_active);
    }
    be_return_nil(vm);
}

/**
 * @brief Runs one Extensions call in a protected call. A call from a running script keeps that
 * script's deadline; otherwise it gets its own.
 * @param log_name Logs a failure under this name when not null.
 * @return true when the method returned; otherwise @p error holds the exception message.
 */
[[nodiscard]] bool RunExtensionCall(
    bvm* const vm, ExtensionCall& call, BerryErrorText& error, const char* const log_name) {
    const int top = be_top(vm);
    const bool outer_active = execution_active;
    if (!outer_active) {
        execution_deadline = platform::monotonic_milliseconds() + kExecutionTimeoutMilliseconds;
        execution_active = true;
    }
    be_pushntvfunction(vm, CallExtensions);
    be_pushcomptr(vm, &call);
    const int result = be_pcall(vm, 1);
    execution_active = outer_active;
    if (result != BE_OK) {
        if (log_name != nullptr)
            LogScriptError(vm, log_name);
        (void)std::snprintf(error.data(), error.size(), "%s",
            be_top(vm) >= 1 && be_isstring(vm, -1) ? be_tostring(vm, -1) : "Berry call failed");
    }
    be_pop(vm, be_top(vm) - top);
    return result == BE_OK;
}
#endif

} // namespace

bool berry_execution_deadline_reached() {
    return execution_active &&
           DeadlineReached(platform::monotonic_milliseconds(), execution_deadline);
}

void check_berry_execution_deadline(bvm* const vm) {
    if (berry_execution_deadline_reached())
        be_raise(vm, "timeout_error", "Berry code running for too long");
}

/** @brief Releases the persistent Berry VM. */
BerryService::~BerryService() {
    if (vm_ != nullptr) {
#if defined(USE_LVGL) && USE_LVGL
        remove_lvgl_runtime(vm_);
#endif
#if USE_SERIAL
        remove_serial_module();
#endif
#if USE_BERRY_LED_STRIP
        remove_led_strip_module();
#endif
#if USE_BERRY_GPIO
        remove_gpio_module();
#endif
#if USE_BERRY_SPI
        remove_spi_module();
#endif
#if USE_I2C
        remove_wire_module();
#endif
#if USE_BERRY_AUDIO
        remove_audio_module();
#endif
#if USE_BERRY_TF_LITE
        remove_tfl_module(vm_);
#endif
#if USE_CAMERA
        remove_cam_module();
#endif
#if USE_PWM || USE_WS2812
        remove_light_module();
#endif
#if USE_BLE
        remove_ble_module();
#endif
#if USE_MQTT
        remove_mqtt_module();
#endif
#if USE_WEB
        remove_widget_module(); // widget content belongs to the scripts of this VM
#endif
#if USE_BERRY_SENSOR
        remove_sensor_module(); // so do the values they published
#endif
        remove_newmota_module();
#if USE_BERRY_EXTENSIONS
        if (extensions_root != nullptr)
            be_gc_unfix(vm_, extensions_root);
        extensions_root = nullptr;
#endif
        be_vm_delete(vm_);
    }
}

/** @brief Creates and configures the persistent Berry VM. */
bool BerryService::initialize(CommandProcessor& commands, LightService* const light,
    BerryMqttBridge* const mqtt, TimeService* const time, const Hardware* const hardware,
    TimerService* const timers) {
    if (vm_ != nullptr) {
        return true;
    }
    vm_ = be_vm_new();
    if (vm_ == nullptr) {
        AddLog(LogLevel::error, "BRY: VM allocation failed");
        return false;
    }
    comp_set_named_gbl(vm_);
    comp_set_strict(vm_);
    psram_present = platform::memory_info().psram_available;
    if (psram_present)
        vm_->bytesmaxsize = kBytesLimitWithPsram;
    be_set_obs_hook(vm_, ObserveBerry);
    bool modules_ready = install_newmota_module(vm_, commands, time);
#if USE_BERRY_UDP
    if (modules_ready)
        install_udp_module(vm_);
#endif
#if USE_BERRY_TCP
    if (modules_ready)
        install_tcp_module(vm_);
#endif
#if USE_BERRY_WEBCLIENT
    if (modules_ready)
        install_webclient_module(vm_);
#endif
#if USE_BERRY_PIXMAT
    if (modules_ready)
        modules_ready = install_pixmat_module(vm_);
#endif
#if USE_BERRY_IMAGE
    if (modules_ready)
        modules_ready = install_img_module(vm_);
#endif
#if USE_BERRY_ENERGY_API
    if (modules_ready)
        modules_ready = install_energy_module(vm_);
#endif
#if USE_DISPLAY_FONTS
    if (modules_ready)
        modules_ready = install_font_module(vm_);
#endif
#if USE_DISPLAY_DRAW
    if (modules_ready) {
        be_pushntvclass(vm_, &be_class_draw);
        be_setglobal(vm_, "draw");
        be_pop(vm_, 1);
    }
#endif
#if USE_DISPLAY
    if (modules_ready)
        modules_ready = install_display_module(vm_);
#endif
#if USE_BERRY_GPIO
    install_gpio_module(hardware);
#endif
#if USE_BERRY_SPI
    install_spi_module(hardware);
#endif
#if USE_SERIAL
    if (modules_ready)
        modules_ready = install_serial_module(vm_);
#endif
#if USE_BERRY_LED_STRIP
    if (modules_ready)
        modules_ready = install_led_strip_module(vm_);
#endif
#if USE_I2C
    if (modules_ready)
        modules_ready = install_wire_module(vm_);
#endif
#if USE_BERRY_AUDIO
    if (modules_ready)
        modules_ready = install_audio_module(vm_);
#endif
#if USE_BLE
    install_ble_module(vm_);
#endif
#if USE_PWM || USE_WS2812
    if (modules_ready && light != nullptr)
        modules_ready = install_light_module(vm_, *light);
#else
    (void)light;
#endif
#if USE_MQTT
    if (modules_ready && mqtt)
        install_mqtt_module(vm_, *mqtt);
#else
    (void)mqtt;
#endif
#if defined(USE_LVGL) && USE_LVGL
    if (modules_ready)
        modules_ready = install_lvgl_runtime(vm_);
#endif
    if (!modules_ready) {
#if USE_SERIAL
        remove_serial_module();
#endif
#if USE_BERRY_LED_STRIP
        remove_led_strip_module();
#endif
#if USE_BERRY_GPIO
        remove_gpio_module();
#endif
#if USE_BERRY_SPI
        remove_spi_module();
#endif
        AddLog(LogLevel::error, "BRY: Newmota module registration failed");
#if USE_I2C
        remove_wire_module();
#endif
#if USE_BERRY_AUDIO
        remove_audio_module();
#endif
#if USE_BERRY_TF_LITE
        remove_tfl_module(vm_);
#endif
#if USE_CAMERA
        remove_cam_module();
#endif
#if USE_PWM || USE_WS2812
        remove_light_module();
#endif
#if USE_BLE
        remove_ble_module();
#endif
#if USE_MQTT
        remove_mqtt_module();
#endif
        remove_newmota_module();
        be_vm_delete(vm_);
        vm_ = nullptr;
        return false;
    }
    timers_ = timers;
    AddLog(LogLevel::info, "BRY: Berry %s initialized", BERRY_VERSION);
    return true;
}

void BerryService::autostart_lvgl() {
#if defined(USE_LVGL) && USE_LVGL
    if (vm_ == nullptr)
        return;
    ClearStack(vm_);
    autostart_lvgl_runtime(vm_);
    ClearStack(vm_);
#endif
}

bool BerryService::memory(std::uint32_t& heap_used_kb, std::uint32_t& objects) const {
    if (vm_ == nullptr)
        return false;
    heap_used_kb = static_cast<std::uint32_t>(vm_->gc.usage / 1024U);
    objects = vm_->counter_gc_kept;
    return true;
}

void BerryService::fast_loop(const bool sleeping) {
    if (!vm_ || execution_active || newmota_fast_loop_count() == 0U)
        return;
    const auto now = platform::monotonic_milliseconds();
    if (sleeping && now - fast_loop_called < kFastLoopSleepMilliseconds)
        return;
    fast_loop_called = now;
    ClearStack(vm_);
    execution_deadline = now + kExecutionTimeoutMilliseconds;
    execution_active = true;
    // One protected call per function. Unlike Tasmota, a function that raises is logged once and
    // removed, and the others still run.
    for (std::size_t slot = 0;
        !DeadlineReached(platform::monotonic_milliseconds(), execution_deadline) &&
        begin_newmota_fast_loop(slot);) {
        be_pushntvfunction(vm_, dispatch_newmota_fast_loop);
        const bool failed = be_pcall(vm_, 0) != BE_OK;
        if (failed)
            LogScriptError(vm_, "fast_loop function (removed)");
        ClearStack(vm_);
        slot = end_newmota_fast_loop(failed);
    }
    execution_active = false;
}

void BerryService::poll(const std::uint32_t now, const bool timer_tick) {
    if (!vm_ || execution_active)
        return;
#if USE_BERRY_WEBCLIENT
    poll_webclient_module();
#endif
#if USE_BERRY_TF_LITE
    poll_tfl_module();
#endif
    std::array<NewmotaPendingCallback, kNewmotaCallbackCapacity> due{};
    const auto count = snapshot_newmota_callbacks(now, timer_tick, due.data());
#if USE_BLE
    const bool ble_pending = ble_module_pending();
#else
    [[maybe_unused]] constexpr bool ble_pending = false; // An LVGL build polls regardless.
#endif
#if USE_WEB
    const bool widget_pending = widget_module_pending();
#else
    [[maybe_unused]] constexpr bool widget_pending = false;
#endif
#if USE_MATTER
    const bool matter_pending = matter_module_pending(timer_tick);
#else
    [[maybe_unused]] constexpr bool matter_pending = false;
#endif
#if USE_BERRY_DRIVERS
    const bool drivers_pending = berry_drivers_pending();
#else
    [[maybe_unused]] constexpr bool drivers_pending = false;
#endif
#if (!defined(USE_LVGL) || !USE_LVGL) && USE_TIMERS
    if (count == 0U && timers_ == nullptr && !ble_pending && !widget_pending && !matter_pending &&
        !drivers_pending)
        return;
#elif !defined(USE_LVGL) || !USE_LVGL
    if (!count && !ble_pending && !widget_pending && !matter_pending && !drivers_pending)
        return;
#endif
    ClearStack(vm_);
    execution_deadline = platform::monotonic_milliseconds() + kExecutionTimeoutMilliseconds;
    execution_active = true;
#if defined(USE_LVGL) && USE_LVGL
    be_pushntvfunction(vm_, poll_lvgl_runtime);
    if (be_pcall(vm_, 0) != BE_OK)
        LogScriptError(vm_, "LVGL callback");
    ClearStack(vm_);
#endif
#if USE_BLE
    if (ble_pending) {
        be_pushntvfunction(vm_, dispatch_ble_events);
        if (be_pcall(vm_, 0) != BE_OK)
            LogScriptError(vm_, "BLE callback");
        ClearStack(vm_);
    }
#endif
#if USE_MATTER
    if (matter_pending) {
        be_pushntvfunction(vm_, dispatch_matter_events);
        if (be_pcall(vm_, 0) != BE_OK)
            LogScriptError(vm_, "Matter");
        ClearStack(vm_);
    }
#endif
#if USE_WEB
    // One action per protected call: a failing callback is logged and the rest still run.
    while (widget_pending && widget_module_pending() &&
           !DeadlineReached(platform::monotonic_milliseconds(), execution_deadline)) {
        be_pushntvfunction(vm_, dispatch_widget_action);
        if (be_pcall(vm_, 0) != BE_OK)
            LogScriptError(vm_, "widget callback");
        ClearStack(vm_);
    }
#endif
#if USE_BERRY_DRIVERS
    // One protected call per driver and hook, so a failing driver does not stop the others.
    // Events a hook causes, such as a Power change, are delivered in a later poll.
    begin_berry_driver_batch();
    BerryDriverEvent driver_event{};
    while (drivers_pending &&
           !DeadlineReached(platform::monotonic_milliseconds(), execution_deadline) &&
           next_berry_driver_event(driver_event)) {
        // The count is read each pass, as Tasmota's `while i < size(_drivers)` does.
        for (std::size_t slot = 0; slot < berry_driver_count(); ++slot) {
            if (DeadlineReached(platform::monotonic_milliseconds(), execution_deadline))
                break; // the remaining drivers miss this event; later events wait
            be_pushntvfunction(vm_, dispatch_berry_driver);
            be_pushcomptr(vm_, &driver_event);
            be_pushint(vm_, static_cast<bint>(slot));
            const bool failed = DriverCallFailed(vm_, 2);
            if (failed)
                LogScriptError(vm_, "driver");
            ClearStack(vm_);
            if (!failed && berry_driver_done())
                break; // as in Tasmota, true ends this event's dispatch
        }
    }
    end_berry_driver_batch(vm_); // drops the slots of drivers removed by a hook
    // After the hooks ran, so a tick method a hook assigned is found at once.
    if (berry_driver_refresh_pending() &&
        !DeadlineReached(platform::monotonic_milliseconds(), execution_deadline)) {
        be_pushntvfunction(vm_, refresh_berry_driver_hooks);
        if (DriverCallFailed(vm_, 0))
            LogScriptError(vm_, "driver hooks");
        ClearStack(vm_);
    }
#endif
    for (std::size_t i = 0; i < count; ++i) {
        if (DeadlineReached(platform::monotonic_milliseconds(), execution_deadline))
            break;
        be_pushntvfunction(vm_, dispatch_newmota_callback);
        be_pushcomptr(vm_, &due[i]);
        const int result = be_pcall(vm_, 1);
        if (result != BE_OK)
            LogScriptError(vm_, "timer callback");
        ClearStack(vm_);
    }
#if USE_TIMERS
    if (timers_ != nullptr) {
        for (;;) {
            if (DeadlineReached(platform::monotonic_milliseconds(), execution_deadline)) {
                break;
            }
            TimerEvent event{};
            if (!timers_->pop_event(event)) {
                break;
            }
            be_pushntvfunction(vm_, dispatch_newmota_timer_event);
            be_pushcomptr(vm_, &event);
            const int result = be_pcall(vm_, 1);
            if (result != BE_OK)
                LogScriptError(vm_, "timer event");
            ClearStack(vm_);
        }
    }
#endif
    execution_active = false;
}

#if USE_MQTT
bool BerryService::mqtt_publish(const MqttPublishPacket& packet) {
    if (!vm_)
        return false;
    if (execution_active)
        return true;
    ClearStack(vm_);
    be_pushntvfunction(vm_, dispatch_mqtt_callbacks);
    be_pushcomptr(vm_, const_cast<MqttPublishPacket*>(&packet));
    execution_deadline = platform::monotonic_milliseconds() + kExecutionTimeoutMilliseconds;
    execution_active = true;
    const int result = be_pcall(vm_, 1);
    execution_active = false;
    const bool handled = result != BE_OK || be_tobool(vm_, 1);
    if (result != BE_OK)
        LogScriptError(vm_, "MQTT callback");
    ClearStack(vm_);
    return handled;
}
#endif

#if USE_MATTER
namespace {

/** @brief One Mtr command handed to Berry inside its protected call. */
struct MatterCommandCall final {
    const char* name;
    std::string_view payload;
    CommandOutput* output;
    CommandStatus status{CommandStatus::failed};
};

/**
 * @brief Calls _matter.command(name, payload) and writes its answer.
 *
 * Runs under be_pcall: the strings it allocates may raise, and a raise must not cross the
 * command processor's frames.
 */
int dispatch_matter_command(bvm* const vm) {
    auto& call = *static_cast<MatterCommandCall*>(be_tocomptr(vm, 1));
    if (!be_getglobal(vm, "_matter") || be_isnil(vm, -1)) {
        call.status = call.output->format("{\"%s\":\"Off\"}", call.name) ? CommandStatus::handled
                                                                         : CommandStatus::failed;
        be_return_nil(vm);
    }
    const int device = be_absindex(vm, -1);
    be_getmember(vm, device, "command");
    be_pushvalue(vm, device);
    be_pushstring(vm, call.name);
    be_pushnstring(vm, call.payload.data(), call.payload.size());
    be_call(vm, 3);
    if (!be_isstring(vm, -4)) {
        call.status = CommandStatus::invalid;
        be_return_nil(vm);
    }
    call.status =
        call.output->write(be_tostring(vm, -4)) ? CommandStatus::handled : CommandStatus::failed;
    be_return_nil(vm);
}

} // namespace

#define NEWMOTA_MATTER_COMMANDS(X)                                                                 \
    X(MtrInfo)                                                                                     \
    X(MtrJoin)                                                                                     \
    X(MtrReset)

NEWMOTA_LISTED_COMMAND_TABLE(MatterCommand, kMatterCommands, NEWMOTA_MATTER_COMMANDS);

CommandStatus BerryService::matter_command(
    const CommandRequest& request, CommandOutput& output, const bool commands_allowed) {
    const auto command = find_command<MatterCommand>(kMatterCommands, request.name);
    if (command == MatterCommand::count_)
        return CommandStatus::unknown;
    const char* const name = command_table_name(kMatterCommands, command);
    // The Matter handler issues commands of its own after it changes state, so it runs only
    // where such a command is still allowed; otherwise it fails before changing anything.
    if (!commands_allowed) {
        (void)output.write(kCommandNestingResponse);
        return CommandStatus::failed;
    }
    if (!vm_)
        return CommandStatus::failed;
    const int top = be_top(vm_);
    MatterCommandCall call{name, request.payload, &output};
    be_pushntvfunction(vm_, dispatch_matter_command);
    be_pushcomptr(vm_, &call);
    // A command may arrive from a running script, whose deadline then still applies.
    const bool outer_active = execution_active;
    if (!outer_active) {
        execution_deadline = platform::monotonic_milliseconds() + kExecutionTimeoutMilliseconds;
        execution_active = true;
    }
    const int result = be_pcall(vm_, 1);
    execution_active = outer_active;
    if (result != BE_OK) {
        LogScriptError(vm_, "Matter command");
        call.status = CommandStatus::failed;
    }
    be_pop(vm_, be_top(vm_) - top);
    return call.status;
}
#endif

#if USE_CAMERA
CommandStatus BerryService::camera_command(const CommandRequest& request, CommandOutput& output) {
    if (!camera_command_name(request.name))
        return CommandStatus::unknown;
    if (!vm_)
        return CommandStatus::failed;
    const int top = be_top(vm_);
    CameraCommand command{&request, &output};
    be_pushntvfunction(vm_, dispatch_camera_command);
    be_pushcomptr(vm_, &command);
    // A command may arrive from a running script, whose deadline then still applies.
    const bool outer_active = execution_active;
    if (!outer_active) {
        execution_deadline = platform::monotonic_milliseconds() + kExecutionTimeoutMilliseconds;
        execution_active = true;
    }
    const int result = be_pcall(vm_, 1);
    execution_active = outer_active;
    if (result != BE_OK) {
        LogScriptError(vm_, "camera command");
        command.status = CommandStatus::failed;
    }
    be_pop(vm_, be_top(vm_) - top);
    return command.status;
}
#endif

#if USE_BERRY_DRIVERS
CommandStatus BerryService::script_command(const CommandRequest& request, CommandOutput& output) {
    if (!vm_)
        return CommandStatus::unknown;
    BerryCommandCall call{&request, find_berry_command(request.name)};
    if (call.command < 0)
        return CommandStatus::unknown;
    std::unique_ptr<char[]> response{new (std::nothrow) char[kMaximumCommandResponseLength]};
    if (!response)
        return CommandStatus::failed;
    call.response = response.get();
    const int top = be_top(vm_);
    // Commands nest: a command a Berry command issues answers into its own response.
    auto* const previous = swap_berry_command_call(&call);
    // A command may arrive from a running script, whose deadline then still applies.
    const bool outer_active = execution_active;
    if (!outer_active) {
        execution_deadline = platform::monotonic_milliseconds() + kExecutionTimeoutMilliseconds;
        execution_active = true;
    }
    be_pushntvfunction(vm_, dispatch_berry_command);
    be_pushcomptr(vm_, &call);
    // As in Tasmota, a command that raises is still handled, with the response set so far.
    if (be_pcall(vm_, 1) != BE_OK)
        LogScriptError(vm_, "command");
    execution_active = outer_active;
    be_pop(vm_, be_top(vm_) - top);
    (void)swap_berry_command_call(previous);
    if (call.response_overflow) {
        AddLog(LogLevel::warning, "BRY: %s response too long", call.name.data());
        return CommandStatus::failed;
    }
    if (call.response_size != 0U && !output.write({call.response, call.response_size}))
        return CommandStatus::failed;
    return CommandStatus::handled;
}
#endif

void BerryService::save_persist() {
#if defined(USE_BERRY_PERSIST) && USE_BERRY_PERSIST
    if (!vm_)
        return;
    const int top = be_top(vm_);
    const bool outer_active = execution_active;
    const auto outer_deadline = execution_deadline;
    if (!outer_active) {
        execution_deadline = platform::monotonic_milliseconds() + kExecutionTimeoutMilliseconds;
        execution_active = true;
    }
    be_pushntvfunction(vm_, save_imported_persist);
    const int result = be_pcall(vm_, 0);
    if (result != BE_OK)
        LogScriptError(vm_, "persist restart save");
    be_pop(vm_, be_top(vm_) - top);
    execution_deadline = outer_deadline;
    execution_active = outer_active;
#endif
}

/** @brief Compiles and executes one expression-first Br command. */
CommandStatus BerryService::command(const CommandRequest& request, CommandOutput& output) {
    if (request.is_query()) {
        return CommandStatus::invalid;
    }
    if (execution_active) {
        (void)WriteResponse(output, "Berry VM is already executing");
        return CommandStatus::failed;
    }
    if (vm_ == nullptr) {
        (void)WriteResponse(output, "Berry not started");
        return CommandStatus::failed;
    }

    ClearStack(vm_);
    std::array<char, kExpressionCapacity> expression{};
    const int length = std::snprintf(expression.data(), expression.size(), "return (%.*s)",
        static_cast<int>(request.payload.size()), request.payload.data());
    if (length < 0 || static_cast<std::size_t>(length) >= expression.size()) {
        return CommandStatus::invalid;
    }

    be_pushntvfunction(vm_, ExecuteAndStringify);
    int result = be_loadbuffer(vm_, "input", expression.data(), static_cast<std::size_t>(length));
    if (be_getexcept(vm_, result) == BE_SYNTAX_ERROR) {
        ClearStack(vm_);
        be_pushntvfunction(vm_, ExecuteAndStringify);
        result = be_loadbuffer(vm_, "input", request.payload.data(), request.payload.size());
    }

    if (result == BE_OK) {
        execution_deadline = platform::monotonic_milliseconds() + kExecutionTimeoutMilliseconds;
        execution_active = true;
        result = be_pcall(vm_, 1);
        execution_active = false;
    }

    bool written = false;
    if (result == BE_OK) {
        // ExecuteAndStringify already produced a string; this only reads it.
        written = WriteResponse(output, be_tostring(vm_, 1));
    } else {
        const int top = be_top(vm_);
        const char* exception =
            top >= 2 && be_isstring(vm_, -2) ? be_tostring(vm_, -2) : "exception";
        const char* message =
            top >= 1 && be_isstring(vm_, -1) ? be_tostring(vm_, -1) : "Berry execution failed";
        std::array<char, 192> combined{};
        const int error_length =
            std::snprintf(combined.data(), combined.size(), "[%s] %s", exception, message);
        written = error_length >= 0 && static_cast<std::size_t>(error_length) < combined.size() &&
                  WriteResponse(output, combined.data());
    }
    ClearStack(vm_);
    return written ? CommandStatus::handled : CommandStatus::failed;
}

/** @brief Evaluates one raw Berry source string like the interactive REPL. */
BerryReplResult BerryService::repl(const std::string_view source) {
    if (source.empty() || source.size() > kBerryConsoleSourceCapacity ||
        source.find('\0') != std::string_view::npos) {
        return BerryReplResult::invalid;
    }
    // The expression lives on the heap only while it runs.
    const auto capacity = source.size() + kBerryConsoleBufferOverhead;
    auto* const buffer = new (std::nothrow) char[capacity];
    if (buffer == nullptr)
        return BerryReplResult::no_memory;
    std::memcpy(buffer, source.data(), source.size());
    return repl_owned(buffer, source.size(), capacity);
}

/** @brief Evaluates a chunk-uploaded source and owns its temporary heap buffer. */
BerryReplResult BerryService::repl_owned(
    char* const source, const std::size_t source_size, const std::size_t buffer_capacity) {
    if (source == nullptr)
        return BerryReplResult::invalid;
    if (source_size == 0U || source_size > kBerryConsoleMaxSourceBytes ||
        source_size > buffer_capacity ||
        kBerryConsoleBufferOverhead > buffer_capacity - source_size) {
        delete[] source;
        return BerryReplResult::invalid;
    }
    std::string_view source_view{source, source_size};
    if (source_view.find('\0') != std::string_view::npos) {
        delete[] source;
        return BerryReplResult::invalid;
    }

    std::memmove(source + kBerryExpressionPrefix.size(), source, source_size);
    std::memcpy(source, kBerryExpressionPrefix.data(), kBerryExpressionPrefix.size());
    source[kBerryExpressionPrefix.size() + source_size] = ')';
    const auto expression_size = kBerryExpressionPrefix.size() + source_size + 1U;
    source_view = {source + kBerryExpressionPrefix.size(), source_size};
    char* owned_source = source;
    const auto result = RunReplSource(vm_, {source, expression_size}, source_view, &owned_source);
    delete[] owned_source;
    return result;
}

#if USE_BERRY_EXTENSIONS
bool BerryService::start_extension(const char* const id, const char* const main,
    const char* const class_name, BerryErrorText& error) {
    if (vm_ == nullptr) {
        (void)std::snprintf(error.data(), error.size(), "Berry is not running");
        AddLog(LogLevel::error, "BRY: %s not started, %s", main, error.data());
        return false;
    }
    ExtensionCall call{"start", {id, main, class_name}, 3, nullptr, false, false, {}};
    return RunExtensionCall(vm_, call, error, main);
}

bool BerryService::stop_extension(const char* const id, bool& was_running, BerryErrorText& error) {
    was_running = false;
    if (extensions_root == nullptr) { // Nothing has been started, or Berry is not running.
        return true;
    }
    ExtensionCall call{"stop", {id, nullptr, nullptr}, 1, nullptr, false, false, {}};
    const bool completed = RunExtensionCall(vm_, call, error, nullptr);
    was_running = call.returned_true;
    return completed;
}

bool BerryService::extension_running(const char* const id) {
    if (vm_ == nullptr) {
        return false;
    }
    ExtensionCall call{"running", {id, nullptr, nullptr}, 1, nullptr, false, false, {}};
    BerryErrorText error{};
    return RunExtensionCall(vm_, call, error, nullptr) && call.returned_true;
}

bool BerryService::list_extensions(
    CommandOutput& output, BerryErrorText& error, const std::string_view last_active) {
    if (vm_ == nullptr) {
        (void)std::snprintf(error.data(), error.size(), "Berry is not running");
        return false;
    }
    ExtensionCall call{"list", {}, 0, &output, false, false, last_active};
    if (!RunExtensionCall(vm_, call, error, nullptr))
        return false;
    if (!call.written)
        (void)std::snprintf(error.data(), error.size(), "response too long");
    return call.written;
}
#endif

/** @brief Streams and executes one Berry file inside the persistent VM. */
BerryScriptResult BerryService::execute_file(const char* const path) {
    if (vm_ == nullptr || path == nullptr || path[0] == '\0') {
        return BerryScriptResult::failed;
    }

    ClearStack(vm_);
    execution_deadline = platform::monotonic_milliseconds() + kExecutionTimeoutMilliseconds;
    execution_active = true;
    int result = be_loadfile(vm_, path);
    if (result == BE_OK) {
        result = be_pcall(vm_, 0);
    }
    execution_active = false;

    if (result == BE_OK) {
        ClearStack(vm_);
        AddLog(LogLevel::info, "BRY: Successfully loaded '%s'", path);
        return BerryScriptResult::executed;
    }
    if (result == BE_IO_ERROR) {
        const auto open_result = berry_file_open_result();
        ClearStack(vm_);
        if (open_result == BerryFileOpenResult::not_found) {
            return BerryScriptResult::not_found;
        }
        if (open_result == BerryFileOpenResult::unavailable) {
            return BerryScriptResult::unavailable;
        }
        AddLog(LogLevel::error, "BRY: cannot open '%s'", path);
        return BerryScriptResult::failed;
    }

    LogScriptError(vm_, path);
    ClearStack(vm_);
    return BerryScriptResult::failed;
}

} // namespace newmota
