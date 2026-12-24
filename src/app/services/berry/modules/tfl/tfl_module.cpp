/*
  tfl_module.cpp - Berry TFL module

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Adapted from Tasmota xdrv_52_3_berry_tf_lite_micro.ino,
  Copyright (C) 2022 Christian Baars & Stephan Hadinger, GPL version 3 or later.
*/
/** @file tfl_module.cpp
 * @brief Binds Tasmota's TFL functions to the session.
 */
#include "services/berry/modules/tfl/tfl_module.h"

#include "newmota/log.h"
#include "services/berry/modules/tfl/log_ring.h"
#include "services/berry/modules/tfl/tfl_session.h"

extern "C" {
#include "be_gc.h"
#include "be_module.h"
#include "be_object.h"
#include "be_vm.h"
#include "berry.h"
}

#include <string_view>

namespace {
using namespace newmota;

/** @brief The bytes object with the model. The inference task reads it, so the garbage collector
 * must leave it alone until the session ends. */
bgcobject* model_root{};

void release_model(bvm* const vm) {
    if (model_root != nullptr)
        be_gc_unfix(vm, model_root);
    model_root = nullptr;
}

/** @brief Joins the tasks first, then releases the model. */
void end_session(bvm* const vm) {
    tfl::end();
    release_model(vm);
}

/** @brief begin(type[, descriptor]): "BUF", "MIC", or "" to end the session. */
int Begin(bvm* const vm) {
    const int count = be_top(vm);
    if (count < 1 || !be_isstring(vm, 1) || (count > 1 && !be_isbytes(vm, 2)))
        be_raise(vm, "type_error", "begin(type[, descriptor])");
    const std::string_view type = be_tostring(vm, 1);
    end_session(vm);
    bool started = false;
    if (type.empty()) {
        started = true;
    } else if (type == "BUF") {
        started = tfl::begin_buffer();
    } else if (type == "MIC") {
#if USE_I2S
        std::size_t size{};
        const void* const descriptor = count > 1 ? be_tobytes(vm, 2, &size) : nullptr;
        if (size == tfl::kMicrophoneDescriptorBytes)
            started = tfl::begin_microphone(static_cast<const std::uint8_t*>(descriptor));
        else
            AddLog(LogLevel::error, "TFL: expected a descriptor of %u bytes",
                static_cast<unsigned>(tfl::kMicrophoneDescriptorBytes));
#else
        AddLog(LogLevel::error, "TFL: MIC needs a build with USE_I2S");
#endif
    } else {
        AddLog(LogLevel::error, "TFL: unknown type");
    }
    be_pushbool(vm, started);
    be_return(vm);
}

/** @brief load(model, output[, arena]). The output buffer is Tasmota's; output() fills its own. */
int Load(bvm* const vm) {
    constexpr bint kDefaultArena = 2000; // As Tasmota.
    const int count = be_top(vm);
    if (count < 2 || !be_isbytes(vm, 1) || !be_isbytes(vm, 2) || (count > 2 && !be_isint(vm, 3)))
        be_raise(vm, "type_error", "load(model, output[, arena])");
    const bint arena = count > 2 && be_toint(vm, 3) > 0 ? be_toint(vm, 3) : kDefaultArena;
    std::size_t size{};
    const auto* const model = static_cast<const std::uint8_t*>(be_tobytes(vm, 1, &size));
    if (model_root == nullptr) {
        model_root = static_cast<bgcobject*>(var_toobj(be_indexof(vm, 1)));
        be_gc_fix(vm, model_root);
    }
    const auto result = tfl::load(model, size, static_cast<std::size_t>(arena));
    if (result == tfl::LoadResult::no_memory) {
        release_model(vm); // The session has no model, so another load() may follow.
        be_raise(vm, "memory_error", "TFL: cannot allocate tensor arena");
    }
    be_pushbool(vm, result == tfl::LoadResult::success);
    be_return(vm);
}

/** @brief input(data[, quantize]) */
int Input(bvm* const vm) {
    const int count = be_top(vm);
    if (count < 1 || !be_isbytes(vm, 1))
        be_raise(vm, "type_error", "input(data[, quantize])");
    std::size_t size{};
    const auto* const data = static_cast<const std::uint8_t*>(be_tobytes(vm, 1, &size));
    be_pushbool(vm, tfl::input(data, size, count > 1 && be_tobool(vm, 2)));
    be_return(vm);
}

/** @brief output(data): true when it received a new result. */
int Output(bvm* const vm) {
    if (be_top(vm) < 1 || !be_isbytes(vm, 1))
        be_raise(vm, "type_error", "output(data)");
    std::size_t size{};
    auto* const data = static_cast<std::uint8_t*>(const_cast<void*>(be_tobytes(vm, 1, &size)));
    be_pushbool(vm, tfl::output(data, size));
    be_return(vm);
}

/** @brief log(): the oldest message of the model's task, or nil. */
int Log(bvm* const vm) {
    char line[tfl::LogRing::kLineCapacity];
    if (tfl::next_message(line))
        be_pushstring(vm, line);
    else
        be_pushnil(vm);
    be_return(vm);
}

/** @brief stats(): JSON about the model and the session, or nil. */
int Stats(bvm* const vm) {
    char json[384];
    if (tfl::statistics(json, sizeof(json)))
        be_pushstring(vm, json);
    else
        be_pushnil(vm);
    be_return(vm);
}
} // namespace

namespace newmota {
void poll_tfl_module() {
    tfl::poll();
}

void remove_tfl_module(bvm* const vm) {
    end_session(vm);
}
} // namespace newmota

extern "C" {
be_native_module_attr_table(TFL){
    be_native_module_function("begin", Begin),
    be_native_module_function("load", Load),
    be_native_module_function("input", Input),
    be_native_module_function("output", Output),
    be_native_module_function("log", Log),
    be_native_module_function("stats", Stats),
};
extern const bntvmodule_t be_native_module_TFL = {
    "TFL", TFL_attrs, sizeof(TFL_attrs) / sizeof(TFL_attrs[0]), nullptr};
}
