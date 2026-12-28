/*
 * Voice: the box as a talk-and-listen point of the home server (voice_core.c has the conversation itself).
 *   microphones -> micdsp -> Hub        only between "Talk" and the end of the sentence, only if the key switched them on
 *   Hub -> answer -> speakers           over the music, which is turned down meanwhile
 *   GET /api/voice    state and the last conversation;   POST /api/voice {"talk":true} or {"stop":true}
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "zamp.h"
#include "zcore.h"
#include "voice_core.h"
#include "resampler.h"
#include "cJSON.h"
#include "mdns.h"
#include <math.h>
#include "esp_mac.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

static const char *TAG = "voice";
#define PORT 6053
#define ANS_FRAMES 131072                             /* 8 s ahead of what is heard; the Hub sends 10 % faster than real time */
#define PREBUF 3200                                   /* 0.2 s before the answer starts: rides out Wi-Fi hiccups */
static rs_ringf_t s_ans;
static volatile bool s_heard, s_flush, s_tail;        /* answer running; drop it; all of it has arrived */
static volatile vc_state_t s_state;
static volatile int64_t s_state_at;

/* audio task */
static size_t answer_src(float *lr, size_t frames)
{
    if (s_flush) { s_ans.base = s_ans.head; s_ans.frac = 0; s_heard = false; s_flush = false; return 0; }
    const int32_t fill = rs_fillf(&s_ans);
    if (!s_heard) { if (fill >= PREBUF || (s_tail && fill > RS_HIST)) s_heard = true; else return 0; }
    size_t n = rs_processf(&s_ans, ((uint64_t)16000 << 32) / audio_rate(), lr, frames);
    if (n < frames) s_heard = false;                  /* ran dry: collect a little again */
    return n;
}
static void put_mono(const int16_t *m, int n)
{
    while (n > 0) {
        int space = (int)(s_ans.mask + 1) - 64 - RS_HIST - rs_fillf(&s_ans);
        for (int w = 0; space <= 0 && w < 100 && !s_flush; w++) { vTaskDelay(pdMS_TO_TICKS(10)); space = (int)(s_ans.mask + 1) - 64 - RS_HIST - rs_fillf(&s_ans); }
        if (space <= 0) return;
        int k = n < space ? n : space;
        uint32_t h = s_ans.head;
        for (int i = 0; i < k; i++) { float *d = s_ans.buf[(h + i) & s_ans.mask]; d[0] = d[1] = m ? m[i] / 32768.0f : 0; }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        s_ans.head = h + k;
        if (m) m += k;
        n -= k;
    }
}
static void put_float(const float *f, int n)
{
    if ((int)(s_ans.mask + 1) - 64 - RS_HIST - rs_fillf(&s_ans) < n) return;
    uint32_t h = s_ans.head;
    for (int i = 0; i < n; i++) { float *d = s_ans.buf[(h + i) & s_ans.mask]; d[0] = d[1] = f[i]; }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    s_ans.head = h + n;
}
static void say(const int16_t *m, int n) { for (int w = 0; s_flush && w < 5; w++) vTaskDelay(pdMS_TO_TICKS(10)); s_tail = false; put_mono(m, n); }
static void say_stop(void) { s_flush = true; s_tail = false; }
static int say_left(void)                             /* asked only once the Hub has sent everything */
{
    if (s_flush) return 0;
    if (!s_tail) { put_mono(NULL, 2400); s_tail = true; }     /* 0.15 s of silence pushes the end through filter and buffers */
    int f = rs_fillf(&s_ans) - RS_HIST - 1;
    return f > 0 ? f : 0;
}

bool voice_active(void);
/* "I heard you, speak now": two bell notes, as loud as a spoken answer. At low volume it does not get quieter than at
   CHIME_MIN percent, or nobody would hear the prompt; muted stays muted. */
#define CHIME_MIN 45
static volatile bool s_chime, s_ask_chime;
static volatile int64_t s_amp_until;                  /* a sound without a conversation */
static volatile int64_t s_restore_at;                 /* room off: music stays silent until the amplifier sleeps again */
static void chime(void)
{
    enum { NOTE = 2080, TOTAL = NOTE + 4000 };        /* second note after 130 ms; about 0.35 s in all */
    const bool cold = amp_state() != AMP_ON;          /* asleep: the first tenths of a second would be lost */
    float g = audio_volume_gain(CHIME_MIN) / fmaxf(audio_volume_gain(audio_get_volume()), 1e-4f);
    if (g < 1) g = 1;
    s_amp_until = esp_timer_get_time() + 1200000;
    put_mono(NULL, cold ? 5600 : 320);
    for (int i = 0; i < TOTAL; i += 160) {
        float f[160];
        for (int k = 0; k < 160; k++) {
            float v = 0;
            for (int n = 0; n < 2; n++) {
                const int t = i + k - n * NOTE;
                if (t < 0) continue;
                const float x = t / 16000.0f, w = 2 * (float)M_PI * (n ? 1174.7f : 784.0f) * x;
                const float e = (t < 64 ? t / 64.0f : 1.0f) * expf(-x * 14.0f);
                v += e * (0.80f * sinf(w) + 0.14f * sinf(2 * w) + 0.06f * sinf(3 * w));
            }
            const int left = TOTAL - (i + k);
            f[k] = v * 0.55f * g * (left < 800 ? left / 800.0f : 1.0f);
        }
        put_float(f, 160);
    }
    put_mono(NULL, 800);
    s_tail = true;
}
void voice_chime_test(void) { s_ask_chime = true; }
/* presence test: one short beep, high = somebody came, low = the room is empty. Always as loud as volume 50 %, over the
   music, which is not touched; muted stays muted. With the room off only the beep is heard. */
static void beep(bool here)
{
    enum { N = 2400 };                                /* 0.15 s */
    const float g = audio_volume_gain(50) / fmaxf(audio_volume_gain(audio_get_volume()), 1e-3f), w = 2 * (float)M_PI * (here ? 1568.0f : 523.3f) / 16000.0f;
    const bool cold = amp_state() != AMP_ON;
    const int64_t now = esp_timer_get_time();
    s_amp_until = now + 1200000;
    if (!amp_requested()) { audio_duck(0); s_restore_at = now + 1200000; }
    put_mono(NULL, cold ? 5600 : 320);
    for (int i = 0; i < N; i += 160) {
        float f[160];
        for (int k = 0; k < 160; k++) {
            const int t = i + k, left = N - t;
            f[k] = 0.6f * g * sinf(w * t) * (t < 160 ? t / 160.0f : left < 480 ? left / 480.0f : 1.0f);
        }
        put_float(f, 160);
    }
    put_mono(NULL, 800);
    s_tail = true;
}
void voice_wake(const char *phrase, bool with_chime) { s_chime = with_chime; vc_wake(phrase); }

bool voice_needs_amp(void)
{
    return voice_active() || s_restore_at || esp_timer_get_time() < s_amp_until;
}
static void on_state(vc_state_t s)
{
    s_state = s; s_state_at = esp_timer_get_time();
    if (s == VC_LISTENING && s_chime) chime();
    s_chime = false;
    if (!amp_requested()) {                           /* only the answer may be heard */
        if (s == VC_IDLE || s == VC_ERROR) s_restore_at = s_state_at + 400000; else { s_restore_at = 0; audio_duck(0); }
    } else audio_duck(s == VC_LISTENING ? 0.03f : s == VC_THINKING ? 0.10f : s == VC_SPEAKING ? 0.07f : 1.0f);
    zc_notify();
}
int voice_light(void)
{
    switch (s_state) {
    case VC_LISTENING: return 1;
    case VC_THINKING:  return 2;
    case VC_SPEAKING:  return 3;
    case VC_ERROR:     return esp_timer_get_time() - s_state_at < 4000000 ? 4 : 0;
    default:           return 0;
    }
}
bool voice_active(void) { return s_state == VC_LISTENING || s_state == VC_THINKING || s_state == VC_SPEAKING; }
void voice_stop(void) { vc_stop(); }

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static void lg(const char *l) { ESP_LOGI(TAG, "%s", !strncmp(l, "voice: ", 7) ? l + 7 : l); }
static void mic_live(bool on) { mic_stream(on); }

static void voice_task(void *arg)
{
    static vc_platform_t p;
    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    zc_hostname(p.name, sizeof(p.name));
    zc_full_name(p.friendly, sizeof(p.friendly));
    snprintf(p.mac, sizeof(p.mac), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    strlcpy(p.version, esp_app_get_description()->version, sizeof(p.version));
    strlcpy(p.product, zc_product(), sizeof(p.product));
    p.now_ms = now_ms; p.log = lg; p.mic = mic_live; p.mic_read = mic_stream_read;
    p.say = say; p.say_left = say_left; p.say_stop = say_stop; p.state = on_state;
    while (zc_wifi_state() != ZC_WIFI_CONNECTED) vTaskDelay(pdMS_TO_TICKS(500));
    while (!vc_start(&p, PORT)) { ESP_LOGE(TAG, "port %d not available", PORT); vTaskDelay(pdMS_TO_TICKS(10000)); }
    char mac[13]; snprintf(mac, sizeof(mac), "%02x%02x%02x%02x%02x%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    mdns_txt_item_t txt[] = { { "friendly_name", p.friendly }, { "version", "2025.12.0" }, { "mac", mac }, { "platform", "ESP32" },
                              { "board", "esp32-s3-devkitc-1" }, { "network", "wifi" }, { "project_name", "Zumungo.Streamer-Amp" }, { "project_version", p.version } };
    if (mdns_service_add(p.name, "_esphomelib", "_tcp", PORT, txt, sizeof(txt) / sizeof(txt[0])) == ESP_OK) ESP_LOGI(TAG, "waiting for the Hub on port %d", PORT);
    for (;;) {
        vc_loop(50);
        if (s_ask_chime) { s_ask_chime = false; if (!voice_active()) chime(); }
        if (!voice_active()) { const int b = radar_beep(); if (b) beep(b == 1); }
        if (s_restore_at && esp_timer_get_time() > s_restore_at) { s_restore_at = 0; vTaskDelay(pdMS_TO_TICKS(150)); audio_duck(1.0f); }
    }
}

/* ---------- page ---------- */
static esp_err_t h_get(httpd_req_t *r)
{
    static const char *sn[] = { "idle", "listening", "thinking", "speaking", "error" };
    vc_status_t *v = malloc(sizeof(*v));
    if (!v) return httpd_resp_send_500(r);
    vc_get(v);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "state", sn[v->state]);
    cJSON_AddBoolToObject(j, "hub", v->hub);
    cJSON_AddBoolToObject(j, "mic_on", mic_is_on());
    cJSON_AddStringToObject(j, "heard", v->heard);
    cJSON_AddStringToObject(j, "answer", v->answer);
    cJSON_AddStringToObject(j, "error", v->error);
    free(v);
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!s) return httpd_resp_send_500(r);
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(r, s);
    free(s);
    return e;
}
static esp_err_t bad(httpd_req_t *r, const char *m)
{
    httpd_resp_set_status(r, "409 Conflict");
    httpd_resp_set_type(r, "application/json");
    char o[160]; snprintf(o, sizeof(o), "{\"ok\":false,\"error\":\"%s\"}", m);
    return httpd_resp_sendstr(r, o);
}
static esp_err_t h_post(httpd_req_t *r)
{
    char b[64] = "";
    int n = r->content_len < sizeof(b) ? httpd_req_recv(r, b, sizeof(b) - 1) : -1;
    if (n <= 0) return bad(r, "bad request");
    if (strstr(b, "\"stop\"")) vc_stop();
    else if (strstr(b, "\"talk\"")) {
        vc_status_t *v = malloc(sizeof(*v)); bool hub = false;
        if (v) { vc_get(v); hub = v->hub; free(v); }
        if (!mic_is_on()) return bad(r, "The microphones are off. Hold the - key on the box for 2 seconds first.");
        if (!hub) return bad(r, "The Hub is not connected to this box yet.");
        if (diag_busy()) return bad(r, "The microphone test is running.");
        vc_talk();
    } else return bad(r, "talk or stop");
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_sendstr(r, "{\"ok\":true}");
}
static void reg_task(void *arg)
{
    while (zc_web_add("/api/voice", HTTP_GET, h_get) == ESP_ERR_INVALID_STATE) vTaskDelay(pdMS_TO_TICKS(500));
    zc_web_add("/api/voice", HTTP_POST, h_post);
    vTaskDelete(NULL);
}

esp_err_t voice_init(void)
{
    s_ans.buf = heap_caps_calloc(ANS_FRAMES, sizeof(float) * 2, MALLOC_CAP_SPIRAM);
    if (!s_ans.buf) return ESP_ERR_NO_MEM;
    s_ans.mask = ANS_FRAMES - 1; s_ans.head = s_ans.base = RS_HIST;
    rs_init();
    audio_set_voice(answer_src);
    xTaskCreate(reg_task, "voicereg", 2560, NULL, 3, NULL);
    /* its stack is in PSRAM: this task never writes flash */
    return xTaskCreatePinnedToCoreWithCaps(voice_task, "voice", 8192, NULL, 5, NULL, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
