/*
 * 10-band graphic equaliser: one peaking filter per octave band (31 Hz .. 16 kHz, Q 1.41, the usual
 * graphic-EQ width), stereo, float. Plain C with no ESP-IDF dependencies so it can be tested on a PC.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define EQ_BANDS 10

typedef struct { float b0, b1, b2, a1, a2; } eq_coef_t;

typedef struct {
    eq_coef_t c[EQ_BANDS];
    uint8_t   used[EQ_BANDS];     /* bands set to 0 dB are skipped */
    bool      bypass;             /* every band at 0 dB */
    float     peak;               /* largest gain of the whole curve (linear, >= 1) */
} eq_design_t;

typedef struct { float z1[2], z2[2]; } eq_state_t;   /* per band, per channel */

/* Builds the filters for gains in dB (-12..+12) at sample rate fs. */
void  eq_design(eq_design_t *d, const int8_t db[EQ_BANDS], float fs);

/* Gain of the whole curve at frequency f (linear). */
float eq_response(const eq_design_t *d, float f, float fs);

/* Filters interleaved stereo float samples in place. st holds EQ_BANDS states. */
void  eq_process(const eq_design_t *d, eq_state_t st[EQ_BANDS], float *lr, size_t frames);

extern const float eq_band_hz[EQ_BANDS];
