/* PC test for the resampler: a sine through 44.1->48 and 48->96 with trim; reports THD+N and
   passband/stopband response. Build: gcc -O2 -I../../components/zresample/include rs_test.c ../../components/zresample/resampler.c -lm */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include "resampler.h"

#define RING 8192
static int16_t ring[RING][2];

/* Measures the level of the sine at f_out (by least-squares fit) and of everything else. */
static void run(double fin, double fout, double ppm, double f, double amp_db, double *sig_db, double *res_db)
{
    rs_ring_t r = { .buf = ring, .mask = RING - 1, .head = 0, .base = RS_HIST, .frac = 0 };
    double ratio = fin / fout * (1 + ppm * 1e-6);
    uint64_t step = (uint64_t)llround(ratio * 4294967296.0);
    double amp = 32767 * pow(10, amp_db / 20);
    const int N = 48000;
    int32_t *out = malloc(sizeof(int32_t) * 2 * N);
    double *y = malloc(sizeof(double) * N);
    uint32_t written = 0; int produced = 0;
    srand(1);
    while (produced < N) {
        while ((int32_t)(written - r.base) < 2000) {
            double v = amp * sin(2 * M_PI * f * written / fin) + ((rand() / (double)RAND_MAX) - (rand() / (double)RAND_MAX)); /* TPDF dither */
            int16_t s = (int16_t)lrint(v);
            ring[written & (RING - 1)][0] = s; ring[written & (RING - 1)][1] = s;
            written++; r.head = written;
        }
        int k = 256; if (k > N - produced) k = N - produced;
        rs_process(&r, step, out + 2 * produced, k, 1.0f);
        produced += k;
    }
    for (int i = 0; i < N; i++) y[i] = out[2 * i] / 2147483648.0;
    /* skip start-up; fit a*sin + b*cos at the effective output frequency */
    double fo = f * ratio * fout / fin;            /* input index advances by ratio per output frame */
    double ss = 0, sc = 0, cc = 0, ys = 0, yc = 0;
    int a = 4000, b = N - 1000;
    for (int i = a; i < b; i++) {
        double s = sin(2 * M_PI * fo * i / fout), c = cos(2 * M_PI * fo * i / fout);
        ss += s * s; cc += c * c; sc += s * c; ys += y[i] * s; yc += y[i] * c;
    }
    double det = ss * cc - sc * sc, A = (ys * cc - yc * sc) / det, B = (yc * ss - ys * sc) / det;
    double e = 0, p = 0;
    for (int i = a; i < b; i++) {
        double m = A * sin(2 * M_PI * fo * i / fout) + B * cos(2 * M_PI * fo * i / fout);
        e += (y[i] - m) * (y[i] - m); p += m * m;
    }
    *sig_db = 10 * log10(p / (b - a) * 2);         /* dBFS of the sine (peak-referenced) */
    *res_db = 10 * log10(e / p);                   /* residual relative to the sine */
    free(out); free(y);
}

int main(void)
{
    rs_init();
    double s, rres;
    int fail = 0;
    struct { double fin, fout, ppm; } cases[] = { {44100, 48000, 0}, {44100, 48000, 300}, {48000, 48000, -250}, {44100, 96000, 120}, {48000, 96000, 0} };
    for (unsigned c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        printf("%5.0f -> %5.0f Hz, trim %+4.0f ppm\n", cases[c].fin, cases[c].fout, cases[c].ppm);
        double fr[] = { 100, 1000, 5000, 10000, 15000, 18000, 19000, 20000 };
        for (unsigned i = 0; i < sizeof fr / sizeof fr[0]; i++) {
            run(cases[c].fin, cases[c].fout, cases[c].ppm, fr[i], -1, &s, &rres);
            printf("   %6.0f Hz: gain %+6.2f dB, THD+N %6.1f dB\n", fr[i], s + 1, rres);
            if (fr[i] <= 18000 && (fabs(s + 1) > 0.2 || rres > -80)) fail++;
        }
    }
    printf(fail ? "FAIL (%d)\n" : "PASS\n", fail);
    return fail != 0;
}
