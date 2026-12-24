# /// script
# requires-python = "==3.12.*"
# dependencies = ["numpy>=2", "tensorflow==2.22.1"]
# ///
"""Train the model of examples/tfl/sine.be: float in, 0 to 2 pi, and float out, its sine."""

import os
import sys

os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "2")

import numpy as np
import tensorflow as tf
from tensorflow import keras


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit("usage: sine.py <sine.tflite>")
    keras.utils.set_random_seed(1)
    angles = np.random.default_rng(1).uniform(0, 2 * np.pi, (20000, 1)).astype(np.float32)
    layers = [keras.layers.Dense(16, activation="relu") for _ in range(2)]
    # A fixed batch of one keeps shape computations out of the model.
    source = keras.Input((1,), 1)
    value = source
    for layer in (*layers, keras.layers.Dense(1)):
        value = layer(value)
    model = keras.Model(source, value)
    trained = keras.Sequential([keras.Input((1,)), *model.layers[1:]])
    trained.compile(optimizer=keras.optimizers.Adam(3e-3), loss="mse")
    trained.fit(angles, np.sin(angles), batch_size=64, epochs=30, verbose=2)
    content = tf.lite.TFLiteConverter.from_keras_model(model).convert()
    with open(sys.argv[1], "wb") as file:
        file.write(content)
    interpreter = tf.lite.Interpreter(model_content=content)
    interpreter.allocate_tensors()
    worst = 0.0
    for angle in np.arange(0, 6.3, 0.1, dtype=np.float32):
        interpreter.set_tensor(interpreter.get_input_details()[0]["index"], [[angle]])
        interpreter.invoke()
        result = interpreter.get_tensor(interpreter.get_output_details()[0]["index"])[0, 0]
        worst = max(worst, abs(result - np.sin(angle)))
    print(f"{sys.argv[1]}: {len(content)} bytes, largest error {worst:.3f}")


if __name__ == "__main__":
    main()
