/*
 * Band-limited sample-rate converter (windowed sinc, 48 taps, 128 phases with linear phase
 * interpolation, Kaiser beta 8). Converts 44.1/48 kHz from the phone to the rate the S3 clocks
 * (48 or 96 kHz), with a fine ratio trim so the jitter buffer can follow the S3 crystal.
 * Plain C, no ESP-IDF dependencies, so it can be tested on a PC. Used by both chips.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RS_TAPS    48
#define RS_PHASES  128
#define RS_HIST    (RS_TAPS / 2)          /* input frames needed on each side of the position */

void rs_init(void);                       /* builds the coefficient table once */

/* Ring of input frames (int16 stereo). Absolute indices; size must be a power of two. */
typedef struct {
    int16_t (*buf)[2];
    uint32_t mask;
    volatile uint32_t head;               /* written by the producer */
    uint32_t base;                        /* consumer: integer part of the read position */
    uint32_t frac;                        /* consumer: fractional part, 0..2^32-1 */
} rs_ring_t;

/* Produces n output frames (left/right interleaved int32, 24 significant bits left-justified).
   step is input frames per output frame in 32.32 fixed point. Returns frames produced from real
   data (the rest, if the buffer ran dry, is silence). */
size_t rs_process(rs_ring_t *r, uint64_t step, int32_t *out, size_t n, float gain);

/* Input frames available beyond the current read position. */
static inline int32_t rs_fill(const rs_ring_t *r) { return (int32_t)(r->head - r->base); }

/* Float version for the main chip (network audio): same filter, float stereo frames, output
   float stereo interleaved. Produces frames only while there is enough input; returns how many. */
typedef struct {
    float (*buf)[2];
    uint32_t mask;
    volatile uint32_t head;
    uint32_t base;
    uint32_t frac;
} rs_ringf_t;

size_t rs_processf(rs_ringf_t *r, uint64_t step, float *out, size_t n);
static inline int32_t rs_fillf(const rs_ringf_t *r) { return (int32_t)(r->head - r->base); }

#ifdef __cplusplus
}
#endif
