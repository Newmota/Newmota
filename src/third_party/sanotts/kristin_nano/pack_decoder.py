"""Write decoder_f16.bin from sanoTTS' dsp_decoder.npz: usage pack_decoder.py <npz> <bin>.

The order is decoder_weights in nano_voice.c: theta as float32, everything else as float16.
"""

import sys

import numpy as np

BLOCK = ("dw_w", "dw_b", "n_w", "n_b", "p1_w", "p1_b", "p2_w", "p2_b", "gamma")

voice = np.load(sys.argv[1])
names = ["inp_w", "inp_b"]
names += [f"b{block}_{name}" for block in range(3) for name in BLOCK]
names += ["norm_w", "norm_b", "head_w", "head_b"]
with open(sys.argv[2], "wb") as output:
    output.write(voice["theta"].astype("<f4").tobytes())
    for name in names:
        output.write(voice[name].astype("<f2").tobytes())
