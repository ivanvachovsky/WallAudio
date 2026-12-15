/* PC test for eq.c: curve at band centres for each preset, a real sine through the filters vs the
   computed curve, and stability. gcc -O2 -I../main eq_test.c ../main/eq.c -lm */
#include <stdio.h>
#include <math.h>
#include <string.h>
#include "eq.h"
static const char *names[] = { "Flat", "Warm", "Clear", "Vocal", "Dynamic", "FSLV", "AllMax", "AllMin" };
static const int8_t P[8][10] = {
    {0,0,0,0,0,0,0,0,0,0}, {3,3,2,1,0,0,-1,-1,-2,-2}, {-1,-1,0,0,0,1,2,3,3,2}, {-2,-2,-1,1,3,3,2,1,0,-1},
    {4,3,1,0,-1,-1,0,1,3,4}, {4,6,6,4,1,0,0,1,3,4}, {12,12,12,12,12,12,12,12,12,12}, {-12,-12,-12,-12,-12,-12,-12,-12,-12,-12} };
static double sine_gain(const eq_design_t *d, float f, float fs) {
    static float buf[2 * 96000]; eq_state_t st[EQ_BANDS]; memset(st, 0, sizeof st);
    int n = (int)fs; for (int i = 0; i < n; i++) buf[2*i] = buf[2*i+1] = 0.01f * sinf(2 * M_PI * f * i / fs);
    for (int o = 0; o < n; o += 240) eq_process(d, st, buf + 2 * o, (n - o) < 240 ? n - o : 240);
    double a = 0; int s = n / 2; for (int i = s; i < n; i++) a += buf[2*i] * buf[2*i]; a = sqrt(2 * a / (n - s));
    return a / 0.01; }
int main(void) {
    float rates[] = { 48000, 96000 }; int bad = 0;
    for (int r = 0; r < 2; r++) { float fs = rates[r]; printf("== %.0f Hz\n", fs);
      for (int p = 0; p < 8; p++) { eq_design_t d; eq_design(&d, P[p], fs);
        printf("%-8s peak %+5.1f dB |", names[p], 20 * log10(d.peak));
        for (int k = 0; k < 10; k++) printf(" %+5.1f", 20 * log10(eq_response(&d, eq_band_hz[k], fs)));
        double maxerr = 0; float fl[] = { 40, 100, 300, 700, 1500, 3000, 6000, 10000, 15000 };
        for (int i = 0; i < 9; i++) { double m = 20 * log10(sine_gain(&d, fl[i], fs)), c = 20 * log10(eq_response(&d, fl[i], fs)); if (fabs(m - c) > maxerr) maxerr = fabs(m - c); }
        double terr = 0; for (int k = 0; k < 10; k++) { double e = fabs(20 * log10(eq_response(&d, eq_band_hz[k], fs)) - P[p][k]); if (e > terr) terr = e; }
        printf(" | sine vs curve %.2f, sliders vs curve %.2f dB\n", maxerr, terr); if (maxerr > 0.1 || terr > 0.3) bad++; } }
    /* stability: impulse response of AllMax must die away */
    eq_design_t d; eq_design(&d, P[6], 48000); eq_state_t st[EQ_BANDS]; memset(st, 0, sizeof st);
    static float b[2 * 48000]; memset(b, 0, sizeof b); b[0] = b[1] = 1;
    eq_process(&d, st, b, 48000); double tail = 0; for (int i = 47000; i < 48000; i++) tail += fabs(b[2*i]);
    printf("impulse tail after 1 s: %.3g (%s)\n", tail, tail < 1e-6 ? "stable" : "UNSTABLE"); if (tail >= 1e-6) bad++;
    printf(bad ? "FAILED\n" : "all good\n"); return bad; }
