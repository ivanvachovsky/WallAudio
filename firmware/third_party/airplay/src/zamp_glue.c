/*
 * Zumungo output backend and host bridge for the AirPlay core (see ap_zamp.h).
 * Replaces the original I2S/S-PDIF/USB backends: the box's audio task calls ap_render() every
 * 5 ms block; audio is pulled from the receiver core at its own rate (44.1 kHz) into a short ring
 * and resampled to the box's rate. The core schedules what to hand over from the playout time we
 * report: now + the DMA queue + what sits in the ring.
 */
#include <string.h>
#include "ap_zamp.h"
#include "audio_output.h"
#include "audio_receiver.h"
#include "playback_events.h"
#include "playback_control.h"
#include "dacp_client.h"
#include "hap.h"
#include "ptp_clock.h"
#include "rtsp_server.h"
#include "mdns_airplay.h"
#include "dac.h"
#include "settings.h"
#include "resampler.h"          /* the box's own resampler (zresample) */
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "airplay";

/* Same as the other network sources: 6 DMA blocks of 5 ms queued ahead, the block itself, half the
   resampler. Keeps AirPlay in step with other AirPlay speakers in a multiroom group. */
#define OUT_LATENCY_US 35000
#define RING_FRAMES    4096
#define PULL_FRAMES    256

static const ap_host_t *s_host;
static uint32_t s_out_rate = 48000;
static rs_ringf_t s_ring;
static int16_t *s_pull;
static volatile bool s_active, s_yield, s_flush;
static volatile int s_src_rate = 44100;
static volatile uint32_t s_dry;
static volatile int64_t s_heard_us;      /* last time real (non-silent) audio came through */
static SemaphoreHandle_t s_lock;
static ap_status_t s_st;
static uint8_t *s_art; static size_t s_art_len, s_art_cap; static char s_art_type[24];

/* ---------------- output backend API used by the core ---------------- */
esp_err_t audio_output_init(void) { return ESP_OK; }
void audio_output_start(void) { s_active = true; }
void audio_output_stop(void) { s_active = false; s_flush = true; }
void audio_output_flush(void) { s_flush = true; }
esp_err_t audio_output_write(const void *data, size_t bytes, TickType_t wait) { (void)data; (void)bytes; (void)wait; return ESP_OK; }
void audio_output_set_sample_rate(uint32_t rate) { (void)rate; }
void audio_output_set_source_rate(int rate) { if (rate > 0) s_src_rate = rate; }
uint32_t audio_output_get_hardware_latency_us(void) { return OUT_LATENCY_US + 6000; }
uint32_t audio_output_get_underruns(void) { return s_dry; }

bool audio_output_get_pipeline_us(int64_t *now_us, uint32_t *pipeline_us)
{
    int32_t fill = rs_fillf(&s_ring);
    if (fill < 0) fill = 0;
    *now_us = esp_timer_get_time();
    *pipeline_us = OUT_LATENCY_US + (uint32_t)((int64_t)fill * 1000000 / (s_src_rate ? s_src_rate : 44100));
    return true;
}

/* ---------------- shims for the core ---------------- */
void dac_set_volume(float db)
{
    /* AirPlay sends the sender's slider as -30..0 dB (-144 = muted): the same slider as a percentage */
    int pct = db <= -30.0f ? 0 : db >= 0.0f ? 100 : (int)((db + 30.0f) / 30.0f * 100.0f + 0.5f);
    if (s_st.connected && s_host && s_host->set_volume) s_host->set_volume(pct);
}

void wifi_get_mac_str(char *out, size_t len)
{
    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    snprintf(out, len, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

bool ap_host_name(char *out, size_t n)
{
    if (!s_host || !s_host->name) return false;
    s_host->name(out, n);
    return out[0] != 0;
}

void ap_artwork_store(const char *ctype, const void *data, size_t len)
{
    if (!data || !len || len > 512 * 1024) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (len > s_art_cap) {
        free(s_art);
        s_art = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
        s_art_cap = s_art ? len : 0;
    }
    if (s_art) {
        memcpy(s_art, data, len);
        s_art_len = len;
        strlcpy(s_art_type, strstr(ctype, "png") ? "image/png" : "image/jpeg", sizeof(s_art_type));
        s_st.art_seq++;
    }
    xSemaphoreGive(s_lock);
    if (s_host && s_host->changed) s_host->changed();
}

/* ---------------- the mixer's source ---------------- */
size_t ap_render(float *lr, size_t frames)
{
    if (s_flush) { s_flush = false; s_ring.base = s_ring.head; s_ring.frac = 0; }
    if (!s_active || s_yield || !s_pull) return 0;
    const uint32_t src = (uint32_t)s_src_rate;
    /* keep enough ahead for this block plus the filter, topped up in chunks */
    int32_t need = (int32_t)((uint64_t)frames * src / s_out_rate) + RS_HIST + 8;
    while (rs_fillf(&s_ring) < need + PULL_FRAMES) {
        uint32_t used = s_ring.head - (s_ring.base - RS_HIST);
        if ((int32_t)(s_ring.mask + 1) - 64 - (int32_t)used < PULL_FRAMES) break;
        size_t n = audio_output_read_source(s_pull, PULL_FRAMES);
        if (!n) break;
        uint32_t h = s_ring.head;
        for (size_t i = 0; i < n; i++) {
            float *d = s_ring.buf[(h + i) & s_ring.mask];
            d[0] = s_pull[2 * i] * (1.0f / 32768.0f);
            d[1] = s_pull[2 * i + 1] * (1.0f / 32768.0f);
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        s_ring.head = h + (uint32_t)n;
    }
    if (rs_fillf(&s_ring) <= RS_HIST) { s_dry++; return 0; }
    uint64_t step = (uint64_t)((double)src / s_out_rate * 4294967296.0);
    size_t got = rs_processf(&s_ring, step, lr, frames);
    for (size_t i = 0; i < got * 2; i += 16)          /* a sender that pauses may keep sending silence */
        if (lr[i] > 1e-4f || lr[i] < -1e-4f) { s_heard_us = esp_timer_get_time(); break; }
    return got;
}

/* ---------------- events from the core ---------------- */
static void on_event(playback_source_t src, playback_event_t ev, const playback_event_data_t *d, void *ctx)
{
    if (src != PLAYBACK_SOURCE_AIRPLAY) return;
    bool was = s_st.playing;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    switch (ev) {
    case PLAYBACK_EVENT_CONNECTED: s_st.connected = true; break;
    case PLAYBACK_EVENT_PLAYING: s_st.connected = true; s_st.playing = true; s_st.pos_at_us = esp_timer_get_time(); break;
    case PLAYBACK_EVENT_PAUSED:
        if (s_st.playing && s_st.pos_at_us) s_st.pos_ms += (uint32_t)((esp_timer_get_time() - s_st.pos_at_us) / 1000);
        s_st.playing = false; s_st.pos_at_us = esp_timer_get_time();
        break;
    case PLAYBACK_EVENT_DISCONNECTED:
        memset(&s_st, 0, sizeof(s_st) - sizeof(s_st.art_seq));
        s_art_len = 0;
        break;
    case PLAYBACK_EVENT_METADATA:
        if (d) {
            if (d->metadata.title[0]) strlcpy(s_st.title, d->metadata.title, sizeof(s_st.title));
            if (d->metadata.artist[0]) strlcpy(s_st.artist, d->metadata.artist, sizeof(s_st.artist));
            if (d->metadata.album[0]) strlcpy(s_st.album, d->metadata.album, sizeof(s_st.album));
            if (d->metadata.duration_secs) {
                s_st.dur_ms = d->metadata.duration_secs * 1000;
                s_st.pos_ms = d->metadata.position_secs * 1000;
                s_st.pos_at_us = esp_timer_get_time();
            }
        }
        break;
    }
    bool now = s_st.playing;
    xSemaphoreGive(s_lock);
    if (now != was && s_host && s_host->playing) {
        if (now) s_yield = false;                  /* the newest request wins: AirPlay takes the speaker */
        s_host->playing(now);
    }
    if (s_host && s_host->changed) s_host->changed();
}

void ap_get(ap_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_lock);
    /* paused by its remote control, a sender may keep the session open and send silence */
    if (out->playing && esp_timer_get_time() - s_heard_us > 1500000) out->playing = false;
}

size_t ap_art(uint8_t *out, size_t cap, char *ctype, size_t ctn)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_art_len <= cap ? s_art_len : 0;
    if (n) { memcpy(out, s_art, n); strlcpy(ctype, s_art_type, ctn); }
    xSemaphoreGive(s_lock);
    return n;
}

void dacp_send_pause(void);
void dacp_send_play(void);

void ap_command(int cmd)
{
    switch (cmd) {
    case 0: dacp_send_playpause(); break;
    case 1: dacp_send_play(); break;
    case 2: dacp_send_pause(); break;
    case 3: dacp_send_next(); break;
    case 4: dacp_send_prev(); break;
    }
}

void ap_yield(bool y)
{
    if (y && !s_yield && s_st.playing) {
        ESP_LOGI(TAG, "another source took the speaker: pausing the sender");
        dacp_send_pause();
    }
    s_yield = y;
    if (y) s_flush = true;
}

esp_err_t ap_start(const ap_host_t *host, uint32_t out_rate)
{
    s_host = host;
    s_out_rate = out_rate;
    s_lock = xSemaphoreCreateMutex();
    s_ring.buf = (float (*)[2])heap_caps_calloc(RING_FRAMES, sizeof(float) * 2, MALLOC_CAP_SPIRAM);
    s_pull = heap_caps_malloc(PULL_FRAMES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!s_ring.buf || !s_pull) return ESP_ERR_NO_MEM;
    s_ring.mask = RING_FRAMES - 1;
    s_ring.head = s_ring.base = RS_HIST;
    playback_events_register(on_event, NULL);
    settings_init();
    esp_err_t e = ptp_clock_init();
    if (e != ESP_OK) { ESP_LOGE(TAG, "clock: %s", esp_err_to_name(e)); return e; }
    if ((e = hap_init()) != ESP_OK) return e;
    if ((e = audio_receiver_init()) != ESP_OK) return e;
    playback_control_init();                       /* starts the DACP client too */
    mdns_airplay_init();
    audio_output_start();                           /* renders whenever the core has audio */
    e = rtsp_server_start();
    ESP_LOGI(TAG, "AirPlay receiver %s", e == ESP_OK ? "ready" : "failed");
    return e;
}
