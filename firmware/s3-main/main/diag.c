/*
 * Sound tests from the box's own page.
 *   POST /api/diag {"record":"mics"}    5 s from both microphones (16 kHz). Only while somebody has switched the
 *                                       microphones on with the key at the box: never from the network alone.
 *   POST /api/diag {"record":"output"}  3 s of exactly what goes to the DAC (after EQ, volume and limiter).
 *   POST /api/diag {"play":"left"|"right"|"both"}   the microphone recording through the box's own speakers, at
 *                                       the current volume; music is silent meanwhile.  {"play":"stop"} ends it
 *   GET  /api/diag                      state, levels, limiter and amplifier warning counters
 *   GET  /api/diag?wav=1                the last recording
 * A recording lives in PSRAM only and is wiped a minute after it was made.
 */
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include "zamp.h"
#include "zcore.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"

static const char *TAG = "diag";
#define KEEP_US (60LL * 1000000)
typedef enum { D_NONE, D_RECORDING, D_READY, D_FAILED } d_state_t;
static volatile d_state_t s_state;
static bool s_mics;
static uint8_t *s_buf;                    /* 44-byte WAV header + samples */
static size_t s_len;
static float s_l_db, s_r_db;
static int64_t s_done_at;
static SemaphoreHandle_t s_lock;          /* s_buf */

/* playing a microphone recording: runs in the audio task, which never waits for s_lock; whoever frees the
   buffer stops the playing first and gives the audio task time to leave (play_stop) */
static volatile bool s_play;
static volatile double s_pos;             /* in 16 kHz frames; negative = silence while the amplifier wakes */
static volatile float s_pgain;
static volatile int s_pl, s_pr;           /* which channel each speaker gets */
#define MIC_RATE 16000
#define LEAD_S   0.5

static size_t play_src(float *out, size_t frames)
{
    if (!s_play) return 0;
    const int16_t *p = (const int16_t *)(s_buf + 44);
    const int n = (s_len - 44) / 4;
    const double st = (double)MIC_RATE / audio_rate();
    double pos = s_pos;
    for (size_t i = 0; i < frames; i++, pos += st) {
        int k = (int)pos;
        if (pos < 1 || k + 2 >= n) { out[2 * i] = out[2 * i + 1] = 0; continue; }
        const float t = (float)(pos - k), e = pos < 800 ? pos / 800 : n - pos < 800 ? (n - pos) / 800 : 1;   /* 50 ms fades */
        for (int c = 0; c < 2; c++) {
            const int16_t *q = p + 2 * k + (c ? s_pr : s_pl);
            float a = q[-2], b = q[0], d = q[2], f = q[4];                         /* cubic through 4 samples */
            float v = b + 0.5f * t * (d - a + t * (2 * a - 5 * b + 4 * d - f + t * (3 * (b - d) + f - a)));
            out[2 * i + c] = v * s_pgain * e;
        }
    }
    s_pos = pos;
    if (pos >= n) { s_play = false; audio_solo(NULL); }
    return frames;
}

bool diag_playing(void) { return s_play; }
/* copies the last microphone recording as one channel; returns samples (0 = none) */
size_t diag_mic_copy(int16_t *o, size_t max, float gain)
{
    size_t n = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state == D_READY && s_mics && s_buf) {
        const int16_t *p = (const int16_t *)(s_buf + 44);
        n = (s_len - 44) / 4; if (n > max) n = max;
        for (size_t i = 0; i < n; i++) { float v = (p[2 * i] + p[2 * i + 1]) * 0.5f * gain; o[i] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
    }
    xSemaphoreGive(s_lock);
    return n;
}
bool diag_busy(void) { return s_play || s_state == D_RECORDING; }

static void play_stop(void)
{
    if (!s_play) return;
    s_play = false;
    audio_solo(NULL);
    vTaskDelay(pdMS_TO_TICKS(30));
}

static void wav_header(uint8_t *h, uint32_t bytes, uint32_t rate, int bits)
{
    uint32_t v; uint16_t w;
    memcpy(h, "RIFF", 4); v = 36 + bytes; memcpy(h + 4, &v, 4); memcpy(h + 8, "WAVEfmt ", 8);
    v = 16; memcpy(h + 16, &v, 4); w = 1; memcpy(h + 20, &w, 2); w = 2; memcpy(h + 22, &w, 2);
    memcpy(h + 24, &rate, 4); v = rate * 2 * bits / 8; memcpy(h + 28, &v, 4);
    w = 2 * bits / 8; memcpy(h + 32, &w, 2); w = bits; memcpy(h + 34, &w, 2);
    memcpy(h + 36, "data", 4); memcpy(h + 40, &bytes, 4);
}

static void wipe(void)                    /* with s_lock */
{
    play_stop();
    if (s_buf) { memset(s_buf, 0, s_len); free(s_buf); s_buf = NULL; }
    s_len = 0;
}

static void rec_once(void)
{
    const uint32_t rate = s_mics ? 16000 : audio_rate();
    const size_t frames = (size_t)rate * (s_mics ? 5 : 3);
    const size_t bytes = frames * 2 * (s_mics ? 2 : 4);
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    wipe();
    s_buf = heap_caps_malloc(44 + bytes, MALLOC_CAP_SPIRAM);
    if (s_buf) {
        s_len = 44 + bytes;
        if (s_mics) {
            ok = mic_record((int16_t *)(s_buf + 44), frames, &s_l_db, &s_r_db) == ESP_OK;
        } else {
            audio_capture((int32_t *)(s_buf + 44), frames);
            for (int i = 0; i < 60 && audio_capturing(); i++) vTaskDelay(pdMS_TO_TICKS(100));
            ok = !audio_capturing();
            audio_capture(NULL, 0);
            if (ok) {
                const int32_t *p = (const int32_t *)(s_buf + 44);
                float pk[2] = { 0, 0 };
                for (size_t i = 0; i < frames * 2; i++) { float a = fabsf(p[i] / 2147483648.0f); if (a > pk[i & 1]) pk[i & 1] = a; }
                s_l_db = pk[0] > 1e-6f ? 20 * log10f(pk[0]) : -120; s_r_db = pk[1] > 1e-6f ? 20 * log10f(pk[1]) : -120;
            }
        }
        if (ok) wav_header(s_buf, bytes, rate, s_mics ? 16 : 32); else wipe();
    }
    xSemaphoreGive(s_lock);
    s_done_at = esp_timer_get_time();
    s_state = ok ? D_READY : D_FAILED;
    ESP_LOGI(TAG, "%s recording %s: left %.1f dB, right %.1f dB", s_mics ? "microphone" : "output", ok ? "ready" : "failed", s_l_db, s_r_db);
    while (ok && (s_play || esp_timer_get_time() - s_done_at < KEEP_US) && s_done_at) vTaskDelay(pdMS_TO_TICKS(500));
    if (ok) { xSemaphoreTake(s_lock, portMAX_DELAY); wipe(); xSemaphoreGive(s_lock); s_state = D_NONE; }
}

/* made once at the start: while music streams in there may be no memory left to make a task */
static TaskHandle_t s_rec;
static void rec_task(void *arg) { for (;;) { ulTaskNotifyTake(pdTRUE, portMAX_DELAY); rec_once(); } }

static esp_err_t h_get(httpd_req_t *r)
{
    char q[32] = "";
    if (httpd_req_get_url_query_str(r, q, sizeof(q)) == ESP_OK && strstr(q, "wav=1")) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        esp_err_t e;
        if (s_state != D_READY || !s_buf) { httpd_resp_set_status(r, "404 Not Found"); e = httpd_resp_sendstr(r, "no recording"); }
        else {
            httpd_resp_set_type(r, "audio/wav");
            httpd_resp_set_hdr(r, "Cache-Control", "no-store");
            e = ESP_OK;
            for (size_t o = 0; o < s_len && e == ESP_OK; o += 8192)
                e = httpd_resp_send_chunk(r, (const char *)s_buf + o, s_len - o < 8192 ? s_len - o : 8192);
            if (e == ESP_OK) e = httpd_resp_send_chunk(r, NULL, 0);
        }
        xSemaphoreGive(s_lock);
        return e;
    }
    static const char *sn[] = { "none", "recording", "ready", "failed" };
    audio_limit_t lim; audio_limit_get(&lim);
    char o[460];
    snprintf(o, sizeof(o), "{\"state\":\"%s\",\"source\":\"%s\",\"left_db\":%.1f,\"right_db\":%.1f,\"mic_on\":%s,"
             "\"out_peak_db\":%.1f,\"ceiling_db\":%.1f,\"limit_now_db\":%.1f,\"limit_max_db\":%.1f,\"limited_ms\":%lu,"
             "\"amp_warnings\":%lu,\"amp_faults\":%lu,\"play_s\":%.2f}",
             sn[s_state], s_mics ? "mics" : "output", s_l_db, s_r_db, mic_is_on() ? "true" : "false",
             audio_out_peak_dbfs(), lim.ceiling_db, lim.now_db, lim.max_db, (unsigned long)lim.limited_ms,
             (unsigned long)amp_warning_count(), (unsigned long)amp_fault_count(),
             s_play ? (s_pos > 0 ? s_pos / MIC_RATE : 0) : -1.0);
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, o);
}

static esp_err_t bad(httpd_req_t *r, const char *st, const char *m)
{
    httpd_resp_set_status(r, st);
    httpd_resp_set_type(r, "application/json");
    char o[160]; snprintf(o, sizeof(o), "{\"ok\":false,\"error\":\"%s\"}", m);
    return httpd_resp_sendstr(r, o);
}

static esp_err_t play(httpd_req_t *r, const char *b)
{
    esp_err_t e = ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    play_stop();
    if (!strstr(b, "\"stop\"")) {
        if (s_state != D_READY || !s_mics || !s_buf) e = bad(r, "409 Conflict", "The recording has been wiped. Record again.");
        else if (!amp_requested()) e = bad(r, "409 Conflict", "The room is off. Switch it on to hear the recording on the box.");
        else {
            const int16_t *p = (const int16_t *)(s_buf + 44);
            const size_t n = (s_len - 44) / 4;
            s_pl = strstr(b, "\"right\"") ? 1 : 0; s_pr = strstr(b, "\"left\"") ? 0 : 1;
            int pk = 1;
            for (size_t i = 0; i < n; i++) { int a = abs(p[2 * i + s_pl]), c = abs(p[2 * i + s_pr]); if (a > pk) pk = a; if (c > pk) pk = c; }
            float g = 0.6f / pk;
            s_pgain = g > 0.02f ? 0.02f : g;                /* at most +56 dB: silence stays quiet */
            s_pos = -LEAD_S * MIC_RATE;
            s_done_at = esp_timer_get_time();               /* another minute */
            audio_solo(play_src);
            s_play = true;
            httpd_resp_set_type(r, "application/json");
            e = httpd_resp_sendstr(r, "{\"ok\":true}");
        }
    } else { httpd_resp_set_type(r, "application/json"); e = httpd_resp_sendstr(r, "{\"ok\":true}"); }
    xSemaphoreGive(s_lock);
    return e;
}

static esp_err_t h_post(httpd_req_t *r)
{
    char b[96] = "";
    int n = r->content_len < sizeof(b) ? httpd_req_recv(r, b, sizeof(b) - 1) : -1;
    if (n <= 0) return bad(r, "400 Bad Request", "bad request");
    if (voice_active() && !strstr(b, "\"output\"")) return bad(r, "409 Conflict", "The assistant is using the microphones.");
    if (strstr(b, "\"play\"")) return play(r, b);
    bool mics = strstr(b, "\"mics\"") != NULL;
    if (!mics && !strstr(b, "\"output\"")) return bad(r, "400 Bad Request", "record: mics or output");
    if (s_state == D_RECORDING) return bad(r, "409 Conflict", "already recording");
    if (s_state == D_READY) s_done_at = 0;                  /* lets the old task wipe and end */
    for (int i = 0; i < 20 && s_state == D_READY; i++) vTaskDelay(pdMS_TO_TICKS(50));
    if (s_state == D_READY) return bad(r, "409 Conflict", "busy, try again");
    if (mics && !mic_is_on()) return bad(r, "403 Forbidden", "The microphones are off. Hold the - key on the box for 2 seconds first.");
    s_mics = mics;
    s_state = D_RECORDING;
    if (mics) ui_show_mics(6000);
    if (!s_rec) { s_state = D_FAILED; return bad(r, "500 Internal Server Error", "no memory"); }
    xTaskNotifyGive(s_rec);
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_sendstr(r, "{\"ok\":true}");
}

static void reg_task(void *arg)
{
    while (zc_web_add("/api/diag", HTTP_GET, h_get) == ESP_ERR_INVALID_STATE) vTaskDelay(pdMS_TO_TICKS(500));
    zc_web_add("/api/diag", HTTP_POST, h_post);
    vTaskDelete(NULL);
}

void diag_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (xTaskCreatePinnedToCoreWithCaps(rec_task, "diag", 4096, NULL, 5, &s_rec, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) s_rec = NULL;
    xTaskCreate(reg_task, "diagreg", 2560, NULL, 3, NULL);
}
