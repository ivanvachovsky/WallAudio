#include "lightshow.h"
#include <math.h>
#include <string.h>
#define ZERO_VU 0.7079f                 /* 10^(-3/20) */

bool light_frame(light_t *s, int style, float rms_db, float dt, uint8_t out[][3], int n)
{
    memset(out, 0, n * 3);
    /* needle: a damped spring that reaches the reading in about 300 ms with a small overshoot */
    float target = fminf(1.06f, powf(10.0f, (rms_db - VU_REF_DB - 3.0f) / 20.0f));
    if (dt > 0.05f) dt = 0.05f;
    const float wn = 2 * (float)M_PI * 2.1f, z = 0.78f, h = dt / 4;
    for (int k = 0; k < 4; k++) {
        s->v += (wn * wn * (target - s->x) - 2 * z * wn * s->v) * h;
        s->x += s->v * h;
        if (s->x > 1.06f) { s->x = 1.06f; if (s->v > 0) s->v = 0; }
        if (s->x < -0.03f) { s->x = -0.03f; if (s->v < 0) s->v = 0; }
    }
    const float x = s->x < 0 ? 0 : s->x > 1 ? 1 : s->x;
    if (x < 0.004f) return false;

    if (style == 3) {                                           /* whole line breathes, a little brighter in the middle */
        for (int i = 0; i < n; i++) {
            float d = (i - (n - 1) / 2.0f) / (n / 2.0f), w = x * x * (1.0f - 0.55f * d * d);
            out[i][0] = (uint8_t)(70 * w); out[i][1] = (uint8_t)(60 * w); out[i][2] = (uint8_t)(255 * w);
        }
        return true;
    }
    const int half = n / 2;
    const float len = x * (style == 2 ? half : n);
    for (int i = 0; i < n; i++) {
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
