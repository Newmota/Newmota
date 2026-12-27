// SPDX-License-Identifier: GPL-3.0-or-later
// Newmota: C port of sanoTTS' nano voices, pypkg/sanotts/nano.py (int8 front: durations and mel
// frames) and nano_dsp.py (float16 decoder: 66 controls per frame), with the fixed sizes of
// kristin-nano. The synthesizer is snt_tiny.c, included for its per-frame functions.
//
// The weights are converted to float once per text. The frame networks run CHUNK frames at a time,
// so the weights cross the cache once per chunk. Every level is a ring of rows; a layer computes a
// row once the rows to its right exist.

#include "snt_tiny.c"

#include <stdatomic.h>
#include <stdbool.h>

#include "nano_q8_meta.h"
#include "nano_voice.h"

#ifdef ESP_PLATFORM
#include "dsps_dotprod.h"
#else
#include "dsp/basic_math_functions.h"
#endif

enum {
    DUR = NANO_DUR_HIDDEN,
    AC = NANO_AC_HIDDEN,
    MELS = NANO_MELS,
    DIM = 48,    // Decoder width
    HIDDEN = 96, // of its blocks
    BLOCKS = 3,  // of each network
    CHUNK = 8,   // Frames per run, a power of two
    ROWS = 32,   // A chunk and the first run's lookahead, or four chunks of controls
};

// The decoder in flash. Weights are in the order output, input, tap.
typedef struct {
    uint16_t dw_w[DIM][5], dw_b[DIM], n_w[DIM], n_b[DIM];
    uint16_t p1_w[HIDDEN][DIM], p1_b[HIDDEN], p2_w[DIM][HIDDEN], p2_b[DIM], gamma[DIM];
} packed_block;

typedef struct {
    float theta[SNT_TINY_N_HARM];
    uint16_t in_w[DIM][MELS][3], in_b[DIM];
    packed_block block[BLOCKS];
    uint16_t norm_w[DIM], norm_b[DIM], head_w[SNT_TINY_N_OUT][DIM], head_b[SNT_TINY_N_OUT];
} packed_decoder;

// nano_voice_data.S
extern const uint8_t nano_voice_front[];
extern const packed_decoder nano_voice_decoder;

#define FRONT_FLOATS(offset) ((const float *)(const void *)(nano_voice_front + (offset)))

// A dense layer over one or more rows. Weights are in the order output, tap, input.
typedef struct {
    const float *weights;
    const float *bias;
} layer;

typedef struct {
    layer c0, c1;
    float scale;
} residual_block;

typedef struct {
    const float *dw_w, *dw_b, *n_w, *n_b;
    layer p1, p2;
    const float *gamma;
} decoder_block;

struct nano_weights {
    layer dur_in, dur_out, token_in, frame_in, mel, in, head;
    residual_block dur[BLOCKS], token[BLOCKS], frame[BLOCKS];
    decoder_block block[BLOCKS];
    const float *norm_w, *norm_b;
    float values[(DUR + 3) * DUR + DUR + (AC + 2) * AC + (AC + 3) * AC + AC * MELS +
                 2 * BLOCKS * 3 * (DUR * DUR + 2 * AC * AC) +
                 (sizeof(packed_decoder) - sizeof(((packed_decoder *)0)->theta)) / sizeof(uint16_t) +
                 1];  // esp-dsp's dot product reads one more.
};

// An int8 layer of the front with a scale per output; its biases stay in flash.
static layer front_layer(float **next, int weights, int scales, int biases, int stride, int width, int taps,
                         int outputs) {
    const layer result = {*next, FRONT_FLOATS(biases)};
    for (int o = 0; o < outputs; o++) {
        const int8_t *q = (const int8_t *)nano_voice_front + weights + o * stride;
        for (int c = 0; c < width; c++) {
            for (int k = 0; k < taps; k++) {
                (*next)[k * width + c] = (float)*q++ * FRONT_FLOATS(scales)[o];
            }
        }
        *next += taps * width;
    }
    return result;
}

#define FRONT(name, width, taps, outputs)                                                         \
    front_layer(&next, NOFF_##name##_W8, NOFF_##name##_SCALE, NOFF_##name##_BIAS, NANO_##name##_N16, \
                width, taps, outputs)
#define FRONT_BLOCK(name, width)                                               \
    (residual_block) {                                                         \
        FRONT(name##_C0, width, 3, width), FRONT(name##_C1, width, 3, width), \
            *FRONT_FLOATS(NOFF_##name##_SCALE_F32)                             \
    }

// float16 values of the decoder.
static const float *decoder_floats(float **next, const uint16_t *h, int width, int taps, int outputs) {
    const float *result = *next;
    for (int o = 0; o < outputs; o++) {
        for (int c = 0; c < width; c++) {
            for (int k = 0; k < taps; k++) {
                (*next)[k * width + c] = h2f(*h++);
            }
        }
        *next += taps * width;
    }
    return result;
}

size_t nano_weights_bytes(void) {
    return sizeof(nano_weights);
}

void nano_weights_load(nano_weights *w) {
    const packed_decoder *d = &nano_voice_decoder;
    float *next = w->values;
    w->dur_in = FRONT(DUR_PROJ, DUR + 3, 1, DUR);
    w->dur[0] = FRONT_BLOCK(DUR_B0, DUR);
    w->dur[1] = FRONT_BLOCK(DUR_B1, DUR);
    w->dur[2] = FRONT_BLOCK(DUR_B2, DUR);
    w->dur_out = FRONT(DUR_OUT, DUR, 1, 1);
    w->token_in = FRONT(AC_TPROJ, AC + 2, 1, AC);
    w->token[0] = FRONT_BLOCK(AC_TB0, AC);
    w->token[1] = FRONT_BLOCK(AC_TB1, AC);
    w->token[2] = FRONT_BLOCK(AC_TB2, AC);
    w->frame_in = FRONT(AC_FPROJ, AC + 3, 1, AC);
    w->frame[0] = FRONT_BLOCK(AC_FB0, AC);
    w->frame[1] = FRONT_BLOCK(AC_FB1, AC);
    w->frame[2] = FRONT_BLOCK(AC_FB2, AC);
    w->mel = FRONT(AC_OUT, AC, 1, MELS);

    w->in.weights = decoder_floats(&next, d->in_w[0][0], MELS, 3, DIM);
    w->in.bias = decoder_floats(&next, d->in_b, DIM, 1, 1);
    for (int b = 0; b < BLOCKS; b++) {
        const packed_block *from = &d->block[b];
        decoder_block *to = &w->block[b];
        to->dw_w = decoder_floats(&next, from->dw_w[0], DIM, 5, 1);
        to->dw_b = decoder_floats(&next, from->dw_b, DIM, 1, 1);
        to->n_w = decoder_floats(&next, from->n_w, DIM, 1, 1);
        to->n_b = decoder_floats(&next, from->n_b, DIM, 1, 1);
        to->p1.weights = decoder_floats(&next, from->p1_w[0], DIM, 1, HIDDEN);
        to->p1.bias = decoder_floats(&next, from->p1_b, HIDDEN, 1, 1);
        to->p2.weights = decoder_floats(&next, from->p2_w[0], HIDDEN, 1, DIM);
        to->p2.bias = decoder_floats(&next, from->p2_b, DIM, 1, 1);
        to->gamma = decoder_floats(&next, from->gamma, DIM, 1, 1);
    }
    w->norm_w = decoder_floats(&next, d->norm_w, DIM, 1, 1);
    w->norm_b = decoder_floats(&next, d->norm_b, DIM, 1, 1);
    w->head.weights = decoder_floats(&next, d->head_w[0], DIM, 1, SNT_TINY_N_OUT);
    w->head.bias = decoder_floats(&next, d->head_b, SNT_TINY_N_OUT, 1, 1);
}

// Rows of one level; mask is -1 for a plain array and rows - 1 for a ring.
typedef struct {
    float *data;
    int width;
    int mask;
    int end;  // Rows computed so far
} level;

struct nano_voice {
    const nano_weights *weights;
    snt_tiny_model model;
    synth out;
    int16_t *pcm;
    int samples;
    int total;          // Frames
    _Atomic int ready;  // Those with controls, written by the networks' task
    _Atomic int frame;  // The synthesizer's next one, written by its task
    int token;    // Phoneme of the next row of x[0]
    int in_token; // and the frame within it
    const uint8_t *duration;
    level tokens;
    level in, x[BLOCKS + 1], y[BLOCKS], mel, d[BLOCKS + 1], u, h, controls;
    float in_rows[ROWS][AC + 3];
    float x_rows[BLOCKS + 1][ROWS][AC];
    float y_rows[BLOCKS][ROWS][AC];
    float mel_rows[ROWS][MELS];
    float d_rows[BLOCKS + 1][ROWS][DIM];
    float u_rows[ROWS][DIM];
    float h_rows[ROWS][HIDDEN];
    float controls_rows[ROWS][SNT_TINY_N_OUT];
};

static float *row(const level *rows, int index) {
    return rows->data + (size_t)(index & rows->mask) * (size_t)rows->width;
}

// Computes rows [to->end, end) of a layer that reads `taps` rows of `from`, starting `left` rows
// before its own. Rows outside [0, total) are the edge row (the decoder) or zeros (the front).
static void dense(const layer *l, const level *from, int taps, int left, int total, bool edge, level *to,
                  int end) {
#ifdef ESP_PLATFORM
    const float *weights = l->weights;
    const int width = from->width;
    for (int o = 0; o < to->width; o++) {
        for (int t = to->end; t < end; t++) {
            float sum = l->bias[o];
            for (int k = 0; k < taps; k++) {
                int r = t - left + k;
                float part;
                if (r < 0 || r >= total) {
                    if (!edge) {
                        continue;
                    }
                    r = r < 0 ? 0 : total - 1;
                }
                dsps_dotprod_f32(row(from, r), weights + k * width, &part, width);
                sum += part;
            }
            row(to, t)[o] = sum;
        }
        weights += taps * width;
    }
#else
    // The BK7258 does not cache PSRAM, so CHUNK rows and the weights of each output are copied to the stack, in
    // internal RAM. The copied rows are in sequence: one dot product covers all taps.
    const int width = from->width, size = taps * width;
    float rows[(CHUNK + 2) * MELS], weights[3 * MELS];  // The widest layer has MELS inputs and three taps.
    for (int t = to->end; t < end; t += CHUNK) {
        const int count = end - t < CHUNK ? end - t : CHUNK;
        for (int i = 0; i < count + taps - 1; i++) {
            const int r = t - left + i;
            if (edge || (r >= 0 && r < total)) {
                memcpy(rows + i * width, row(from, r < 0 ? 0 : r >= total ? total - 1 : r), (size_t)width * sizeof(float));
            } else {
                memset(rows + i * width, 0, (size_t)width * sizeof(float));
            }
        }
        for (int o = 0; o < to->width; o++) {
            memcpy(weights, l->weights + o * size, (size_t)size * sizeof(float));
            for (int i = 0; i < count; i++) {
                float sum;
                arm_dot_prod_f32(rows + i * width, weights, (uint32_t)size, &sum);
                row(to, t + i)[o] = l->bias[o] + sum;
            }
        }
    }
#endif
}

// to = from + scale * c1(silu(c0(from))), c0 up to y_end and c1 up to end.
static void front_residual(const residual_block *b, const level *from, level *y, level *to, int total,
                           int y_end, int end) {
    dense(&b->c0, from, 3, 1, total, false, y, y_end);
    for (int t = y->end; t < y_end; t++) {
        float *values = row(y, t);
        for (int c = 0; c < y->width; c++) {
            values[c] = fast_silu(values[c]);
        }
    }
    y->end = y_end;
    dense(&b->c1, y, 3, 1, total, false, to, end);
    for (int t = to->end; t < end; t++) {
        const float *in = row(from, t);
        float *out = row(to, t);
        for (int c = 0; c < to->width; c++) {
            out[c] = in[c] + b->scale * out[c];
        }
    }
    to->end = end;
}

static void layer_norm(float *x, const float *w, const float *b) {
    float mean = 0.0f, variance = 0.0f;
    for (int c = 0; c < DIM; c++) {
        mean += x[c];
    }
    mean *= 1.0f / DIM;
    for (int c = 0; c < DIM; c++) {
        variance += (x[c] - mean) * (x[c] - mean);
    }
    const float scale = fast_rsqrt(variance * (1.0f / DIM) + 1e-5f);
    for (int c = 0; c < DIM; c++) {
        x[c] = (x[c] - mean) * scale * w[c] + b[c];
    }
}

// ConvNeXt: to = from + gamma * p2(gelu(p1(norm(depthwise(from))))).
static void decoder_residual(nano_voice *v, const decoder_block *b, const level *from, level *to, int end) {
    v->u.end = v->h.end = to->end;
    for (int t = to->end; t < end; t++) {
        const float *in[5], *w = b->dw_w;
        float *out = row(&v->u, t);
        for (int k = 0; k < 5; k++) {
            const int r = t - 3 + k;
            in[k] = row(from, r < 0 ? 0 : r >= v->total ? v->total - 1 : r);
        }
        for (int c = 0; c < DIM; c++) {
            out[c] = b->dw_b[c] + w[c] * in[0][c] + w[DIM + c] * in[1][c] + w[2 * DIM + c] * in[2][c] +
                     w[3 * DIM + c] * in[3][c] + w[4 * DIM + c] * in[4][c];
        }
        layer_norm(out, b->n_w, b->n_b);
    }
    dense(&b->p1, &v->u, 1, 0, v->total, true, &v->h, end);
    for (int t = to->end; t < end; t++) {
        float *values = row(&v->h, t);
        for (int c = 0; c < HIDDEN; c++) {
            values[c] = fast_gelu(values[c]);
        }
    }
    dense(&b->p2, &v->h, 1, 0, v->total, true, to, end);
    for (int t = to->end; t < end; t++) {
        const float *in = row(from, t);
        float *out = row(to, t);
        for (int c = 0; c < DIM; c++) {
            out[c] = in[c] + b->gamma[c] * out[c];
        }
    }
    to->end = end;
}

static int until(const nano_voice *v, int end) {
    return end < v->total ? end : v->total;
}

// Controls of the next CHUNK frames.
static void next_controls(nano_voice *v) {
    const nano_weights *w = v->weights;
    const int end = v->controls.end + CHUNK;
    const int mel_end = until(v, end + 1 + BLOCKS);  // One frame of lookahead per decoder layer
    const int in_end = until(v, mel_end + 2 * BLOCKS);  // and two per front block.

    for (int t = v->in.end; t < in_end; t++) {
        const int frames = v->duration[v->token];
        float *in = row(&v->in, t);
        memcpy(in, row(&v->tokens, v->token), AC * sizeof(float));
        in[AC] = in[AC + 1] = 0.0f;
        in[AC + 2] = frames > 1 ? (float)v->in_token / (float)(frames - 1) : 0.0f;
        if (++v->in_token == frames) {
            v->in_token = 0;
            v->token++;
        }
    }
    dense(&w->frame_in, &v->in, 1, 0, v->total, false, &v->x[0], in_end);
    v->in.end = v->x[0].end = in_end;
    for (int b = 0; b < BLOCKS; b++) {
        const int block_end = mel_end + 2 * (BLOCKS - 1 - b);
        front_residual(&w->frame[b], &v->x[b], &v->y[b], &v->x[b + 1], v->total, until(v, block_end + 1),
                       until(v, block_end));
    }
    dense(&w->mel, &v->x[BLOCKS], 1, 0, v->total, false, &v->mel, mel_end);
    for (int t = v->mel.end; t < mel_end; t++) {
        float *mel_row = row(&v->mel, t);
        for (int c = 0; c < MELS; c++) {
            mel_row[c] = (mel_row[c] + 4.0f) * 0.25f;
        }
    }
    v->mel.end = mel_end;

    const int first_end = until(v, end + BLOCKS), last_end = until(v, end);
    dense(&w->in, &v->mel, 3, 1, v->total, true, &v->d[0], first_end);
    v->d[0].end = first_end;
    for (int b = 0; b < BLOCKS; b++) {
        decoder_residual(v, &w->block[b], &v->d[b], &v->d[b + 1], until(v, end + BLOCKS - 1 - b));
    }
    for (int t = v->controls.end; t < last_end; t++) {
        memcpy(row(&v->u, t), row(&v->d[BLOCKS], t), DIM * sizeof(float));
        layer_norm(row(&v->u, t), w->norm_w, w->norm_b);
    }
    dense(&w->head, &v->u, 1, 0, v->total, true, &v->controls, last_end);
    v->controls.end = last_end;
}

// One network over all phonemes: the embedding of each and its hint, then the residual blocks.
// Leaves the result in x.
static void run_tokens(const layer *in_layer, const residual_block *blocks, const uint8_t *ids, int count,
                       size_t embedding, const uint8_t *duration, level *x, level *y, level *z) {
    const int width = x->width;
    level in = {y->data, width + (duration != NULL ? 2 : 3), -1, 0};
    for (int t = 0; t < count; t++) {
        float *values = row(&in, t);
        memcpy(values, nano_voice_front + embedding + (size_t)ids[t] * (size_t)width * sizeof(float),
               (size_t)width * sizeof(float));
        values[width] = 0.0f;
        if (duration != NULL) {
            values[width + 1] = log1pf(duration[t]) / log1pf(NANO_DUR_MAX_DURATION);
        } else {
            values[width + 1] = 0.0f;
            values[width + 2] = 1.0f;
        }
    }
    x->end = 0;
    dense(in_layer, &in, 1, 0, count, false, x, count);
    for (int b = 0; b < BLOCKS; b++) {
        y->end = z->end = 0;
        front_residual(&blocks[b], x, y, z, count, count, count);
        level swap = *x;
        *x = *z;
        *z = swap;
    }
}

static int store(const float *samples, int count, void *user) {
    nano_voice *v = user;
    for (int i = 0; i < count; i++) {
        const float sample = samples[i] * (2.0f * 32767.0f);  // The voice peaks near half of full scale.
        v->pcm[i] = (int16_t)(sample > 32767.0f ? 32767.0f : sample < -32768.0f ? -32768.0f : sample);
    }
    v->samples = count;
    return 0;
}

static void set_model(snt_tiny_model *m) {
    memset(m, 0, sizeof(*m));
    m->blob = m->theta = (const uint8_t *)nano_voice_decoder.theta;
    m->vocab = NANO_VOCAB;
    m->e = m->d = m->kern = m->mult = 1;  // The network of snt_tiny.c stays unused.
    m->harm_bands = 40;
    m->noise_bands = 24;
    m->noise_fft = 512;
    m->minphase = m->mp_noclamp = 1;
}

static size_t align(size_t bytes) {
    return (bytes + ALIGN - 1) & ~(size_t)(ALIGN - 1);
}

size_t nano_voice_bytes(int count) {
    snt_tiny_model m;
    size_t arena = 0;
    set_model(&m);
    snt_tiny_arena_bytes(&m, 1, NANO_VOICE_FRAME_SAMPLES, &arena);
    // The arena starts at an aligned address. Two levels of phoneme states, one of layer inputs, and
    // the durations.
    return sizeof(nano_voice) + ALIGN + align(arena) + (size_t)count * ((AC + AC + AC + 3) * sizeof(float) + 1);
}

nano_voice *nano_voice_begin(void *memory, const nano_weights *weights, const uint8_t *ids, int count) {
    nano_voice *v = memory;
    uint8_t *arena = (uint8_t *)align((uintptr_t)(v + 1));
    snt_tiny_params params;
    layout l;
    memset(v, 0, sizeof(*v));
    v->weights = weights;
    set_model(&v->model);
    plan(&v->model, 1, NANO_VOICE_FRAME_SAMPLES, &l);

    float *states = (float *)(void *)(arena + align(l.total));
    level x = {states, DUR, -1, 0}, z = {states + count * AC, DUR, -1, 0};
    level y = {states + 2 * count * AC, DUR, -1, 0};
    uint8_t *duration = (uint8_t *)(y.data + count * (AC + 3));
    run_tokens(&weights->dur_in, weights->dur, ids, count, NOFF_DUR_EMB_F32, NULL, &x, &y, &z);
    level log_duration = {y.data, 1, -1, 0};
    dense(&weights->dur_out, &x, 1, 0, count, false, &log_duration, count);
    for (int t = 0; t < count; t++) {
        const float frames = round_half_even(expf(log_duration.data[t]));
        duration[t] = frames < 1.0f                      ? 1
                      : frames > NANO_DUR_MAX_DURATION ? NANO_DUR_MAX_DURATION
                                                         : (uint8_t)frames;
        v->total += duration[t];
    }
    x.width = y.width = z.width = AC;
    run_tokens(&weights->token_in, weights->token, ids, count, NOFF_AC_EMB_F32, duration, &x, &y, &z);

    v->duration = duration;
    v->tokens = x;
    v->in = (level){v->in_rows[0], AC + 3, ROWS - 1, 0};
    for (int b = 0; b <= BLOCKS; b++) {
        v->x[b] = (level){v->x_rows[b][0], AC, ROWS - 1, 0};
        v->d[b] = (level){v->d_rows[b][0], DIM, ROWS - 1, 0};
    }
    for (int b = 0; b < BLOCKS; b++) {
        v->y[b] = (level){v->y_rows[b][0], AC, ROWS - 1, 0};
    }
    v->mel = (level){v->mel_rows[0], MELS, ROWS - 1, 0};
    v->u = (level){v->u_rows[0], DIM, ROWS - 1, 0};
    v->h = (level){v->h_rows[0], HIDDEN, ROWS - 1, 0};
    v->controls = (level){v->controls_rows[0], SNT_TINY_N_OUT, ROWS - 1, 0};

    snt_tiny_default_params(&params);
    synth_init(&v->out, &v->model, &params, v->total, arena, &l, store, v);
    return v;
}

bool nano_voice_controls(nano_voice *v) {
    if (v->controls.end - atomic_load_explicit(&v->frame, memory_order_acquire) > ROWS - CHUNK) {
        return true;
    }
    next_controls(v);
    const int ready = v->controls.end;
    const bool more = ready < v->total;
    // Once the last frame is ready, the other task may free the voice.
    atomic_store_explicit(&v->ready, ready, memory_order_release);
    return more;
}

int nano_voice_next(nano_voice *v, int16_t *pcm) {
    const int frame = atomic_load_explicit(&v->frame, memory_order_relaxed);
    if (frame == v->total) {
        return NANO_VOICE_END;
    }
    if (frame == atomic_load_explicit(&v->ready, memory_order_acquire)) {
        return NANO_VOICE_WAIT;
    }
    v->pcm = pcm;
    v->samples = 0;
    synth_frame(&v->out, frame, row(&v->controls, frame));
    atomic_store_explicit(&v->frame, frame + 1, memory_order_release);
    return v->samples;
}
