/*
 * Zumungo bridge for the AirPlay 2 receiver core. The box's audio task pulls AirPlay audio with
 * ap_render() at the box's own rate; the receiver core keeps it in time through the reported
 * pipeline delay. Everything the box needs to know comes back through ap_host_t.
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
    void (*name)(char *out, size_t n);          /* "Zumungo Kitchen" */
    void (*set_volume)(int pct);                 /* the iPhone moved its slider */
    void (*playing)(bool on);                    /* AirPlay started or stopped playing */
    void (*changed)(void);                       /* now playing changed (title, art, position) */
} ap_host_t;

typedef struct {
    bool connected, playing;
    char title[64], artist[64], album[64];
    uint32_t dur_ms, pos_ms;                    /* position as of pos_at_us */
    int64_t pos_at_us;
    uint32_t art_seq;                            /* bumps when a new cover arrives */
} ap_status_t;

esp_err_t ap_start(const ap_host_t *host, uint32_t out_rate);
size_t    ap_render(float *lr, size_t frames);   /* the mixer's source; 0 when silent */
void      ap_yield(bool yield);                  /* another source took the speaker: pause the sender */
void      ap_get(ap_status_t *out);
size_t    ap_art(uint8_t *out, size_t cap, char *ctype, size_t ctn);   /* latest cover */
void      ap_command(int cmd);                    /* 0 play/pause, 1 play, 2 pause, 3 next, 4 previous */

/* used inside the core */
void ap_artwork_store(const char *ctype, const void *data, size_t len);
bool ap_host_name(char *out, size_t n);

#ifdef __cplusplus
}
#endif
