#pragma once
/* Music on the light line. Pure maths, no hardware: also built and tested on a computer (tests/light_test.c). */
#include <stdint.h>
#include <stdbool.h>
/* The same VU meter as the needles on the box's page (index.html: VU_REF, vuPos, drawMeter): keep the two alike.
   Travel is linear in voltage, 0 VU (= VU_REF_DB RMS) at 71 % of it, +3 VU at the end. */
#define VU_REF_DB -16.0f
typedef struct { float x[3], v[3]; float glow; } light_t;   /* needles: louder side, left, right (0..1) and speeds */
/* l_db, r_db: loudness over 100 ms, before volume; bal_l, bal_r: gains of the balance slider (0..1); dt: seconds since the last call.
   out[i]: colour of light i, counted from the left. False = dark.
   style 1 bar: the louder needle, from the left. 2 centre: left half = left needle, right half = right needle,
   after the balance slider. 3 soft glow: the whole line in one warm colour, swelling slowly with the music. */
/* Equalizer style: 10 bands on n lights, bass left; the colour tells the band's gain (blue down, green 0, red up). */
void light_eq(const int8_t db[10], uint8_t out[][3], int n);
bool light_frame(light_t *s, int style, float l_db, float r_db, float bal_l, float bal_r, float dt, uint8_t out[][3], int n);
