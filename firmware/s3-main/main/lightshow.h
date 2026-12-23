#pragma once
/* Music on the light line. Pure maths, no hardware: also built and tested on a computer (tests/light_test.c). */
#include <stdint.h>
#include <stdbool.h>
/* The same VU meter as the needles on the box's page (index.html: VU_REF, vuPos, drawMeter): keep the two alike.
   Travel is linear in voltage, 0 VU (= VU_REF_DB RMS) at 71 % of it, +3 VU at the end. */
#define VU_REF_DB -16.0f
typedef struct { float x, v; } light_t;          /* needle position 0..1 and speed */
/* rms_db: loudness of the louder channel over 100 ms, before volume; dt: seconds since the last call.
   out[i]: colour of light i, counted from the left. style: 1 bar, 2 centre, 3 soft glow. False = dark. */
bool light_frame(light_t *s, int style, float rms_db, float dt, uint8_t out[][3], int n);
