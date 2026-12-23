#include "micdsp.h"
#include <math.h>
#define GAIN_MIN 6.0f
#define GAIN_MAX 34.0f                  /* a voice across the room arrives at about -65 dB; more would only raise the noise */
#define PEAK_DB  -12.0f                 /* where the loudest syllables should land */

void micdsp_init(micdsp_t *s) { s->x1 = s->x2 = s->y1 = s->y2 = 0; s->env_db = PEAK_DB - 26.0f; s->gain_db = 26.0f; }

void micdsp_run(micdsp_t *s, const int16_t *lr, int16_t *mono, int n)
{
    /* 2nd-order Butterworth high-pass, 100 Hz at 16 kHz */
    const float b0 = 0.972613f, b1 = -1.945227f, b2 = 0.972613f, a1 = -1.944477f, a2 = 0.945977f;
    float y[320], pk = 1e-6f;
    if (n > 320) n = 320;
    for (int i = 0; i < n; i++) {
        float x = (lr[2 * i] + lr[2 * i + 1]) * (0.5f / 32768.0f);
        float v = b0 * x + b1 * s->x1 + b2 * s->x2 - a1 * s->y1 - a2 * s->y2;
        s->x2 = s->x1; s->x1 = x; s->y2 = s->y1; s->y1 = v; y[i] = v;
        float a = fabsf(v); if (a > pk) pk = a;
    }
    const float dt = n / 16000.0f, db = 20.0f * log10f(pk);
    s->env_db = db > s->env_db ? db : s->env_db + (db - s->env_db) * dt / 2.5f;     /* remembers syllables across words */
    float want = PEAK_DB - s->env_db;
    want = want < GAIN_MIN ? GAIN_MIN : want > GAIN_MAX ? GAIN_MAX : want;
    const float g0 = powf(10.0f, s->gain_db / 20.0f);
    s->gain_db = want < s->gain_db ? want : fminf(want, s->gain_db + 12.0f * dt);    /* down at once, up 12 dB a second */
    const float g1 = powf(10.0f, s->gain_db / 20.0f);
    for (int i = 0; i < n; i++) {
        float v = y[i] * (g0 + (g1 - g0) * (i + 1) / n), a = fabsf(v);
        if (a > 0.6f) { a = 0.6f + 0.38f * tanhf((a - 0.6f) / 0.38f); v = v < 0 ? -a : a; }
        mono[i] = (int16_t)(v * 32767.0f);
    }
}
