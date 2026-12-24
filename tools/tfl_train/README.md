# Word model training

`train.py` turns folders of recordings into a TensorFlow Lite model for the Berry module `TFL`
and its `MIC` session. It needs [uv](https://docs.astral.sh/uv/) and a C++ compiler; uv fetches
Python 3.12 and TensorFlow by itself. No account or online service takes part.

```text
recordings/
  on/       anna_1.wav  anna_2.wav  ben.wav
  off/      anna_1.wav  ben.wav
  unknown/  other words and sentences, which should do nothing
  noise/    the room without speech: fan, music, dishes
```

```sh
uv run tools/tfl_train/train.py recordings out --name commands
```

This writes `out/commands.tflite` and the Berry module `out/commands.be` with the word list and the
10-byte microphone descriptor. Upload both, and [`words.be`](../../examples/tfl/words.be) runs them.
`--help` lists the settings of the features and the model.

- **Recordings** are WAV files with 16 kHz, 16 bits and one channel.
  [`wavrec.be`](../../examples/tfl/wavrec.be) makes them on the device, with the microphone that
  listens later. A file may hold one word or many: longer ones are cut into one-second clips at the
  loud places, so leave a second from word to word.
- **The speaker** is the file name up to the first underscore. The accuracy is measured with speakers
  the training never heard. With too few speakers for that the script says so, and its numbers then
  tell nothing about other people.
- **`noise` and `unknown`** are optional, but without them other sounds trigger words more often.
  Without `noise` the script makes its own coloured noise and mains hum.
- **Variants** of each clip are made with a shift, another loudness and added noise.

The features come from the firmware's own `feature_extractor.cpp`, compiled for the computer, so
training and device cannot differ. The accuracy is computed with the quantized model and
TensorFlow's reference kernels, whose rounding is that of the device. It holds for clips like the
recorded ones; how a device hears from across a room shows only there.

A model must fit Berry's `bytes`: 32 KiB, or 1 MiB on a chip with PSRAM. `--width` changes its size.

| File | Purpose |
| --- | --- |
| `train.py` | Reads, splits and varies the recordings, trains, quantizes, reports |
| `host.cpp` | Entry point for the feature extractor on the computer |
| `sine.py` | Trains the model of [`sine.be`](../../examples/tfl/sine.be) |
| `make_reference.py` | Rewrites `tools/tests/tfl_features_reference.h` with Edge Impulse's Python code |
