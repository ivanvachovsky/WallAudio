/*
 * Input level: brings loud and quiet programmes to the same loudness, like the input trim of a preamplifier.
 * Loudness is measured as in ITU-R BS.1770 (K-weighting, 400 ms blocks, gated). A new station is judged by its first
 * minute; then the gain is LOCKED until another station or source is chosen, so the dynamics stay exactly as they were
 * sent. Measuring goes on, for the next time. A station heard before starts locked at its remembered level.
 * Pure C, no ESP code: tests/level_test.c runs it on a computer.
 */
#pragma once
#include <stddef.h>
#include <stdbool.h>
#define LVC_TARGET  -18.0f            /* LUFS, as ReplayGain; needles below 0, red only on the strongest beats (Ivan, Dec 25: -14 was still "a lot of red") */
#define LVC_MIN     -15.0f
#define LVC_MAX     6.0f
#define LVC_LEARN_S 60.0f             /* seconds of sound */
typedef struct {
    float a[2][2], b[2][3];           /* the two K-weighting filters */
    float z[2][2][2];                 /* [channel][filter][state] */
    float acc, sub[4]; size_t n, n100; int nsub;
    float e, t;                       /* mean energy and the seconds it stands for */
    float peak;                       /* highest sample, forgets slowly */
    float gain_db;                    /* now */
    bool  locked;
} lvc_t;
void  lvc_init(lvc_t *s, float rate);
void  lvc_start(lvc_t *s, bool known, float lufs);     /* a new source; known: its loudness from last time */
bool  lvc_feed(lvc_t *s, const float *lr, size_t frames);   /* before the gain; true: gain_db was updated */
float lvc_loudness(const lvc_t *s);                    /* LUFS, -99 = not known yet */
