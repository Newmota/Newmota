/*
  tfl_model.cpp - One TensorFlow Lite model and its interpreter

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file tfl_model.cpp
 * @brief The only file that includes TensorFlow Lite Micro.
 */
#include "services/berry/modules/tfl/tfl_model.h"

#include "tensorflow/lite/micro/arena_allocator/single_arena_buffer_allocator.h"
#include "tensorflow/lite/micro/debug_log.h"
#include "tensorflow/lite/micro/memory_planner/greedy_memory_planner.h"
#include "tensorflow/lite/micro/micro_allocator.h"
#include "tensorflow/lite/micro/micro_arena_constants.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_log.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"

#include <algorithm>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <new>
#include <optional>

namespace newmota::tfl {
namespace {

/** @brief The operators of this build; each costs flash whether or not a model uses it. A model
 * with another one fails to load, and TFL.log() names it. */
using Resolver = tflite::MicroMutableOpResolver<38>;

void add_operators(Resolver& resolver) {
    (void)resolver.AddConv2D();
    (void)resolver.AddDepthwiseConv2D();
    (void)resolver.AddFullyConnected();
    (void)resolver.AddMaxPool2D();
    (void)resolver.AddAveragePool2D();
    (void)resolver.AddSoftmax();
    (void)resolver.AddReshape();
    (void)resolver.AddQuantize();
    (void)resolver.AddDequantize();
    (void)resolver.AddRelu();
    (void)resolver.AddRelu6();
    (void)resolver.AddLeakyRelu();
    (void)resolver.AddHardSwish();
    (void)resolver.AddLogistic();
    (void)resolver.AddTanh();
    (void)resolver.AddAdd();
    (void)resolver.AddSub();
    (void)resolver.AddMul();
    (void)resolver.AddMean();
    (void)resolver.AddPad();
    (void)resolver.AddPadV2();
    (void)resolver.AddConcatenation();
    (void)resolver.AddStridedSlice();
    (void)resolver.AddSplit();
    (void)resolver.AddSplitV();
    (void)resolver.AddSqueeze();
    (void)resolver.AddExpandDims();
    (void)resolver.AddTranspose();
    (void)resolver.AddPack();
    (void)resolver.AddShape();
    (void)resolver.AddMaximum();
    (void)resolver.AddMinimum();
    (void)resolver.AddResizeNearestNeighbor();
    (void)resolver.AddSvdf();
    (void)resolver.AddVarHandle();
    (void)resolver.AddReadVariable();
    (void)resolver.AddAssignVariable();
    (void)resolver.AddCallOnce();
}

/** @brief TensorFlow's allocator in the arena, made safe for an arena that is too small.
 *
 * Upstream returns null then, which most operators use unchecked, and it lets lasting buffers grow
 * into the temporary ones. This class leaves prepare() instead. TensorFlow holds no other resource
 * than the arena, so nothing is lost by the jump.
 */
class Arena final : public tflite::SingleArenaBufferAllocator {
  public:
    Arena(std::uint8_t* const start, const std::size_t size)
        : SingleArenaBufferAllocator(start, size) {}

    std::uint8_t* AllocatePersistentBuffer(std::size_t size, std::size_t alignment) override {
        auto* const buffer = SingleArenaBufferAllocator::AllocatePersistentBuffer(size, alignment);
        if (buffer == nullptr || buffer < GetOverlayMemoryAddress() + GetNonPersistentUsedBytes())
            return exhausted();
        // The interpreter's destructor visits every operator, also after a failure half-way, and
        // skips only those whose registration is null.
        std::memset(buffer, 0, size);
        track();
        return buffer;
    }

    std::uint8_t* AllocateTemp(std::size_t size, std::size_t alignment) override {
        const auto used = GetUsedBytes();
        const bool rest = size == GetAvailableMemory(alignment);
        auto* const buffer = SingleArenaBufferAllocator::AllocateTemp(size, alignment);
        if (buffer == nullptr)
            return exhausted();
        if (rest)
            before_planning_ = used; // Only the memory planner takes all that is left.
        else
            track();
        return buffer;
    }

    /** @brief The most that was in use at one time, so the size that this model needs. */
    std::size_t peak(tflite::GreedyMemoryPlanner& planner) const {
        const auto buffers = static_cast<std::size_t>(planner.GetBufferCount());
        return std::max(
            {peak_, GetUsedBytes(), before_planning_ + buffers * planner.per_buffer_size()});
    }

    /** @brief Where a failed allocation continues; valid only while preparing is set. */
    std::jmp_buf escape{};
    bool preparing{};

  private:
    void track() { peak_ = std::max(peak_, GetUsedBytes()); }

    std::uint8_t* exhausted() {
        if (preparing)
            std::longjmp(escape, 1);
        return nullptr;
    }

    std::size_t peak_{}, before_planning_{};
};

/** @brief Receives TensorFlow's messages; set while a model exists. */
LogRing* messages{};

/** @brief Counts the variables of a streaming model. */
int variable_count(const tflite::Model& model) {
    int count = 0;
    for (const auto* const graph : *model.subgraphs()) {
        for (const auto* const step : *graph->operators()) {
            const auto* const code = model.operator_codes()->Get(step->opcode_index());
            count += code->builtin_code() == tflite::BuiltinOperator_VAR_HANDLE ? 1 : 0;
        }
    }
    return count;
}

Tensor describe(TfLiteTensor& source) {
    Tensor tensor{};
    tensor.data = source.data.uint8;
    tensor.bytes = source.bytes;
    tensor.scale = source.params.scale;
    tensor.zero_point = source.params.zero_point;
    tensor.type = static_cast<std::uint8_t>(source.type);
    tensor.dimensions = static_cast<std::uint8_t>(
        std::min<std::size_t>(static_cast<std::size_t>(source.dims->size), tensor.shape.size()));
    std::copy_n(source.dims->data, tensor.dimensions, tensor.shape.begin());
    return tensor;
}

} // namespace

std::int8_t quantize(const Tensor& tensor, const float value) {
    // Clamped before the conversion, which is undefined for values outside the integer's range.
    const float scaled =
        std::nearbyintf(value / tensor.scale) + static_cast<float>(tensor.zero_point);
    return static_cast<std::int8_t>(std::clamp(scaled, -128.0F, 127.0F));
}

struct Model::Interpreter {
    enum class Result : std::uint8_t { ready, failed, exhausted };

    Resolver resolver{};
    tflite::GreedyMemoryPlanner planner{};
    std::optional<Arena> arena{};
    std::optional<tflite::MicroInterpreter> runner{};

    /** @brief Comes back here when the arena runs out. Nothing in this frame is used after the
     * jump, and build() stays a call of its own, so the jump cannot spoil a register variable. */
    Result build_or_escape(const tflite::Model& model) {
        if (setjmp(arena->escape) != 0)
            return Result::exhausted;
        return build(model) ? Result::ready : Result::failed;
    }

  private:
    [[gnu::noinline]] bool build(const tflite::Model& model) {
        arena->preparing = true;
        auto* const allocator = tflite::MicroAllocator::Create(&*arena, &planner);
        const int variables = variable_count(model);
        auto* const resources =
            variables != 0 ? tflite::MicroResourceVariables::Create(allocator, variables) : nullptr;
        runner.emplace(&model, resolver, allocator, resources);
        const bool ready = runner->AllocateTensors() == kTfLiteOk;
        arena->preparing = false;
        return ready;
    }
};

Model::Model() = default;

Model::~Model() {
    interpreter_.reset();
    messages = nullptr;
}

bool Model::allocate(const std::size_t arena_bytes) {
    arena_.reset(static_cast<std::uint8_t*>(platform::allocate_large(arena_bytes)));
    arena_bytes_ = arena_bytes;
    interpreter_.reset(new (std::nothrow) Interpreter());
    return arena_ && interpreter_;
}

bool Model::prepare(const std::uint8_t* const data, const std::size_t size, LogRing& log) {
    messages = &log;
    if (size < 8U || !tflite::ModelBufferHasIdentifier(data)) {
        MicroPrintf("not a TensorFlow Lite model");
        return false;
    }
    const auto& model = *tflite::GetModel(data);
    if (model.version() != TFLITE_SCHEMA_VERSION) {
        MicroPrintf(
            "model schema version %u is not supported", static_cast<unsigned>(model.version()));
        return false;
    }
    add_operators(interpreter_->resolver);
    // The vector units of the S3, P4 and S31 need this alignment; the heap guarantees less.
    constexpr std::size_t alignment = tflite::MicroArenaBufferAlignment();
    const auto address = reinterpret_cast<std::uintptr_t>(arena_.get());
    const auto padding = std::min((alignment - address % alignment) % alignment, arena_bytes_);
    auto& arena = interpreter_->arena.emplace(arena_.get() + padding, arena_bytes_ - padding);
    const auto result = interpreter_->build_or_escape(model);
    if (result != Interpreter::Result::ready) {
        if (result == Interpreter::Result::exhausted)
            MicroPrintf("arena of %u bytes is too small", static_cast<unsigned>(arena_bytes_));
        else
            MicroPrintf("AllocateTensors() failed");
        return false;
    }
    used_arena_ = arena.peak(interpreter_->planner) + padding;
    auto& runner = *interpreter_->runner;
    input_ = describe(*runner.input(0));
    output_ = describe(*runner.output(0));
    return true;
}

bool Model::invoke() {
    return interpreter_->runner->Invoke() == kTfLiteOk;
}
} // namespace newmota::tfl

extern "C" {
/** @brief TensorFlow's log output. It ends every message with an extra line break. */
void DebugLog(const char* const format, va_list arguments) {
    if (newmota::tfl::messages == nullptr)
        return;
    char line[newmota::tfl::LogRing::kLineCapacity];
    const int length = std::vsnprintf(line, sizeof(line), format, arguments);
    if (length <= 0)
        return;
    auto size = std::min(static_cast<std::size_t>(length), sizeof(line) - 1U);
    while (size != 0U && static_cast<unsigned char>(line[size - 1U]) <= ' ')
        --size;
    if (size != 0U)
        newmota::tfl::messages->push(line, size);
}

int DebugVsnprintf(
    char* const buffer, const std::size_t size, const char* const format, va_list arguments) {
    return std::vsnprintf(buffer, size, format, arguments);
}
}
