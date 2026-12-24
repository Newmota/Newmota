# /// script
# requires-python = "==3.12.*"
# dependencies = ["numpy>=2", "tensorflow==2.22.1"]
# ///
"""Train a word recognition model for the Berry module TFL from folders of WAV files."""

from __future__ import annotations

import argparse
import ctypes
import hashlib
import os
import subprocess
import sys
import tempfile
import wave
from collections import Counter
from dataclasses import dataclass
from pathlib import Path

import numpy as np

os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "2")

ROOT = Path(__file__).resolve().parents[2]
RATE = 16000
WINDOW = RATE  # The model hears one second, as TFL's "MIC" session keeps it.
NOISE = "noise"
UNKNOWN = "unknown"
# The operators the firmware links; a model with any other does not load.
OPERATORS = {
    "ADD", "AVERAGE_POOL_2D", "CONCATENATION", "CONV_2D", "DEPTHWISE_CONV_2D", "DEQUANTIZE",
    "EXPAND_DIMS", "FULLY_CONNECTED", "LOGISTIC", "MAX_POOL_2D", "MEAN", "MUL", "PAD", "QUANTIZE",
    "RELU", "RELU6", "RESHAPE", "SOFTMAX",
}  # fmt: skip


@dataclass
class Clip:
    label: str
    speaker: str
    samples: np.ndarray


class Features:
    """The firmware's feature extractor, compiled for this computer."""

    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.frame = args.slice * RATE // 1000
        self.stride = args.stride * RATE // 1000
        self.frames = 1 + (WINDOW - self.frame) // self.stride
        self.per_frame = args.coefficients or args.filters
        self.fft_bits = max(8, (self.frame - 1).bit_length())
        self.folder = tempfile.TemporaryDirectory(prefix="tfl-train-")
        library = Path(self.folder.name) / "features.so"
        subprocess.run(
            [
                os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-shared", "-fPIC",
                "-I", ROOT / "src/app", "-I", ROOT / "src/platform/include",
                "-I", ROOT / "tools/tests/hardware",
                ROOT / "src/app/services/berry/modules/tfl/feature_extractor.cpp",
                ROOT / "tools/tfl_train/host.cpp", "-o", library,
            ],
            check=True,
        )  # fmt: skip
        self.library = ctypes.CDLL(str(library))

    def __call__(self, windows: np.ndarray) -> np.ndarray:
        """Features of int16 windows; each starts with the sample before the window."""

        windows = np.ascontiguousarray(windows, dtype=np.int16)
        shape = (len(windows), self.frames, self.per_frame)
        result = np.zeros(shape, dtype=np.float32)
        count = self.library.tfl_features(
            self.frame, self.stride, 1 << self.fft_bits, self.args.filters,
            self.args.coefficients, self.args.noise_floor,
            ctypes.c_float(self.args.preemphasis / 100),
            windows.ctypes.data_as(ctypes.c_void_p), len(windows), windows.shape[1], self.frames,
            result.ctypes.data_as(ctypes.c_void_p),
        )  # fmt: skip
        if count != self.per_frame:
            raise SystemExit("these feature settings are not possible")
        return result

    def descriptor(self) -> bytes:
        args = self.args
        return bytes(
            [4, 16, args.slice, args.stride, args.filters, args.coefficients, self.fft_bits,
             args.inferences, args.noise_floor, args.preemphasis]
        )  # fmt: skip


def read_wav(path: Path) -> np.ndarray:
    with wave.open(str(path)) as file:
        found = (file.getframerate(), file.getsampwidth() * 8, file.getnchannels())
        if found != (RATE, 16, 1):
            raise SystemExit(f"{path}: needs 16000 Hz, 16 bit, mono, but has {found}")
        return np.frombuffer(file.readframes(file.getnframes()), dtype="<i2")


def split_words(samples: np.ndarray) -> list[np.ndarray]:
    """Cut a recording of many repetitions into one-second clips around the loud places."""

    if len(samples) <= WINDOW * 3 // 2:
        return [samples]
    step = RATE // 100
    blocks = samples[: len(samples) // step * step].reshape(-1, step).astype(np.float32)
    power = (blocks - blocks.mean(axis=1, keepdims=True)) ** 2
    level = np.convolve(power.mean(axis=1), np.ones(30) / 30, mode="same")
    threshold = max(4 * np.percentile(level, 20), level.max() / 20)
    clips = []
    while level.max() > threshold:
        peak = int(level.argmax())
        level[max(0, peak - 60) : peak + 60] = 0  # Words are at least 0.6 s apart.
        start = min(max(0, peak * step - WINDOW // 2), len(samples) - WINDOW)
        clips.append(samples[start : start + WINDOW])
    return clips


def load(folder: Path) -> tuple[list[str], list[Clip]]:
    """One label per subfolder. The speaker is the file name up to the first underscore."""

    labels = sorted(entry.name for entry in folder.iterdir() if entry.is_dir())
    clips = []
    for label in labels:
        for path in sorted((folder / label).glob("*.wav")):
            samples = read_wav(path)
            speaker = path.stem.split("_")[0]
            parts = [samples] if label == NOISE else split_words(samples)
            clips.extend(Clip(label, speaker, part) for part in parts)
    if NOISE not in labels:
        labels = sorted([*labels, NOISE])
    return labels, clips


def split(clips: list[Clip]) -> tuple[dict[str, list[Clip]], bool]:
    """80 % training, 10 % validation, 10 % test, with every speaker in only one of them."""

    def part(key: str) -> str:
        value = int(hashlib.sha256(key.encode()).hexdigest(), 16) % 10
        return {0: "test", 1: "validation"}.get(value, "training")

    words = [clip for clip in clips if clip.label != NOISE]
    by_speaker = {name: [] for name in ("training", "validation", "test")}
    for clip in words:
        by_speaker[part(clip.speaker)].append(clip)
    wanted = {clip.label for clip in words}
    if all({clip.label for clip in group} == wanted for group in by_speaker.values()):
        return by_speaker, True
    by_clip = {name: [] for name in by_speaker}
    for index, clip in enumerate(words):
        by_clip[part(f"{clip.speaker}/{clip.label}/{index}")].append(clip)
    return by_clip, False


def level(samples: np.ndarray) -> float:
    return float(np.sqrt(np.mean(samples.astype(np.float64) ** 2)) + 1e-9)


class Augmenter:
    """Turns clips into model windows: shifted, louder or quieter, and mixed with noise."""

    def __init__(self, noise: list[np.ndarray], args: argparse.Namespace, seed: int) -> None:
        self.noise = noise
        self.args = args
        self.random = np.random.default_rng(seed)

    def noise_window(self) -> np.ndarray:
        """Recorded noise when there is some, else coloured noise with a mains hum; RMS is 1."""

        size = WINDOW + 1
        if self.noise and self.random.random() < 0.8:
            source = self.noise[self.random.integers(len(self.noise))]
            start = self.random.integers(max(1, len(source) - size + 1))
            window = np.resize(source[start : start + size], size).astype(np.float64)
        else:
            spectrum = np.fft.rfft(self.random.normal(size=size))
            slope = self.random.uniform(0, 1.2)
            spectrum /= np.maximum(np.arange(len(spectrum)), 20) ** slope
            window = np.fft.irfft(spectrum, size)
            window /= level(window)
            hum = self.random.choice([50, 60, 100, 120]) * np.arange(size) / RATE
            phase = self.random.random()
            window += self.random.uniform(0, 0.7) * np.sin(2 * np.pi * (hum + phase))
        return window / level(window)

    def place(self, samples: np.ndarray, shift: int) -> np.ndarray:
        """Centre a clip in the window, moved by shift samples."""

        size = WINDOW + 1
        window = np.zeros(size)
        start = (size - len(samples)) // 2 + shift
        first, last = max(0, start), min(size, start + len(samples))
        window[first:last] = samples[first - start : last - start]
        return window

    def word(self, clip: Clip) -> np.ndarray:
        reach = self.args.shift * RATE // 1000
        window = self.place(clip.samples, int(self.random.integers(-reach, reach + 1)))
        loudness = level(clip.samples)
        window += self.noise_window() * loudness * 10 ** (-self.random.uniform(3, 30) / 20)
        return window * 10 ** (self.random.uniform(-12, 6) / 20)

    def quiet(self) -> np.ndarray:
        return self.noise_window() * 32768 * 10 ** (-self.random.uniform(25, 75) / 20)


def windows(
    clips: list[Clip], labels: list[str], augmenter: Augmenter, copies: int
) -> tuple[np.ndarray, np.ndarray]:
    """Model windows and their label numbers; the first copy of each clip is the original."""

    data, targets = [], []
    for clip in clips:
        for copy in range(copies):
            data.append(augmenter.word(clip) if copy else augmenter.place(clip.samples, 0))
            targets.append(labels.index(clip.label))
    words = len({clip.label for clip in clips})
    for _ in range(len(data) // max(1, words)):
        data.append(augmenter.quiet())
        targets.append(labels.index(NOISE))
    return np.clip(np.rint(data), -32768, 32767).astype(np.int16), np.array(targets)


def build_model(features: Features, labels: int, width: int, batch: int | None = None):
    """A small depthwise separable network; every layer becomes a listed operator."""

    from tensorflow import keras

    def activate(value):
        return keras.layers.ReLU()(keras.layers.BatchNormalization()(value))

    source = keras.Input((features.frames * features.per_frame,), batch)
    value = keras.layers.Reshape((features.frames, features.per_frame, 1))(source)
    # MFE has several times more values per slice than MFCC, so it is halved in both directions.
    first = (2, 1) if features.args.coefficients else (2, 2)
    value = activate(keras.layers.Conv2D(width, 3, first, "same", use_bias=False)(value))
    for channels, stride in ((width * 3 // 2, 2), (width * 2, 1), (width * 2, 2), (width * 2, 1)):
        value = activate(keras.layers.DepthwiseConv2D(3, stride, "same", use_bias=False)(value))
        value = activate(keras.layers.Conv2D(channels, 1, use_bias=False)(value))
    value = keras.layers.AveragePooling2D(value.shape[1:3])(value)
    value = keras.layers.Reshape((value.shape[-1],))(value)
    value = keras.layers.Dropout(0.3)(value)
    return keras.Model(source, keras.layers.Dense(labels, activation="softmax")(value))


def convert(model, samples: np.ndarray) -> bytes:
    """Quantize to int8, inputs and outputs included."""

    import tensorflow as tf

    converter = tf.lite.TFLiteConverter.from_keras_model(model)
    converter.optimizations = [tf.lite.Optimize.DEFAULT]
    converter.representative_dataset = lambda: ([row[None]] for row in samples)
    converter.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    converter.inference_input_type = converter.inference_output_type = tf.int8
    return converter.convert()


class QuantizedModel:
    def __init__(self, content: bytes) -> None:
        import tensorflow as tf

        # The reference kernels round as the firmware's do; the fast ones of a PC do not.
        self.interpreter = tf.lite.Interpreter(
            model_content=content,
            experimental_op_resolver_type=tf.lite.experimental.OpResolverType.BUILTIN_REF,
        )
        self.interpreter.allocate_tensors()
        self.input = self.interpreter.get_input_details()[0]
        self.output = self.interpreter.get_output_details()[0]

    def operators(self) -> list[str]:
        names = (entry["op_name"] for entry in self.interpreter._get_ops_details())
        return sorted({name for name in names if name != "DELEGATE"})

    def __call__(self, features: np.ndarray) -> np.ndarray:
        """Probabilities, 0 to 1, computed with the integers the device uses."""

        scale, zero = self.input["quantization"]
        rows = np.clip(np.rint(features / scale) + zero, -128, 127).astype(np.int8)
        results = []
        for row in rows:
            self.interpreter.set_tensor(self.input["index"], row[None])
            self.interpreter.invoke()
            results.append(self.interpreter.get_tensor(self.output["index"])[0])
        scale, zero = self.output["quantization"]
        return (np.array(results, dtype=np.float32) - zero) * scale


def report(title: str, scores: np.ndarray, targets: np.ndarray, labels: list[str]) -> None:
    guesses = scores.argmax(axis=1)
    print(f"\n{title}: {np.mean(guesses == targets):.1%} of {len(targets)} clips are right")
    width = max(len(label) for label in labels)
    print(" " * (width + 2) + " ".join(f"{label[:6]:>6}" for label in labels) + "  <- heard as")
    for index, label in enumerate(labels):
        row = [int(np.sum((targets == index) & (guesses == other))) for other in range(len(labels))]
        print(f"  {label:<{width}}" + " ".join(f"{count:>6}" for count in row))
    others = [labels.index(name) for name in (NOISE, UNKNOWN) if name in labels]
    is_word = ~np.isin(targets, others)
    fired = (scores.max(axis=1) >= 0.8) & ~np.isin(guesses, others)
    hits = np.mean(fired[is_word] & (guesses == targets)[is_word])
    print(f"  with a threshold of 0.8: {hits:.1%} of the words found, ", end="")
    print(f"{np.mean(fired[~is_word]):.1%} of noise and unknown taken for a word")


def berry_module(name: str, labels: list[str], features: Features) -> str:
    words = ", ".join(f'"{label}"' for label in labels)
    ignored = ", ".join(str(labels.index(label)) for label in (NOISE, UNKNOWN) if label in labels)
    return f"""# Word model {name}.tflite, written by tools/tfl_train; use it with: import {name}
var {name} = module("{name}")
{name}.model = "/{name}.tflite"
# The model's outputs in their order; the numbers in 'ignored' are noise and unknown words.
{name}.words = [{words}]
{name}.ignored = [{ignored}]
# {features.args.slice} ms slices every {features.args.stride} ms, {features.args.filters} filters, \
{features.args.coefficients} coefficients
{name}.descriptor = bytes("{features.descriptor().hex().upper()}")
return {name}
"""


def parse_arguments() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recordings", type=Path, help="folder with one subfolder per word")
    parser.add_argument("output", type=Path, help="folder for the model and the Berry module")
    parser.add_argument("--name", default="words", help="file name of both (default: words)")
    parser.add_argument("--slice", type=int, default=32, help="ms per slice")
    parser.add_argument("--stride", type=int, default=32, help="ms from slice to slice")
    parser.add_argument("--filters", type=int, default=32, help="mel filters")
    parser.add_argument("--coefficients", type=int, default=13, help="MFCC values, 0 for MFE")
    parser.add_argument("--noise-floor", type=int, default=52, help="MFE only: 52 is -52 dB")
    parser.add_argument("--preemphasis", type=int, default=98, help="in hundredths, 0 for none")
    parser.add_argument("--inferences", type=int, default=8, help="most inferences per second")
    parser.add_argument("--shift", type=int, default=150, help="ms a word may be off centre")
    parser.add_argument("--copies", type=int, default=6, help="variants of each training clip")
    parser.add_argument("--width", type=int, default=16, help="channels of the first layer")
    parser.add_argument("--epochs", type=int, default=30)
    return parser.parse_args()


def main() -> None:
    args = parse_arguments()
    features = Features(args)
    labels, clips = load(args.recordings)
    if len(labels) < 2 or not any(clip.label != NOISE for clip in clips):
        raise SystemExit(f"{args.recordings}: needs one folder of WAV files per word")
    noise = [clip.samples for clip in clips if clip.label == NOISE]
    groups, by_speaker = split(clips)
    print("Clips:", dict(Counter(clip.label for clip in clips)))
    speakers = {name: len({clip.speaker for clip in group}) for name, group in groups.items()}
    if by_speaker:
        print("Split by speaker:", speakers)
    else:
        print("Too few speakers: the same voices are in training and test, so the accuracy below")
        print("says nothing about other people.")

    # Recorded noise is shared out by time: training never hears the noise of the test.
    parts = {"training": (0.0, 0.8), "validation": (0.8, 0.9), "test": (0.9, 1.0)}
    data = {}
    for seed, (name, group) in enumerate(groups.items()):
        first, last = parts[name]
        share = [part[int(first * len(part)) : int(last * len(part))] for part in noise]
        augmenter = Augmenter([part for part in share if len(part)], args, seed)
        copies = args.copies if name == "training" else 1
        inputs, targets = windows(group, labels, augmenter, copies)
        data[name] = (features(inputs).reshape(len(inputs), -1), targets)
        if name == "test":
            noisy = [Clip(clip.label, "", augmenter.word(clip)) for clip in group]
            inputs, targets = windows(noisy, labels, augmenter, 1)
            data["noisy"] = (features(inputs).reshape(len(inputs), -1), targets)

    from tensorflow import keras

    keras.utils.set_random_seed(1)
    model = build_model(features, len(labels), args.width)
    steps = args.epochs * (len(data["training"][0]) // 64 + 1)
    model.compile(
        optimizer=keras.optimizers.Adam(keras.optimizers.schedules.CosineDecay(3e-3, steps)),
        loss="sparse_categorical_crossentropy",
        metrics=["accuracy"],
    )
    counts = np.bincount(data["training"][1], minlength=len(labels))
    model.fit(
        *data["training"],
        batch_size=64,
        epochs=args.epochs,
        validation_data=data["validation"],
        class_weight={i: counts.mean() / max(1, count) for i, count in enumerate(counts)},
        verbose=2,
    )

    picks = np.random.default_rng(1).permutation(len(data["training"][0]))[:500]
    # A fixed batch of one keeps shape computations out of the model.
    fixed = build_model(features, len(labels), args.width, 1)
    fixed.set_weights(model.get_weights())
    content = convert(fixed, data["training"][0][picks])
    quantized = QuantizedModel(content)
    missing = set(quantized.operators()) - OPERATORS
    if missing:
        raise SystemExit(f"the firmware lacks these operators: {', '.join(sorted(missing))}")
    title = "Test, speakers not in training" if by_speaker else "Test, speakers also in training"
    for name, note in (("test", ""), ("noisy", ", shifted and with noise")):
        inputs, targets = data[name]
        report(title + note, quantized(inputs), targets, labels)

    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / f"{args.name}.tflite").write_bytes(content)
    (args.output / f"{args.name}.be").write_text(berry_module(args.name, labels, features))
    print(f"\nOperators: {', '.join(quantized.operators())}")
    print(f"{args.output / args.name}.tflite: {len(content)} bytes")
    if len(content) > 32768:
        print("Above 32768 bytes the model loads only on a chip with PSRAM: use --width.")
    print(f"{args.output / args.name}.be: words, descriptor")


if __name__ == "__main__":
    sys.exit(main())
