#include "eq.h"
#include <math.h>
#include <string.h>

const float eq_band_hz[EQ_BANDS] = { 31.25f, 62.5f, 125, 250, 500, 1000, 2000, 4000, 8000, 16000 };

#define EQ_Q 1.41f

/* RBJ audio-EQ cookbook peaking filter */
static void peaking(eq_coef_t *c, float f0, float gain_db, float fs)
{
    double A = pow(10.0, gain_db / 40.0);
    double w0 = 2.0 * M_PI * f0 / fs;
    double alpha = sin(w0) / (2.0 * EQ_Q);
    double cw = cos(w0);
    double a0 = 1.0 + alpha / A;
    c->b0 = (float)((1.0 + alpha * A) / a0);
    c->b1 = (float)((-2.0 * cw) / a0);
    c->b2 = (float)((1.0 - alpha * A) / a0);
    c->a1 = (float)((-2.0 * cw) / a0);
    c->a2 = (float)((1.0 - alpha / A) / a0);
}

float eq_response(const eq_design_t *d, float f, float fs)
{
    double w = 2.0 * M_PI * f / fs, g = 1.0;
    for (int k = 0; k < EQ_BANDS; k++) {
        if (!d->used[k]) continue;
        const eq_coef_t *c = &d->c[k];
        /* |H(e^jw)| = |b0 + b1 z^-1 + b2 z^-2| / |1 + a1 z^-1 + a2 z^-2| */
        double nr = c->b0 + c->b1 * cos(w) + c->b2 * cos(2 * w), ni = -(c->b1 * sin(w) + c->b2 * sin(2 * w));
        double dr = 1.0 + c->a1 * cos(w) + c->a2 * cos(2 * w), di = -(c->a1 * sin(w) + c->a2 * sin(2 * w));
        g *= sqrt((nr * nr + ni * ni) / (dr * dr + di * di));
    }
    return (float)g;
}

/* The same filter seen from its analogue original: with x = tan(w/2) / tan(w0/2) and A = 10^(gain/40),
   |H|^2 = ((1-x^2)^2 + (x A/Q)^2) / ((1-x^2)^2 + (x/(A Q))^2).  No sines, no doubles (the chip does those in software):
   designing a curve took 128 ms that way, and the music skipped each time the sound was changed. */
static inline float mag2(float x, float a2)
{
    const float y = x * x, d = (1 - y) * (1 - y), q = y / (EQ_Q * EQ_Q);
    return (d + q * a2) / (d + q / a2);
}

void eq_design(eq_design_t *d, const int8_t db[EQ_BANDS], float fs)
{
    memset(d, 0, sizeof(*d));
    d->bypass = true;
    int n = 0;
    float t[EQ_BANDS];                                               /* tan(w0/2) of every band */
    for (int k = 0; k < EQ_BANDS; k++) {
        d->used[k] = eq_band_hz[k] < fs * 0.45f;
        if (d->used[k] && db[k]) n++;
        t[k] = tanf((float)M_PI * eq_band_hz[k] / fs);
    }
    if (!n) { memset(d->used, 0, sizeof(d->used)); d->peak = 1.0f; return; }
    d->bypass = false;
    /* Neighbouring bands overlap, so plain filters overshoot the sliders (all at +12 gives +18 dB).
       Adjust each filter's own gain until the whole curve meets every slider at its band centre. */
    float g[EQ_BANDS], a2[EQ_BANDS];
    for (int k = 0; k < EQ_BANDS; k++) g[k] = db[k];
    for (int it = 0; it < 40; it++) {
        for (int k = 0; k < EQ_BANDS; k++) a2[k] = powf(10.0f, g[k] / 20.0f);
        float worst = 0;
        for (int k = 0; k < EQ_BANDS; k++) {
            if (!d->used[k]) continue;
            float m = 1;
            for (int i = 0; i < EQ_BANDS; i++) if (d->used[i]) m *= mag2(t[k] / t[i], a2[i]);
            float err = db[k] - 10.0f * log10f(m);
            g[k] += err;
            if (g[k] > 24) g[k] = 24; else if (g[k] < -24) g[k] = -24;
            if (fabsf(err) > worst) worst = fabsf(err);
        }
        if (worst < 0.05f) break;
    }
    for (int k = 0; k < EQ_BANDS; k++) { a2[k] = powf(10.0f, g[k] / 20.0f); if (d->used[k]) peaking(&d->c[k], eq_band_hz[k], g[k], fs); }
    /* the loudest point of the whole curve: sets how much headroom a boost needs */
    float pk = 1.0f;
    for (int i = 0; i <= 240; i++) {
        float f = 20.0f * powf(1000.0f, i / 240.0f);              /* 20 Hz .. 20 kHz, 240 points */
        if (f >= fs * 0.49f) break;
        const float x = tanf((float)M_PI * f / fs);
        float m = 1;
        for (int k = 0; k < EQ_BANDS; k++) if (d->used[k]) m *= mag2(x / t[k], a2[k]);
        if (m > pk) pk = m;
    }
    d->peak = sqrtf(pk);
}

void eq_process(const eq_design_t *d, eq_state_t st[EQ_BANDS], float *lr, size_t frames)
{
    if (d->bypass) return;
    for (int k = 0; k < EQ_BANDS; k++) {
        if (!d->used[k]) continue;
        const float b0 = d->c[k].b0, b1 = d->c[k].b1, b2 = d->c[k].b2, a1 = d->c[k].a1, a2 = d->c[k].a2;
        for (int ch = 0; ch < 2; ch++) {
            float z1 = st[k].z1[ch], z2 = st[k].z2[ch];
            float *x = lr + ch;
            for (size_t i = 0; i < frames; i++, x += 2) {          /* transposed direct form II */
                float in = *x, out = b0 * in + z1;
                z1 = b1 * in - a1 * out + z2;
                z2 = b2 * in - a2 * out;
                *x = out;
            }
            /* keep tiny values from turning into slow denormals */
            st[k].z1[ch] = fabsf(z1) < 1e-20f ? 0.0f : z1;
            st[k].z2[ch] = fabsf(z2) < 1e-20f ? 0.0f : z2;
        }
    }
}
