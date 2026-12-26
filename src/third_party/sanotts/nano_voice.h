// SPDX-License-Identifier: GPL-3.0-or-later
// Newmota: sanoTTS' nano voices in C, streamed frame by frame. English voice kristin-nano.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NANO_VOICE_SAMPLE_RATE 24000
#define NANO_VOICE_FRAME_SAMPLES 256

#define NANO_VOICE_ID_END 2

typedef struct nano_weights nano_weights;
typedef struct nano_voice nano_voice;

// Text (UTF-8) to phoneme ids; each sentence ends with NANO_VOICE_ID_END. The eSpeak state is a
// zeroed block of espeak_text_state_size() bytes. Returns the number of ids; further text is
// dropped once capacity is reached.
int nano_voice_ids(const char *text, void *espeak_state, uint8_t *ids, int capacity);

// Converts the weights in flash to float, into a block of nano_weights_bytes().
size_t nano_weights_bytes(void);
void nano_weights_load(nano_weights *weights);

// One sentence of count ids needs one block of this size.
size_t nano_voice_bytes(int count);
// Runs the networks over the phonemes and prepares the first frame.
nano_voice *nano_voice_begin(void *memory, const nano_weights *weights, const uint8_t *ids, int count);

// The two stages of a sentence; each may run in its own task.
// Runs the networks for further frames if there is room. False after the last one: the caller must
// not use the voice again.
bool nano_voice_controls(nano_voice *voice);
// Synthesizes the next frame: 0 or NANO_VOICE_FRAME_SAMPLES samples, or one of these.
#define NANO_VOICE_END (-1)
#define NANO_VOICE_WAIT (-2)  // The networks are behind.
int nano_voice_next(nano_voice *voice, int16_t *pcm);

#ifdef __cplusplus
}
#endif
