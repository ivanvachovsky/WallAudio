#include "lightshow.h"
#include <math.h>
#include <string.h>
#define ZERO_VU 0.7079f                 /* 10^(-3/20) */

/* needle: a damped spring that reaches the reading in about 300 ms with a small overshoot */
static float needle(float *x, float *v, float rms_db, float gain, float dt)
{
    const float target = fminf(1.06f, gain * powf(10.0f, (rms_db - VU_REF_DB - 3.0f) / 20.0f));
    const float wn = 2 * (float)M_PI * 2.1f, z = 0.78f, h = dt / 4;
    for (int k = 0; k < 4; k++) {
        *v += (wn * wn * (target - *x) - 2 * z * wn * *v) * h;
        *x += *v * h;
        if (*x > 1.06f) { *x = 1.06f; if (*v > 0) *v = 0; }
        if (*x < -0.03f) { *x = -0.03f; if (*v < 0) *v = 0; }
    }
    return *x < 0 ? 0 : *x > 1 ? 1 : *x;
}

bool light_frame(light_t *s, int style, float l_db, float r_db, float bal_l, float bal_r, float dt, uint8_t out[][3], int n)
{
    memset(out, 0, n * 3);
    if (dt > 0.05f) dt = 0.05f;
    const float db = l_db > r_db ? l_db : r_db;
    const float x = needle(&s->x[0], &s->v[0], db, 1.0f, dt);
    const float xl = needle(&s->x[1], &s->v[1], l_db, bal_l, dt);
    const float xr = needle(&s->x[2], &s->v[2], r_db, bal_r, dt);

    /* glow, as the eye sees it: 0 dark; music moves it between 0.40 (6 dB or more below 0 VU) and 1 (0 VU) */
    float vu = db - VU_REF_DB, g = db < -60.0f ? 0 : 1.0f + vu * (0.60f / 6.0f);
    if (db >= -60.0f) g = g < 0.40f ? 0.40f : g > 1 ? 1 : g;
    s->glow += (g - s->glow) * fminf(1.0f, dt / (g > s->glow ? 0.25f : 0.70f));

    if (style == 3) {                                           /* every light the same: candle amber */
        if (s->glow < 0.05f) return false;
        const float w = powf(s->glow, 2.2f);
        for (int i = 0; i < n; i++) { out[i][0] = (uint8_t)(255 * w + 0.5f); out[i][1] = (uint8_t)(88 * w + 0.5f); }
        return true;
    }
    if ((style == 2 ? fmaxf(xl, xr) : x) < 0.004f) return false;
    const int half = n / 2;
    for (int i = 0; i < n; i++) {
        const float len = style == 2 ? (i < half ? xl : xr) * half : x * n;
        int k = style == 2 ? (i >= half ? i - half : half - 1 - i) : i;      /* distance from where it grows */
        float w = len - k; w = w < 0 ? 0 : w > 1 ? 1 : w;                    /* the tip fades in: smooth movement */
        if (style == 2) {                                                    /* blue in the middle to cyan at the ends */
            float t = (float)k / (half - 1);
            out[i][1] = (uint8_t)(200 * t * w); out[i][2] = (uint8_t)(255 * w);
        } else {                                                             /* red starts at 0 VU, as on the needles */
            float vu = 20.0f * log10f((k + 0.5f) / n) + 3.0f;                /* what this light stands for */
            out[i][0] = (uint8_t)((vu < -2.0f ? 0 : 255) * w);
            out[i][1] = (uint8_t)((vu < -2.0f ? 220 : vu < 0 ? 130 : 0) * w);
        }
    }
    return true;
}

/* same colours as eqCol() on the page. Close steps around 0: the presets only use a few dB */
static const struct { int8_t db; uint8_t c[3]; } eq_stop[] = {
    { -12, { 120, 0, 255 } }, { -6, { 0, 0, 255 } }, { -3, { 0, 90, 255 } }, { -1, { 0, 190, 150 } }, { 0, { 0, 220, 0 } },
    { 1, { 120, 200, 0 } }, { 2, { 200, 160, 0 } }, { 4, { 255, 80, 0 } }, { 6, { 255, 0, 0 } }, { 12, { 255, 0, 60 } },
};
void light_eq(const int8_t db[10], uint8_t out[][3], int n)
{
    const int ns = sizeof(eq_stop) / sizeof(eq_stop[0]);
    for (int i = 0; i < n; i++) {
        int v = db[i * 10 / n], k = 0;
        v = v < -12 ? -12 : v > 12 ? 12 : v;
        while (k < ns - 2 && v > eq_stop[k + 1].db) k++;
        const int a = eq_stop[k].db, w = eq_stop[k + 1].db - a;
        for (int c = 0; c < 3; c++) out[i][c] = (uint8_t)(eq_stop[k].c[c] + (eq_stop[k + 1].c[c] - eq_stop[k].c[c]) * (v - a) / w);
    }
}
