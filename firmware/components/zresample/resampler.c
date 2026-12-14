#include "resampler.h"
#include <math.h>
#include <string.h>

/* h[p][k]: phase p (0..RS_PHASES, last = first shifted by one tap), tap k */
static float s_h[RS_PHASES + 1][RS_TAPS];

static double bessel_i0(double x)
{
    double s = 1, t = 1;
    for (int k = 1; k < 40; k++) { t *= (x / (2 * k)) * (x / (2 * k)); s += t; if (t < 1e-12 * s) break; }
    return s;
}

void rs_init(void)
{
    /* Cut-off in cycles per input sample. Output rate is always >= input rate here, so the
       input Nyquist decides: pass to ~19 kHz at 44.1 kHz, images above 22 kHz removed. */
    const double fc = 0.4535, beta = 8.0, half = RS_TAPS / 2.0, i0b = bessel_i0(beta);
    for (int p = 0; p <= RS_PHASES; p++) {
        double sum = 0;
        for (int k = 0; k < RS_TAPS; k++) {
            /* tap k multiplies input frame (i - RS_HIST + 1 + k); distance from the position i + p/P */
            double t = (k - (RS_HIST - 1)) - (double)p / RS_PHASES;
            double x = 2 * fc * t;
            double sinc = fabs(x) < 1e-12 ? 1.0 : sin(M_PI * x) / (M_PI * x);
            double r = t / half;
            double w = fabs(r) >= 1.0 ? 0.0 : bessel_i0(beta * sqrt(1 - r * r)) / i0b;
            s_h[p][k] = (float)(2 * fc * sinc * w);
            sum += s_h[p][k];
        }
        for (int k = 0; k < RS_TAPS; k++) s_h[p][k] = (float)(s_h[p][k] / sum);   /* unity DC gain in every phase */
    }
}

size_t rs_process(rs_ring_t *r, uint64_t step, int32_t *out, size_t n, float gain)
{
    const float scale = gain * 65536.0f;
    size_t real = 0;
    for (size_t j = 0; j < n; j++) {
        uint32_t head = r->head;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if ((int32_t)(head - r->base) < RS_HIST + 1) {      /* not enough ahead of us */
            out[2 * j] = out[2 * j + 1] = 0;
            continue;
        }
        uint32_t pf = r->frac;
        uint32_t p = pf >> 25;                                /* 7 bits = 128 phases */
        float a = (float)(pf & 0x1FFFFFF) * (1.0f / 33554432.0f);
        const float *h0 = s_h[p], *h1 = s_h[p + 1];
        uint32_t i0 = r->base - (RS_HIST - 1);
        float yl = 0, yr = 0;
        for (int k = 0; k < RS_TAPS; k++) {
            float c = h0[k] + a * (h1[k] - h0[k]);
            const int16_t *x = r->buf[(i0 + k) & r->mask];
            yl += c * x[0];
            yr += c * x[1];
        }
        yl *= scale; yr *= scale;
        out[2 * j]     = yl >= 2147483520.0f ? INT32_MAX : yl <= -2147483648.0f ? INT32_MIN : (int32_t)yl;
        out[2 * j + 1] = yr >= 2147483520.0f ? INT32_MAX : yr <= -2147483648.0f ? INT32_MIN : (int32_t)yr;
        uint64_t pos = (uint64_t)r->frac + step;
        r->frac = (uint32_t)pos;
        r->base += (uint32_t)(pos >> 32);
        real++;
    }
    return real;
}

size_t rs_processf(rs_ringf_t *r, uint64_t step, float *out, size_t n)
{
    size_t j = 0;
    for (; j < n; j++) {
        uint32_t head = r->head;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if ((int32_t)(head - r->base) < RS_HIST + 1) break;
        uint32_t pf = r->frac;
        uint32_t p = pf >> 25;
        float a = (float)(pf & 0x1FFFFFF) * (1.0f / 33554432.0f);
        const float *h0 = s_h[p], *h1 = s_h[p + 1];
        uint32_t i0 = r->base - (RS_HIST - 1);
        float yl = 0, yr = 0;
        for (int k = 0; k < RS_TAPS; k++) {
            float c = h0[k] + a * (h1[k] - h0[k]);
            const float *x = r->buf[(i0 + k) & r->mask];
            yl += c * x[0];
            yr += c * x[1];
        }
        out[2 * j] = yl;
        out[2 * j + 1] = yr;
        uint64_t pos = (uint64_t)r->frac + step;
        r->frac = (uint32_t)pos;
        r->base += (uint32_t)(pos >> 32);
    }
    return j;
}
