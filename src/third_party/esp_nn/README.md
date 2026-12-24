# ESP-NN

Espressif's ESP-NN v1.6.0 (Apache-2.0, `LICENSE`) from <https://github.com/espressif/esp-nn>,
tag `v1.6.0`, commit `9f16d67ff3fd238976f39904f8afcd8f6a1f43f6`. It holds neural-network
functions for signed 8-bit data in C, with assembly for the ESP32-S3 and P4.

| Input | SHA-256 |
| --- | --- |
| `esp-nn-1.6.0.tar.gz` (`archive/refs/tags/v1.6.0.tar.gz`) | `9ca3bdd1fa2cfa8eba8dfd8b3a8aa386b5f691ff5e29cb229a96d3ea8c4faf55` |

`include/` and `src/` are the archive's, complete and unchanged. Omitted: `bench_app/`,
`test_app/`, `tests/`, `docs/`, `tools/`, the component files and `Kconfig`.

## Consumers

| Consumer | Uses |
| --- | --- |
| [TensorFlow Lite Micro](../tflite_micro/README.md)'s `kernels/esp_nn` with `USE_BERRY_TF_LITE` on ESP | Convolution, depthwise convolution, fully connected, pooling, softmax, activation and element-wise functions |

`tools/newmota/tflite.py` lists the sources: the C versions for every chip and the assembly of the
S3 and P4; TFL on the ESP32-S31 is deferred. `src/platform/tflite_micro.cmake` sets
`CONFIG_NN_OPTIMIZED=1`, which selects the functions of the chip, and turns off the warning about
unused functions in the library's headers.

The kernels for the classic ESP32's MAC16 unit are here but not compiled: they need up to about
16 KB more working memory for a model, which an ESP32 without PSRAM rather keeps.
