# sanoTTS

The voice `kristin-nano` of [sanoTTS](https://github.com/ampixa/sanoTTS): English, 24 kHz mono.
`USE_AUDIO_SANOTTS` compiles it for `I2SSay`.

| File | Origin |
| --- | --- |
| `snt_tiny.c`, `snt_tiny.h` | The synthesizer from `mcu/` of commit `9d25bf9d` (MIT, `LICENSE.MIT`), patched as listed below |
| `nano_voice.c`, `nano_voice.h` | Newmota's C port of `pypkg/sanotts/nano.py` and `nano_dsp.py`: the two networks, run eight frames at a time (GPL-3.0-or-later) |
| `fast_math.h` | Newmota's exponential, logarithm, inverse square root, GELU and SiLU (GPL-3.0-or-later) |
| `nano_voice_ids.c` | Newmota's C port of `pypkg/sanotts/piper_front.py`: phoneme ids from [eSpeak NG](../espeak_ng/README.md) (GPL-3.0-or-later) |
| `kristin_nano/front_q8.bin`, `nano_q8_meta.h` | Unchanged from `en-kristin-nano` at `huggingface.co/ampixa/sanoTTS` |
| `kristin_nano/decoder_f16.bin` | `dsp_decoder.npz` of the same voice, packed by `pack_decoder.py` |

The GPL text is in [`../espeak_ng/COPYING`](../espeak_ng/COPYING). The voice was trained on public
domain recordings from LibriVox. `nano_voice.c` includes `snt_tiny.c` for its per-frame functions, so
`snt_tiny.c` is not compiled on its own.

The weights are converted to float once per text: 439 KB in PSRAM, as they do not fit in flash in that
form. The networks and the synthesizer may run in two tasks, with a ring of 32 control frames between
them. The dot products and the FFT come from [esp-dsp](../esp_dsp/README.md), on the BK7258 from
[CMSIS-DSP](../cmsis_dsp/README.md). The BK7258 does not cache PSRAM, so there the networks copy each
block of rows and weights to a 5 KB buffer on the stack first.

## Patches to `snt_tiny.c`

Marked `Newmota` in the source. They only make it faster:

- The complex FFT is esp-dsp's kernel, with a C loop for ESP chips without one, or CMSIS-DSP's on the
  BK7258. It works in a 4 KB buffer on the stack: the assembly lacks the workaround that writes to PSRAM
  need on ESP32 before revision 3, and the BK7258 does not cache PSRAM. `snt_tiny_rfft()` and
  `snt_tiny_irfft()` take esp-dsp's twiddle table, which the arena holds; CMSIS-DSP has its own.
- `fast_math.h` and a table-based sine and cosine replace the C library in the loops.
- Harmonics that are faded out are skipped.
- The sums of squared windows are computed once per sentence, the band positions in float.
- `synth_frame()` no longer searches its buffers for non-finite values.

| Input | SHA-256 |
| --- | --- |
| `front_q8.bin` | `3fb3bd3abad35e2390a52d86a0b627e9099f37e6a8f0593582a5e7fbe62cb1b1` |
| `nano_q8_meta.h` | `f0828cddcee97ea372fb26a6ec5bd9fc43bdd299cbabcda7be1c08e0292d9c79` |
| `dsp_decoder.npz` | `98378f23d19f5db2e7090ae01097f497891d5d053ef1c392b6abb9550baa0770` |
