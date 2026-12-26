/* gcc -O2 -Is3-main/main tests/level_test.c s3-main/main/level_core.c -lm -o /tmp/lt && /tmp/lt [raw f32 stereo 48k ...] */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <assert.h>
#include "level_core.h"
#define FS 48000
static lvc_t s; static double ph;
static float run(double sec, double amp, double f) { static float b[480]; for (long k = 0; k < sec * 200; k++) { for (int i = 0; i < 240; i++, ph += 2 * M_PI * f / FS) b[2 * i] = b[2 * i + 1] = amp * sin(ph); lvc_feed(&s, b, 240); } return s.gain_db; }
int main(int c, char **v)
{
    lvc_init(&s, FS); lvc_start(&s, false, 0);
    /* reference: 997 Hz sine at 0 dBFS in one channel = -3.01 LUFS, so in both channels = 0.0 */
    run(5, 1, 997); printf("997 Hz full scale, both channels: %.2f LUFS (0.0)\n", lvc_loudness(&s)); assert(fabs(lvc_loudness(&s)) < .1);
    lvc_start(&s, false, 0); float g = run(2.9, .40, 997); assert(g == 0);
    g = run(6, .40, 997); printf("loud station (%.1f LUFS): after 9 s %.1f dB", lvc_loudness(&s), g);
    g = run(12, .40, 997); printf(", after 21 s %.1f dB\n", g); assert(fabs(g - (LVC_TARGET - lvc_loudness(&s))) < .2);
    assert(!s.locked); g = run(45, .40, 997); assert(s.locked); const float g0 = g;
    printf("locked after a minute at %.2f dB; then an advert, a whisper, silence, 5 soft minutes, 5 loud minutes: ", g);
    run(5, .8, 997); run(60, .02, 997); run(60, .0001, 997); run(300, .14, 997); g = run(300, .8, 997); printf("moved %.3f dB\n", g - g0); assert(g == g0);
    printf("measuring went on: %.1f LUFS\n", lvc_loudness(&s)); assert(lvc_loudness(&s) > -4);
    lvc_start(&s, true, -8); printf("known station: starts at %.1f dB\n", s.gain_db); assert(fabs(s.gain_db - LVC_TARGET - 8) < .01 && s.locked);
    lvc_start(&s, true, -25); assert(s.gain_db == 0);
    lvc_start(&s, false, 0); g = run(60, .05, 997); printf("quiet source (%.1f LUFS): %.1f dB\n", lvc_loudness(&s), g); assert(g > 5.9 && g <= 6);
    lvc_start(&s, false, 0); run(3, .8, 997); g = run(100, .08, 997); printf("quiet with full peaks: %.1f dB, peak after gain %.1f dBFS\n", g, 20 * log10(s.peak) + g); assert(20 * log10(s.peak) + g < 0.01);
    for (int a = 1; a < c; a++) {
        FILE *f = fopen(v[a], "rb"); static float b[480]; size_t n; long k = 0; double sum = 0; long m = 0; float lo = 9, hi = -99; lvc_start(&s, false, 0);
        while ((n = fread(b, 8, 240, f)) == 240) { lvc_feed(&s, b, 240); if (k++ > 45 * 200) { lo = fminf(lo, s.gain_db); hi = fmaxf(hi, s.gain_db); } double gg = pow(10, s.gain_db / 20); for (int i = 0; i < 480; i++) sum += b[i] * gg * b[i] * gg; m += 480; if (k % 2000 == 0) printf(" %.1f", s.gain_db); }
        printf("\n%s: %.1f LUFS, gain %.1f dB, after 45 s it stayed within %.1f..%.1f dB, needle average %.1f VU\n", v[a], lvc_loudness(&s), s.gain_db, lo, hi, 10 * log10(sum / m) + 16);
    }
    puts("all passed"); return 0;
}
