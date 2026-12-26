#include <math.h>
#include <string.h>
#include "level_core.h"

void lvc_init(lvc_t *s, float fs)
{
    memset(s, 0, sizeof(*s));
    s->n100 = (size_t)(fs / 10);
    /* BS.1770 filters for any sample rate: a shelf (+4 dB above about 1.7 kHz) and a high-pass at 38 Hz */
    float k = tanf((float)M_PI * 1681.974450955533f / fs), q = 0.7071752369554196f, vh = powf(10, 3.999843853973347f / 20), vb = powf(vh, 0.4996667741545416f);
    float d = 1 + k / q + k * k;
    s->b[0][0] = (vh + vb * k / q + k * k) / d; s->b[0][1] = 2 * (k * k - vh) / d; s->b[0][2] = (vh - vb * k / q + k * k) / d;
    s->a[0][0] = 2 * (k * k - 1) / d; s->a[0][1] = (1 - k / q + k * k) / d;
    k = tanf((float)M_PI * 38.13547087602444f / fs); q = 0.5003270373238773f; d = 1 + k / q + k * k;
    s->b[1][0] = 1; s->b[1][1] = -2; s->b[1][2] = 1;
    s->a[1][0] = 2 * (k * k - 1) / d; s->a[1][1] = (1 - k / q + k * k) / d;
}

float lvc_loudness(const lvc_t *s) { return s->t > 0 && s->e > 1e-9f ? -0.691f + 10 * log10f(s->e) : -99; }

static float want(const lvc_t *s)
{
    float w = LVC_TARGET - lvc_loudness(s);
    if (w > 0) {                                                 /* turning up must not push the peaks over the top */
        const float room = -1.0f - 20 * log10f(s->peak + 1e-6f);
        if (w > room) w = room > 0 ? room : 0;
    }
    return w < LVC_MIN ? LVC_MIN : w > LVC_MAX ? LVC_MAX : w;
}

void lvc_start(lvc_t *s, bool known, float lufs)
{
    memset(s->z, 0, sizeof(s->z));
    s->acc = 0; s->n = 0; s->nsub = 0; s->t = 0; s->e = 0; s->gain_db = 0;
    s->peak = known ? 1.0f : 0.0f;                               /* not heard yet: assume full peaks, so never up at once */
    if (known) { s->e = powf(10, (lufs + 0.691f) / 10); s->t = 60; s->gain_db = want(s); }
    s->locked = known;
}

bool lvc_feed(lvc_t *s, const float *lr, size_t frames)
{
    bool upd = false;
    for (size_t i = 0; i < frames; i++) {
        for (int c = 0; c < 2; c++) {
            float x = lr[2 * i + c];
            const float ax = fabsf(x);
            if (ax > s->peak) s->peak = ax;
            for (int f = 0; f < 2; f++) {
                float *z = s->z[c][f], y = s->b[f][0] * x + z[0];
                z[0] = s->b[f][1] * x - s->a[f][0] * y + z[1];
                z[1] = s->b[f][2] * x - s->a[f][1] * y;
                x = y;
            }
            s->acc += x * x;
        }
        if (++s->n < s->n100) continue;
        /* every 100 ms: the loudness of the last 400 ms */
        s->sub[s->nsub++ & 3] = s->acc / s->n;
        s->acc = 0; s->n = 0; upd = true;
        for (int c = 0; c < 2; c++) for (int f = 0; f < 2; f++) for (int j = 0; j < 2; j++) if (fabsf(s->z[c][f][j]) < 1e-15f) s->z[c][f][j] = 0;
        if (s->nsub < 4) continue;
        if (s->nsub >= 8) s->nsub -= 4;
        const float e = (s->sub[0] + s->sub[1] + s->sub[2] + s->sub[3]) / 4;
        const float gate = s->t > 0 ? s->e * 0.1f : 0;           /* pauses and quiet talk do not count: 10 dB below the average */
        if (e < 1.2e-5f || e < gate) continue;                   /* nothing below -50 LUFS either */
        s->t = s->t + 0.1f > 300 ? 300 : s->t + 0.1f;            /* a plain average for 5 minutes, then the last 5 minutes */
        s->e += (e - s->e) * 0.1f / s->t;
        s->peak *= 0.99995f;                                     /* half in 23 minutes */
        if (s->locked || s->t < 3) continue;                                  /* 3 seconds of sound before anything moves */
        const float w = want(s), d = w - s->gain_db;
        const float step = d < 0 ? 0.07f : 0.012f;               /* dB per 100 ms: down 6 dB in about 9 s, up gently (a quiet intro is no quiet song) */
        s->gain_db += d > step ? step : d < -step ? -step : d;
        if (s->t >= LVC_LEARN_S) s->locked = true;
    }
    return upd;
}
