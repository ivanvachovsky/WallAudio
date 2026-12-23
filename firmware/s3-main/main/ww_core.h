#pragma once
/* Wake-word detector: microWakeWord streaming models (TensorFlow Lite Micro) on 16 kHz sound, 10 ms at a time.
   No ESP-IDF: tests/ww_host.cc runs it on a computer. */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct ww ww_t;
/* model stays where it is (flash) and must remain readable. arena: working memory, any kind. NULL + *err on a bad model. */
ww_t *ww_open(const uint8_t *model, size_t len, int window, uint8_t *arena, size_t arena_len, const char **err);
void  ww_close(ww_t *w);
void  ww_reset(ww_t *w);
/* mean probability (0..1) of the last `window` results; -1 = no new result with this piece */
float ww_feed(ww_t *w, const int16_t pcm[160]);
size_t ww_arena_used(const ww_t *w);
#ifdef __cplusplus
}
#endif
