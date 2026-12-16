/*
 * Zumungo bridge for Spotify Connect (cspot). The box appears in the Spotify app as the room;
 * audio arrives as 44.1 kHz PCM and the box's audio task pulls it with zs_render() at its own rate.
 * Needs a Spotify developer app's client ID and secret (kept on the box, entered on its page).
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*name)(char *out, size_t n);
    void (*set_volume)(int pct);              /* the Spotify app moved its slider */
    void (*playing)(bool on);                  /* Spotify started or stopped */
    void (*changed)(void);                     /* now playing changed */
} zs_host_t;

typedef struct {
    bool connected, playing;
    char title[64], artist[64], album[64], art[200];
    uint32_t dur_ms, pos_ms;                   /* position as of pos_at_us */
    int64_t pos_at_us;
} zs_status_t;

esp_err_t zs_start(const zs_host_t *host, uint32_t out_rate, const char *client_id, const char *client_secret);
size_t    zs_render(float *lr, size_t frames);
void      zs_yield(bool yield);                /* another source took the speaker: pause Spotify */
void      zs_get(zs_status_t *out);
void      zs_command(int cmd);                 /* 0 toggle, 1 play, 2 pause, 3 next, 4 previous */
void      zs_set_volume(int pct);              /* box volume -> the Spotify app's slider */

#ifdef __cplusplus
}
#endif
