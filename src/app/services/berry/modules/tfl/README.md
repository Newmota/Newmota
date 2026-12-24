# Berry TensorFlow Lite

`import TFL` runs one TensorFlow Lite model at a time, on data from a script or on the microphone.
The functions are Tasmota's. `USE_BERRY_TF_LITE` is off by default and available on ESP chips, the
RP2350 and BK7258; it selects Berry. The ESP32-S31 is deferred: the chip is very new and untested, so
the build refuses the feature there for now. The microphone also needs `USE_I2S`, which the
ESP32-C2 lacks. Neither the module nor its examples have run on hardware yet.

| Example | Shows |
| --- | --- |
| [`sine.be`](../../../../../../examples/tfl/sine.be) | The smallest model, without any hardware |
| [`wavrec.be`](../../../../../../examples/tfl/wavrec.be) | `WavRec` records training data to WAV files |
| [`words.be`](../../../../../../examples/tfl/words.be) | Voice control with several words |
| [`digits.be`](../../../../../../examples/tfl/digits.be) | Reading a clock from a picture, with the [`img`](../img/README.md) class |

[`tools/tfl_train`](../../../../../../tools/tfl_train/README.md) trains word models on your computer.

## Functions

| Function | Behaviour |
| --- | --- |
| `begin(type [, descriptor])` | Ends the running session and starts one: `"BUF"` for data from Berry, `"MIC"` for the microphone with a [descriptor](#microphone). `""` only ends the session and frees its memory. Returns `true` on success |
| `load(model, output [, arena])` | Loads a model from `bytes` and returns `true` when it is ready to run. `arena` is the working memory in bytes, 2000 by default. Raises `memory_error` when that much is not free. `output` is there for Tasmota's scripts; `output()` fills its own argument |
| `input(data [, quantize])` | `BUF` only: gives the model its next input. The size must be that of the model's input. `quantize` `true` turns unsigned bytes, such as grey values, into the signed ones of a quantized model. Returns `false` while the last run goes on |
| `output(data)` | Copies a new result into `data` and returns `true`, once per result |
| `log()` | The next message of the model, such as a missing operator, or `nil`. The messages end with the session |
| `stats()` | JSON with the shapes and types of the model, the used arena, the free stack of the tasks, the number of runs and the time of the last one |

The model runs in a task of its own (core 1 on the RP2350), so scripts, web page and network go on
meanwhile. The `bytes` with the model stay in use until the session ends; the module keeps the
garbage collector away from them, but the script must not change them. `bytes` limits a model to
32 KiB, or 1 MiB on a chip with PSRAM.

To find the arena, start with a large one and read `session.used_arena` of `stats()`. The model needs
that size, and up to 16 bytes more for the alignment. With too small an arena `load()` returns
`false` and `log()` tells why. The arena lies in PSRAM where the chip has it.

## Microphone

`MIC` uses the microphone of [`I2SConfig Rx.*`](../../../../drivers/audio/README.md#direction-profiles-and-mode-switching)
with its pins and gain, always at 16 kHz, 16 bits and one channel. No other recording can run at the
same time. The features are those of Edge Impulse's MFE and MFCC blocks, implementation version 4;
a model trained with an older version must be trained again.

The descriptor is Tasmota's, 10 bytes:

| Byte | Meaning |
| --- | --- |
| 0, 1 | Not used. The gain is the one of `I2SConfig` |
| 2 | Frame length in ms |
| 3 | Frame stride in ms |
| 4 | Mel filters |
| 5 | MFCC coefficients, or 0 for MFE |
| 6 | FFT length as a power of two, 8 to 12: 9 means 512 samples. It must cover the frame, 16 samples per ms; the rest of a longer frame is ignored |
| 7 | Runs per second at most |
| 8 | MFE: noise floor in dB below full scale, as a positive number |
| 9 | Pre-emphasis in percent; Edge Impulse's MFE uses 98 |

The model's input must be signed bytes, and its size a multiple of the features of one frame. That
size sets how much sound one run sees. The first run waits for twice that time, until the microphone
has settled.

## Models

The model must be quantized to signed bytes for the microphone; with `BUF` it can also use floats.
The [operators](../../../../../third_party/tflite_micro/README.md#operators) cover the usual
convolutional and dense networks. LSTM, BatchMatMul and TransposeConv are not built in.

## Files

| File | Purpose |
| --- | --- |
| `tfl_module` | The Berry functions |
| `tfl_session` | The session with its inference and capture tasks |
| `tfl_model` | The interpreter, its arena and operators |
| `feature_extractor` | MFE and MFCC of one frame, on the FFT of `drivers/audio/fft.h` |
| `sample_window.h`, `slice_ring.h`, `log_ring.h` | Overlapping frames, and the hand-over of features, results and messages between tasks |

The opt-in `make test-tfl` compares the features with Edge Impulse's own code, checks the ring buffers
and loads a model into arenas of every size.
