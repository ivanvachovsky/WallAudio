#pragma once
/* Music on the light line. Pure maths, no hardware: also built and tested on a computer (tests/light_test.c). */
#include <stdint.h>
#include <stdbool.h>
typedef struct { float ref_db, lvl, glow; } light_t;
/* db: short-term loudness before volume; dt: seconds since the last call.
   out[i]: colour of light i, counted from the left. style: 1 bar, 2 centre, 3 soft glow. */
bool light_frame(light_t *s, int style, float db, float dt, uint8_t out[][3], int n);
