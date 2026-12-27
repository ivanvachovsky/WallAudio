/*
 * Input level, the part around level_core.c: finds out which source and station is playing, remembers how loud each
 * one is, and answers /api/input for the page. Automatic, or a fixed trim for each kind of source.
 */
#include <string.h>
#include <math.h>
#include "zamp.h"
#include "zcore.h"
#include "cJSON.h"
#include "nvs.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
static const char *TAG = "level";

static const char *const KIND[] = { "radio", "bluetooth", "Spotify", "AirPlay", "Music Assistant", "DLNA" };
#define KINDS 6
#define MEM   60
typedef struct { uint32_t key; int16_t lufs10; uint16_t used; } mem_t;
static EXT_RAM_BSS_ATTR mem_t s_mem[MEM];
static uint16_t s_clock;                                    /* the entry used longest ago goes first */
static uint8_t s_auto = 1;                                  /* one bit for each kind of source */
static int8_t s_trim[KINDS];
static volatile int s_kind = -1;                            /* the source playing now, or the last one */
static volatile bool s_playing, s_known, s_save;
static uint32_t s_key;

static uint32_t hash(uint32_t h, const char *t) { for (; *t; t++) h = (h ^ (uint8_t)*t) * 16777619u; return h; }
static mem_t *find(uint32_t key) { for (int i = 0; i < MEM; i++) if (s_mem[i].key == key && s_mem[i].used) return &s_mem[i]; return NULL; }

/* Every kind of source has its own choice, Auto or by hand, and its own setting by hand (Ivan, Dec 26: "return both, if I
   want 0 dB then I'll put it manually"). To begin with: Auto for Internet radio, 0 dB by hand for everything else - one
   level learned from loud songs took 4.2 dB off a very quiet prelude. */
#define RADIO 0
static bool automatic(void) { return s_kind >= 0 && (s_auto >> s_kind & 1); }
static void mode(void) { audio_level_mode(automatic(), s_kind >= 0 ? s_trim[s_kind] : 0); }

/* keep what was learned: at least 20 s of sound, and only if it differs from what we have (flash wears) */
static void remember(void)
{
    float g, l, t; audio_level_get(&g, &l, &t);
    if (!s_key || t < (s_known ? 90 : 20) || l < -60) return;
    mem_t *m = find(s_key);
    if (m && fabsf(m->lufs10 / 10.0f - l) < 0.7f) return;
    if (!m) { m = &s_mem[0]; for (int i = 1; i < MEM; i++) if (s_mem[i].used < m->used) m = &s_mem[i]; }
    m->key = s_key; m->lufs10 = (int16_t)lroundf(l * 10); m->used = ++s_clock ? s_clock : (s_clock = 1);
    s_save = true;
    ESP_LOGI(TAG, "remembered: %.1f LUFS, input %+.1f dB", l, g);
}

static void store(void)
{
    nvs_handle_t h;
    if (nvs_open("level", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "auto", s_auto); nvs_set_u8(h, "rule", 3); nvs_set_blob(h, "trim", s_trim, sizeof(s_trim)); nvs_set_blob(h, "mem", s_mem, sizeof(s_mem));
    nvs_commit(h); nvs_close(h);
}

static void level_task(void *arg)
{
    static EXT_RAM_BSS_ATTR zc_radio_status_t rs;
    static EXT_RAM_BSS_ATTR zc_state_t st;
    int64_t kept = esp_timer_get_time(), heard = kept;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(250));
        memset(&st, 0, sizeof(st));
        zc_platform()->get_state(&st);
        ui_set_playing(st.playing, st.ctl_source && st.ctl_source[0]);
        netwatch_tick(st.playing && !strcmp(st.source, "Music Assistant"));
        int k = -1;
        for (int i = 0; i < KINDS; i++) if (!strcmp(st.source, KIND[i])) k = i;
        s_playing = k >= 0;
        if (k >= 0) heard = esp_timer_get_time();
        else if (s_key && esp_timer_get_time() - heard > 60000000LL) { remember(); s_key = 0; }      /* a minute of nothing: the next play counts as chosen anew */
        if (k >= 0) {
            uint32_t key = hash(2166136261u, KIND[k]);
            if (k == 0) {                                   /* every station by its name; without one, by its address without the ?... */
                zc_radio_status(&rs);
                char *q = strchr(rs.url, '?'); if (q) *q = 0;
                key = hash(key, rs.station[0] ? rs.station : rs.url);
            }
            if (key != s_key) {
                remember();                                 /* the old one */
                mem_t *m = find(key);
                s_key = key; s_kind = k; s_known = m != NULL;
                if (m) m->used = ++s_clock ? s_clock : (s_clock = 1);
                mode();
                audio_level_source(m != NULL, m ? m->lufs10 / 10.0f : 0);
                if (automatic()) ESP_LOGI(TAG, "%s %s: auto, %s", KIND[k], k ? "" : rs.station, m ? "heard before" : "new");
                else ESP_LOGI(TAG, "%s: input %+d dB, by hand", KIND[k], s_trim[k]);
                kept = esp_timer_get_time();
            } else if (esp_timer_get_time() - kept > 120000000LL) { kept = esp_timer_get_time(); remember(); }
        }
        if (s_save && zc_quiet()) { s_save = false; store(); }
    }
}

static esp_err_t send(httpd_req_t *r)
{
    float g, l, t; audio_level_get(&g, &l, &t);
    char o[288];
    snprintf(o, sizeof(o), "{\"auto\":%s,\"source\":\"%s\",\"playing\":%s,\"gain_db\":%.1f,\"trim_db\":%d,\"loudness\":%.1f,\"heard_s\":%.0f,\"known\":%s,\"locked\":%s}",
             automatic() ? "true" : "false", s_kind >= 0 ? KIND[s_kind] : "", s_playing ? "true" : "false", g, s_kind >= 0 ? s_trim[s_kind] : 0, l, t, s_known ? "true" : "false", audio_level_locked() ? "true" : "false");
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, o);
}
static esp_err_t h_get(httpd_req_t *r) { return send(r); }
static esp_err_t h_post(httpd_req_t *r)
{
    char b[96] = "";
    int n = r->content_len < sizeof(b) ? httpd_req_recv(r, b, sizeof(b) - 1) : -1;
    cJSON *j = n > 0 ? cJSON_Parse(b) : NULL, *v;
    if (!j) { httpd_resp_set_status(r, "400 Bad Request"); return httpd_resp_sendstr(r, "{\"ok\":false,\"error\":\"bad request\"}"); }
    if (cJSON_IsBool(v = cJSON_GetObjectItem(j, "auto")) && s_kind >= 0) s_auto = cJSON_IsTrue(v) ? s_auto | 1 << s_kind : s_auto & ~(1 << s_kind);
    if (cJSON_IsNumber(v = cJSON_GetObjectItem(j, "trim_db")) && s_kind >= 0) s_trim[s_kind] = v->valueint < -15 ? -15 : v->valueint > 6 ? 6 : v->valueint;
    cJSON_Delete(j);
    mode();
    s_save = true;
    return send(r);
}
static void reg_task(void *arg)
{
    while (zc_web_add("/api/input", HTTP_GET, h_get) == ESP_ERR_INVALID_STATE) vTaskDelay(pdMS_TO_TICKS(500));
    zc_web_add("/api/input", HTTP_POST, h_post);
    vTaskDelete(NULL);
}

void level_init(void)
{
    nvs_handle_t h;
    if (nvs_open("level", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "auto", &s_auto);
        size_t n = sizeof(s_trim); if (nvs_get_blob(h, "trim", s_trim, &n) != ESP_OK || n != sizeof(s_trim)) memset(s_trim, 0, sizeof(s_trim));
        uint8_t rule = 1; nvs_get_u8(h, "rule", &rule);
        if (rule < 2) for (int i = 1; i < KINDS; i++) s_trim[i] = 0;      /* up to 0.15.6 a trim could be left over from Auto */
        if (rule < 3) s_auto = s_auto ? 1 << RADIO : 0;                  /* it was one switch for all */
        n = sizeof(s_mem); if (nvs_get_blob(h, "mem", s_mem, &n) != ESP_OK || n != sizeof(s_mem)) memset(s_mem, 0, sizeof(s_mem));
        nvs_close(h);
        for (int i = 0; i < MEM; i++) if (s_mem[i].used > s_clock) s_clock = s_mem[i].used;
    }
    mode();
    xTaskCreate(reg_task, "lvreg", 2560, NULL, 3, NULL);
    xTaskCreate(level_task, "level", 3584, NULL, 3, NULL);
}
