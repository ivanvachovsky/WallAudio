/*
 * Internet radio playback: the radio stream (MP3, AAC, HE-AAC) is decoded with Espressif's
 * audio codec library, buffered ~0.8 s in PSRAM and played through the band-limited resampler.
 * A radio station's clock is not ours, so the buffer is kept at its target by trimming the
 * resampling ratio a few ppm (the same method as the Bluetooth receiver).
 */
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "zamp.h"
#include "zcore.h"
#include "resampler.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_audio_dec_default.h"
#include "esp_aac_dec.h"

static const char *TAG = "radioplay";

#define RING_FRAMES (1u << 16)                  /* 65536 frames: 1.36 s at 48 kHz */
#define TARGET_MS   800
#define BLOCK_MS    5

static rs_ringf_t s_ring;
static uint32_t s_out_rate = 48000;
static volatile bool s_active, s_playing;
static volatile uint32_t s_rate;                /* the station's sample rate, once known */
static esp_audio_simple_dec_handle_t s_dec;
static uint8_t *s_out;
static uint32_t s_out_cap;
static uint8_t s_ch, s_bits;
static float s_fill_avg, s_integ;
static volatile int32_t s_ppm;
static volatile uint32_t s_underruns;

/* ---------------- playback (audio task) ---------------- */
static size_t render(float *lr, size_t frames)
{
    if (!s_active || !s_rate) return 0;
    int32_t fill = rs_fillf(&s_ring);
    int32_t target = (int32_t)(s_rate * TARGET_MS / 1000);
    if (!s_playing) {
        if (fill < target) return 0;                 /* (re)buffering */
        s_playing = true;
        s_fill_avg = fill; s_integ = 0;
    }
    /* keep the buffer at its target: the station's clock drifts against ours */
    float dt = BLOCK_MS / 1000.0f;
    s_fill_avg += (fill - s_fill_avg) * (dt / 3.0f);
    float err = (s_fill_avg - target) / (float)target;
    s_integ += 20.0f * err * dt;
    if (s_integ > 400) s_integ = 400; else if (s_integ < -400) s_integ = -400;
    float ppm = 300.0f * err + s_integ;
    if (ppm > 600) ppm = 600; else if (ppm < -600) ppm = -600;
    s_ppm = (int32_t)ppm;
    double ratio = (double)s_rate / s_out_rate * (1.0 + ppm * 1e-6);
    size_t got = rs_processf(&s_ring, (uint64_t)(ratio * 4294967296.0), lr, frames);
    if (got < frames) { s_playing = false; s_underruns++; }   /* ran dry: buffer again */
    return got;
}

/* ---------------- decoding (radio task) ---------------- */
static bool push_pcm(const int16_t *pcm, size_t frames)
{
    const float scale = 1.0f / 32768.0f;
    size_t f = 0;
    while (f < frames) {
        if (!s_active) return false;
        uint32_t used = s_ring.head - (s_ring.base - RS_HIST);
        int32_t space = (int32_t)(s_ring.mask + 1) - 64 - (int32_t)used;
        if (space <= 0) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }   /* full: the station waits (TCP) */
        size_t k = frames - f < (size_t)space ? frames - f : (size_t)space;
        uint32_t h = s_ring.head;
        for (size_t i = 0; i < k; i++, f++) {
            float *d = s_ring.buf[(h + i) & s_ring.mask];
            if (s_ch == 1) d[0] = d[1] = pcm[f] * scale;
            else { d[0] = pcm[2 * f] * scale; d[1] = pcm[2 * f + 1] * scale; }
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        s_ring.head = h + k;
    }
    return true;
}

void radioplay_start(int codec)
{
    radioplay_stop();
    vTaskDelay(pdMS_TO_TICKS(20));                   /* let the audio task leave render() */
    s_ring.base = s_ring.head + RS_HIST; s_ring.frac = 0;
    s_rate = 0; s_ch = 2; s_bits = 16;
    esp_aac_dec_cfg_t aac = { .aac_plus_enable = true };
    esp_audio_simple_dec_cfg_t cfg = { .dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3 };
    if (codec == ZC_CODEC_AAC) { cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC; cfg.dec_cfg = &aac; cfg.cfg_size = sizeof(aac); }
    if (esp_audio_simple_dec_open(&cfg, &s_dec) != ESP_AUDIO_ERR_OK) { ESP_LOGE(TAG, "decoder did not open"); s_dec = NULL; return; }
    s_active = true;
}

void radioplay_feed(const uint8_t *d, size_t n)
{
    if (!s_dec || !s_active) return;
    esp_audio_simple_dec_raw_t raw = { .buffer = (uint8_t *)d, .len = n };
    while (raw.len && s_active) {
        esp_audio_simple_dec_out_t out = { .buffer = s_out, .len = s_out_cap };
        esp_audio_err_t e = esp_audio_simple_dec_process(s_dec, &raw, &out);
        if (e == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            uint8_t *nb = heap_caps_realloc(s_out, out.needed_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!nb) { ESP_LOGE(TAG, "no memory for decoded audio"); return; }
            s_out = nb; s_out_cap = out.needed_size;
            continue;
        }
        if (e != ESP_AUDIO_ERR_OK) {                 /* damaged data: skip what was read */
            if (!raw.consumed) return;
        }
        if (out.decoded_size) {
            if (!s_rate) {
                esp_audio_simple_dec_info_t info;
                if (esp_audio_simple_dec_get_info(s_dec, &info) == ESP_AUDIO_ERR_OK && info.sample_rate) {
                    s_ch = info.channel ? info.channel : 2;
                    s_bits = info.bits_per_sample ? info.bits_per_sample : 16;
                    s_rate = info.sample_rate;
                    ESP_LOGI(TAG, "decoding %lu Hz, %u ch, %u bit", (unsigned long)s_rate, s_ch, s_bits);
                }
            }
            if (s_bits == 16 && s_rate) push_pcm((const int16_t *)out.buffer, out.decoded_size / (2 * s_ch));
        }
        if (!raw.consumed && !out.decoded_size) break;
        raw.buffer += raw.consumed;
        raw.len -= raw.consumed;
        raw.consumed = 0;
    }
}

void radioplay_stop(void)
{
    s_active = false;
    s_playing = false;
    if (s_dec) {
        vTaskDelay(pdMS_TO_TICKS(10));
        esp_audio_simple_dec_close(s_dec);
        s_dec = NULL;
    }
}

esp_err_t radioplay_init(uint32_t out_rate)
{
    s_out_rate = out_rate;
    esp_audio_dec_register_default();
    esp_audio_simple_dec_register_default();
    s_ring.buf = heap_caps_malloc(RING_FRAMES * sizeof(float) * 2, MALLOC_CAP_SPIRAM);
    if (!s_ring.buf) return ESP_ERR_NO_MEM;
    s_ring.mask = RING_FRAMES - 1;
    s_ring.head = 0; s_ring.base = RS_HIST;
    s_out_cap = 16384;
    s_out = heap_caps_malloc(s_out_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    rs_init();
    audio_add_source(render);
    return s_out ? ESP_OK : ESP_ERR_NO_MEM;
}
