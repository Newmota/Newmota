// SPDX-License-Identifier: GPL-3.0-or-later
// Newmota: single-precision functions for the networks and the synthesizer, with relative errors
// around 2e-7. The C library's versions take most of the time on the ESP32 otherwise.

#pragma once

#include <stdint.h>

// Unions, as ESP-IDF's PSRAM workaround for the ESP32 keeps the compiler from inlining memcpy.
static inline float float_from_bits(uint32_t bits) {
    const union {
        uint32_t bits;
        float value;
    } u = {.bits = bits};
    return u.value;
}

static inline uint32_t bits_from_float(float value) {
    const union {
        float value;
        uint32_t bits;
    } u = {.value = value};
    return u.bits;
}

// 2^n * e^r with |r| <= ln(2) / 2, the ends saturate.
static inline float fast_exp(float x) {
    x = x < -87.0f ? -87.0f : x > 88.0f ? 88.0f : x;
    const int n = (int)(x * 1.44269504f + (x < 0.0f ? -0.5f : 0.5f));
    const float r = x - (float)n * 0.693359375f + (float)n * 2.12194440e-4f;
    float sum = 1.0f / 720.0f;
    sum = sum * r + 1.0f / 120.0f;
    sum = sum * r + 1.0f / 24.0f;
    sum = sum * r + 1.0f / 6.0f;
    sum = sum * r + 0.5f;
    sum = sum * r + 1.0f;
    sum = sum * r + 1.0f;
    return sum * float_from_bits((uint32_t)(n + 127) << 23);
}

// Natural logarithm of a normal number above 0: 2 * atanh((m - 1) / (m + 1)) for the mantissa m.
static inline float fast_log(float x) {
    const uint32_t bits = bits_from_float(x);
    int exponent = (int)(bits >> 23) - 127;
    float m = float_from_bits((bits & 0x7fffffu) | 0x3f800000u);
    if (m > 1.41421356f) {
        m *= 0.5f;
        exponent++;
    }
    const float s = (m - 1.0f) / (m + 1.0f), z = s * s;
    return (float)exponent * 0.693147181f +
           2.0f * s * (1.0f + z * (1.0f / 3.0f + z * (1.0f / 5.0f + z * (1.0f / 7.0f))));
}

// 1 / sqrt(x) by Newton's method.
static inline float fast_rsqrt(float x) {
    float y = float_from_bits(0x5f3759dfu - (bits_from_float(x) >> 1));
    for (int i = 0; i < 3; i++) {
        y *= 1.5f - 0.5f * x * y * y;
    }
    return y;
}

// x * (1 + erf(x / sqrt(2))) / 2, erf by Abramowitz and Stegun 7.1.26.
static inline float fast_gelu(float x) {
    const float z = (x < 0.0f ? -x : x) * 0.707106781f;
    const float t = 1.0f / (1.0f + 0.3275911f * z);
    float sum = 1.061405429f;
    sum = sum * t - 1.453152027f;
    sum = sum * t + 1.421413741f;
    sum = sum * t - 0.284496736f;
    sum = sum * t + 0.254829592f;
    const float tail = 0.5f * sum * t * fast_exp(-z * z);
    return x * (x < 0.0f ? tail : 1.0f - tail);
}

static inline float fast_silu(float x) {
    return x / (1.0f + fast_exp(-x));
}
