# CMSIS-NN

Arm's CMSIS-NN (Apache-2.0, `LICENSE`) from <https://github.com/ARM-software/CMSIS-NN>, commit
`ece8aa0df4bee4fc928c294e18059071649c88bb`, which is the one TensorFlow Lite Micro names for its
kernels. It holds neural-network functions for Cortex-M cores.

| Input | SHA-256 |
| --- | --- |
| `archive/ece8aa0df4bee4fc928c294e18059071649c88bb.tar.gz` | `87dc275472a2e10bbe0e5d79d8f89930b098de78328a7d1b044e48058431db9c` |

The files are the archive's, unchanged, at their original paths. Only the functions that the
kernels below call, and their headers, are kept. Omitted: every other source, `Tests/`,
`Documentation/` and the build files. The library needs no CMSIS-Core headers.

## Consumers

| Consumer | Uses |
| --- | --- |
| [TensorFlow Lite Micro](../tflite_micro/README.md)'s `kernels/cmsis_nn` with `USE_BERRY_TF_LITE` on the RP2350 and BK7258 | The 8-bit functions with the DSP instructions of the Cortex-M33 |

`tools/newmota/tflite.py` compiles every source in `Source/`, and
`src/platform/tflite_micro.cmake` sets the include path and `-O2`.
