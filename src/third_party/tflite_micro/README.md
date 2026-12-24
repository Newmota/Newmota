# TensorFlow Lite Micro

Google's interpreter for TensorFlow Lite models on microcontrollers (Apache-2.0, `LICENSE`), with
Espressif's and Arm's optimized kernels. The files come from two archives, because each carries
the kernels of one chip family:

| Input | Taken from it | SHA-256 |
| --- | --- | --- |
| [esp-tflite-micro](https://github.com/espressif/esp-tflite-micro) `v1.4.4`, commit `131773e66a9860ae88a32bde952676af4615f338` (`archive/refs/tags/v1.4.4.tar.gz`) | Interpreter, reference kernels, `kernels/esp_nn`, `signal/`, headers | `36ce0fd02480e1c7f92c22d39365871756f9c416dc1dee381aa1dc1998944198` |
| [tflite-micro](https://github.com/tensorflow/tflite-micro) commit `8efacb0447638d7a29bae947526d27535a4bd1e2` (`archive/<commit>.tar.gz`) | `tensorflow/lite/micro/kernels/cmsis_nn/` only | `c9f1113cb803e82cd7d5a5b9f4e3efb8bc6febfcfe27e051d5faa1378db15247` |

Both have the same upstream sources, so the kernels fit one interpreter. All files are unchanged
and at their original paths. `third_party/flatbuffers/` holds the FlatBuffers headers of the
Espressif archive with their own licence (Apache-2.0).

Omitted: the kernels that no operator below needs, `debug_log.cc`, `micro_time` and
`system_setup`, tests, examples, tools, Python code, gemmlowp and ruy.

## Consumers

| Consumer | Uses |
| --- | --- |
| The Berry module [`TFL`](../../app/services/berry/modules/tfl/README.md) with `USE_BERRY_TF_LITE` | `MicroInterpreter` with a `MicroMutableOpResolver` |

`tools/newmota/tflite.py` lists the compiled sources. A kernel in `kernels/esp_nn/` (ESP, on
[esp-nn](../esp_nn/README.md)) or `kernels/cmsis_nn/` (RP2350 and BK7258, on
[CMSIS-NN](../cmsis_nn/README.md)) replaces the reference kernel of the same file name.
`src/platform/tflite_micro.cmake` sets the include paths and options. `tfl_model.cpp` of the module
implements the library's `DebugLog()` and `DebugVsnprintf()`.

## Operators

Conv2D, DepthwiseConv2D, FullyConnected, MaxPool2D, AveragePool2D, Softmax, Reshape, Quantize,
Dequantize, Relu, Relu6, LeakyRelu, HardSwish, Logistic, Tanh, Add, Sub, Mul, Mean, Pad, PadV2,
Concatenation, StridedSlice, Split, SplitV, Squeeze, ExpandDims, Transpose, Pack, Shape, Maximum,
Minimum, ResizeNearestNeighbor, Svdf, VarHandle, ReadVariable, AssignVariable, CallOnce.

To add one, copy its kernel from the archives above, name it in `tools/newmota/tflite.py` and
register it in `tfl_model.cpp`.
