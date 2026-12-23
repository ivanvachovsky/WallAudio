#pragma once
/* From two raw microphones to one clean voice signal: average, rumble filter, automatic gain. Plain maths (tests/micdsp_test.c). */
#include <stdint.h>
typedef struct { float x1, x2, y1, y2, env_db, gain_db; } micdsp_t;
void micdsp_init(micdsp_t *s);
void micdsp_run(micdsp_t *s, const int16_t *lr, int16_t *mono, int n);      /* 16 kHz, n = 160 */
