"""Select the sources of the vendored TensorFlow Lite Micro interpreter and its kernels."""

from __future__ import annotations

from newmota.model import ROOT, Environment

INTERPRETER = ROOT / "src/third_party/tflite_micro/tensorflow"
KERNELS = INTERPRETER / "lite/micro/kernels"

# The lists of esp-nn's own CMakeLists.txt. The ESP32's MAC16 kernels stay out, because they take
# up to 16 KB more arena.
ESP_NN_SOURCES = (
    "activation_functions/esp_nn_relu_ansi.c",
    "activation_functions/esp_nn_hard_swish_ansi.c",
    "common/esp_nn_mean_ansi.c",
    "basic_math/esp_nn_add_ansi.c",
    "basic_math/esp_nn_mul_ansi.c",
    "convolution/esp_nn_conv_ansi.c",
    "convolution/esp_nn_conv_opt.c",
    "convolution/esp_nn_depthwise_conv_ansi.c",
    "convolution/esp_nn_depthwise_conv_opt.c",
    "fully_connected/esp_nn_fully_connected_ansi.c",
    "softmax/esp_nn_softmax_ansi.c",
    "softmax/esp_nn_softmax_opt.c",
    "logistic/esp_nn_logistic_ansi.c",
    "pooling/esp_nn_avg_pool_ansi.c",
    "pooling/esp_nn_max_pool_ansi.c",
    "common/esp_nn_multicore.c",
    "fully_connected/esp_nn_fc_mt.c",
    "convolution/esp_nn_conv_mt_split.c",
    "basic_math/esp_nn_mul_mt.c",
)
ESP_NN_TARGET_SOURCES = {
    "esp32s3": (
        "common/esp_nn_common_functions_esp32s3.S",
        "common/esp_nn_dot_s8_esp32s3.S",
        "common/esp_nn_multiply_by_quantized_mult_esp32s3.S",
        "convolution/esp_nn_depthwise_conv_s8_kx1_esp32s3.S",
        "convolution/esp_nn_depthwise_conv_s8_kxk_esp32s3.c",
        "common/esp_nn_multiply_by_quantized_mult_ver1_esp32s3.S",
        "activation_functions/esp_nn_relu_s8_esp32s3.S",
        "activation_functions/esp_nn_hard_swish_s8_esp32s3.c",
        "common/esp_nn_mean_s8_esp32s3.c",
        "basic_math/esp_nn_add_s8_esp32s3.S",
        "basic_math/esp_nn_add_mt_esp32s3.c",
        "basic_math/esp_nn_mul_s8_esp32s3.S",
        "basic_math/esp_nn_mul_broadcast_s8_esp32s3.S",
        "convolution/esp_nn_conv_esp32s3.c",
        "convolution/esp_nn_scratch_sizes_esp32s3.c",
        "convolution/esp_nn_conv_s8_1x1_esp32s3.c",
        "convolution/esp_nn_conv_s8_3x3_opt_esp32s3.c",
        "convolution/esp_nn_conv_s8_3x3_small_map_esp32s3.c",
        "convolution/esp_nn_conv_s8_1x1_1pos_esp32s3.c",
        "convolution/esp_nn_conv_s8_1x1_accx_esp32s3.c",
        "convolution/esp_nn_depthwise_conv_s8_esp32s3.c",
        "convolution/esp_nn_conv_s8_mult8_1x1_esp32s3.S",
        "convolution/esp_nn_conv_s8_filter_aligned_input_padded_esp32s3.S",
        "convolution/esp_nn_depthwise_conv_s8_mult1_3x3_padded_esp32s3.S",
        "convolution/esp_nn_depthwise_conv_s16_mult1_esp32s3.S",
        "convolution/esp_nn_depthwise_conv_s16_mult1_3x3_esp32s3.S",
        "convolution/esp_nn_depthwise_conv_s16_mult1_3x3_no_pad_esp32s3.S",
        "convolution/esp_nn_depthwise_conv_s16_mult8_3x3_esp32s3.S",
        "convolution/esp_nn_depthwise_conv_s16_mult4_esp32s3.S",
        "convolution/esp_nn_depthwise_conv_s16_mult8_esp32s3.S",
        "fully_connected/esp_nn_fully_connected_esp32s3.c",
        "fully_connected/esp_nn_fc_fused_s8_esp32s3.c",
        "fully_connected/esp_nn_fc_batch_conv.c",
        "fully_connected/esp_nn_fc_s8_mac16_esp32s3.S",
        "fully_connected/esp_nn_fully_connected_s8_esp32s3.S",
        "fully_connected/esp_nn_fully_connected_per_ch_s8_esp32s3.S",
        "pooling/esp_nn_max_pool_s8_esp32s3.c",
        "pooling/esp_nn_max_pool_s8_esp32s3.S",
        "pooling/esp_nn_avg_pool_s8_esp32s3.c",
        "pooling/esp_nn_avg_pool_s8_esp32s3.S",
        "softmax/esp_nn_softmax_s8_esp32s3.c",
    ),
    "esp32p4": (
        "common/esp_nn_mean_s8_riscv_pie.c",
        "common/esp_nn_multiply_by_quantized_mult_riscv_pie.S",
        "activation_functions/esp_nn_hard_swish_s8_riscv_pie.c",
        "activation_functions/esp_nn_relu_s8_riscv_pie.c",
        "basic_math/esp_nn_add_s8_riscv_pie.c",
        "basic_math/esp_nn_mul_s8_riscv_pie.c",
        "convolution/esp_nn_conv_riscv_pie.c",
        "convolution/esp_nn_scratch_sizes_riscv_pie.c",
        "convolution/esp_nn_conv_oc16_riscv_pie.c",
        "convolution/esp_nn_depthwise_conv_riscv_pie.c",
        "fully_connected/esp_nn_fully_connected_s8_riscv_pie.c",
        "fully_connected/esp_nn_fc_batch_conv.c",
        "pooling/esp_nn_avg_pool_s8_riscv_pie.c",
        "pooling/esp_nn_max_pool_s8_riscv_pie.c",
        "softmax/esp_nn_softmax_s8_riscv_pie.c",
    ),
}
# The S31 has the P4's vector unit (PIE), on core 1 only: ESP-IDF moves a task there on first use.
ESP_NN_TARGET_SOURCES["esp32s31"] = ESP_NN_TARGET_SOURCES["esp32p4"]


def tflite_sources(environment: Environment) -> tuple[str, ...]:
    """Return the interpreter with the kernels of the chip's library in place of its own."""

    library = "esp_nn" if environment.platform == "esp" else "cmsis_nn"
    optimized = {path.name for path in (KERNELS / library).glob("*.cc")}
    sources = [
        path
        for path in sorted(INTERPRETER.rglob("*.cc"))
        if path.parent.name == library
        or (
            path.parent.name not in ("esp_nn", "cmsis_nn")
            and not (path.parent == KERNELS and path.name in optimized)
        )
    ]
    sources.extend(sorted((ROOT / "src/third_party/tflite_micro/signal").rglob("*.cc")))
    if library == "cmsis_nn":
        sources.extend(sorted((ROOT / "src/third_party/cmsis_nn/Source").rglob("*.c")))
    names = [str(path.relative_to(ROOT / "src")) for path in sources]
    if library == "esp_nn":
        chip = ESP_NN_TARGET_SOURCES.get(environment.sdk_target, ())
        names.extend(f"third_party/esp_nn/src/{name}" for name in (*ESP_NN_SOURCES, *chip))
    return tuple(names)
