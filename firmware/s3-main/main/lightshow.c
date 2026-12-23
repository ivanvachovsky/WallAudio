#include "lightshow.h"
#include <math.h>
#include <string.h>
#define QUIET_DB -65.0f
#define SPAN_DB  22.0f                  /* from dark to full */

bool light_frame(light_t *s, int style, float db, float dt, uint8_t out[][3], int n)
{
    memset(out, 0, n * 3);
    /* the reference follows the loudest recent passages, so a quiet source moves the lights as well as a loud one */
    if (s->ref_db < -45.0f) s->ref_db = -45.0f;
    if (db > s->ref_db) s->ref_db += (db - s->ref_db) * fminf(1.0f, dt / 0.15f);
    else if (db > QUIET_DB) s->ref_db -= 1.0f * dt;             /* 1 dB per second */
    float x = db < QUIET_DB ? 0 : (db - s->ref_db + SPAN_DB) / SPAN_DB;
    x = x < 0 ? 0 : x > 1 ? 1 : x;
    s->lvl = x > s->lvl ? x : s->lvl + (x - s->lvl) * fminf(1.0f, dt / 0.18f);
    s->glow += (x - s->glow) * fminf(1.0f, dt / (x > s->glow ? 0.10f : 0.55f));
    if (s->lvl < 0.004f && s->glow < 0.004f) return false;      /* silence: dark */

    if (style == 3) {                                           /* whole line breathes, a little brighter in the middle */
        float g = s->glow * s->glow;
        for (int i = 0; i < n; i++) {
            float d = (i - (n - 1) / 2.0f) / (n / 2.0f), w = g * (1.0f - 0.55f * d * d);
            out[i][0] = (uint8_t)(70 * w); out[i][1] = (uint8_t)(60 * w); out[i][2] = (uint8_t)(255 * w);
        }
        return true;
    }
    const int half = n / 2;
    const float len = s->lvl * (style == 2 ? half : n);
    for (int i = 0; i < n; i++) {
        int k = style == 2 ? (i >= half ? i - half : half - 1 - i) : i;      /* distance from where it grows */
        float w = len - k; w = w < 0 ? 0 : w > 1 ? 1 : w;                    /* the tip fades in: smooth movement */
        if (style == 2) {                                                    /* blue in the middle to cyan at the ends */
            float t = (float)k / (half - 1);
            out[i][1] = (uint8_t)(200 * t * w); out[i][2] = (uint8_t)(255 * w);
        } else {                                                             /* green, amber, red, as on a level meter */
            float t = (float)k / (n - 1);
            out[i][0] = (uint8_t)((t < 0.6f ? 0 : 255) * w);
            out[i][1] = (uint8_t)((t < 0.6f ? 220 : t < 0.85f ? 130 : 0) * w);
        }
    }
    return true;
}
