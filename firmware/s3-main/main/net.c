/*
 * Joins the box to the network side (zcore): Wi-Fi, settings page, Home Assistant, internet radio.
 * This file is the bridge: it gives zcore the box's real readings and carries its commands to the
 * amplifier, audio path, Bluetooth chip and lights.
 */
#include <stdlib.h>
#include <string.h>
#include "zamp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/timers.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "ap_zamp.h"
#include "cJSON.h"
#include "nvs.h"
#include "zspot.h"
#include "zcore.h"
#include "zlink.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "net";
static uint32_t s_rate_at_boot;
static bool s_radio_on;
static esp_timer_handle_t s_save_vol, s_restart;

/* Which source the playback buttons act on: the one playing, else the one that played last. */
typedef enum { SRC_NONE, SRC_RADIO, SRC_SPIN, SRC_BT, SRC_SLIM, SRC_AIRPLAY, SRC_SPOTIFY, SRC_DLNA } src_t;

/* ---------------- AirPlay ---------------- */
static volatile bool s_ap_playing;
static void sp_try_start(void);
static esp_err_t h_spotify(httpd_req_t *r);
static void ap_name(char *out, size_t n) { zc_full_name(out, n); }
static void ap_set_volume(int pct) { net_set_volume(pct); }
static void ap_playing(bool on)
{
    s_ap_playing = on;
    spin_own_source(SPIN_OWN_AIRPLAY, on);
    if (on) {                                        /* the most recently started source wins */
        zc_radio_stop();
        zs_yield(true);
        dlna_yield(true);
        slim_pause();
        bt_status_t b; btlink_get(&b);
        if (b.streaming) btlink_cmd(ZL_CMD_PAUSE);
    }
    zc_notify();
}
static void ap_changed(void) { zc_notify(); }
static bool ap_sounding(void) { if (!s_ap_playing) return false; ap_status_t a; ap_get(&a); return a.playing; }
static const ap_host_t s_ap_host = { .name = ap_name, .set_volume = ap_set_volume, .playing = ap_playing, .changed = ap_changed };
static size_t get_cover(uint8_t *out, size_t cap, char *ctype, size_t ctn) { return ap_art(out, cap, ctype, ctn); }

/* AirPlay starts last, once the box is on the network: whatever happens in it, the box stays
   reachable and its log can be read. */
/* Safe mode: if the box crashed 3 times in a row, the network sources (AirPlay, Spotify) are not
   started, so the box stays reachable and can be updated. The count survives restarts in PSRAM. */
typedef struct { uint32_t magic, crashes; } boot_guard_t;
static EXT_RAM_NOINIT_ATTR boot_guard_t s_guard;
#define GUARD_MAGIC 0x5A475244

/* on the esp_timer task (6 KB stack): a log line overflows the 2 KB FreeRTOS timer task and corrupts memory */
static void guard_clear(void *arg) { s_guard.crashes = 0; ESP_LOGI(TAG, "ran 3 minutes without a crash"); }

static volatile bool s_sp_allowed;      /* Spotify may start (not before the network wait, never in safe mode) */
static void ap_start_task(void *arg)
{
    zc_web_add("/api/spotify", HTTP_GET, h_spotify);     /* settings work right away; Spotify itself starts later */
    zc_web_add("/api/spotify", HTTP_POST, h_spotify);
    esp_reset_reason_t rr = esp_reset_reason();
    if (s_guard.magic != GUARD_MAGIC || rr == ESP_RST_POWERON) { s_guard.magic = GUARD_MAGIC; s_guard.crashes = 0; }
    if (rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT) s_guard.crashes++;
    else if (rr != ESP_RST_POWERON) s_guard.crashes = 0;
    static esp_timer_handle_t guard;
    esp_timer_create_args_t ga = { .callback = guard_clear, .name = "guard" };
    if (esp_timer_create(&ga, &guard) == ESP_OK) esp_timer_start_once(guard, 180LL * 1000000);
    if (s_guard.crashes >= 3) {
        ESP_LOGE(TAG, "safe mode: %lu crashes in a row, AirPlay and Spotify are not started", (unsigned long)s_guard.crashes);
        vTaskDelete(NULL);
        return;
    }
    while (zc_wifi_state() != ZC_WIFI_CONNECTED) vTaskDelay(pdMS_TO_TICKS(1000));
    vTaskDelay(pdMS_TO_TICKS(60000));                 /* leaves time for an update right after a restart */
    size_t in0 = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    ESP_LOGI(TAG, "starting AirPlay (%u bytes of internal memory free)", (unsigned)in0);
    esp_err_t e = ap_start(&s_ap_host, net_audio_rate());
    if (e == ESP_OK) audio_add_source(ap_render);
    ESP_LOGI(TAG, "AirPlay %s; internal memory free %u (used %d)", e == ESP_OK ? "running" : esp_err_to_name(e),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (int)(in0 - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    vTaskDelay(pdMS_TO_TICKS(2000));
    s_sp_allowed = true;
    sp_try_start();
    ESP_LOGI(TAG, "internal memory free after Spotify: %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    vTaskDelete(NULL);
}

/* ---------------- Spotify Connect ---------------- */
static volatile bool s_sp_playing, s_sp_started;
static void sp_playing(bool on)
{
    s_sp_playing = on;
    spin_own_source(SPIN_OWN_SPOTIFY, on);
    if (on) {
        zc_radio_stop();
        slim_pause();
        ap_yield(true);
        dlna_yield(true);
        bt_status_t b; btlink_get(&b);
        if (b.streaming) btlink_cmd(ZL_CMD_PAUSE);
    }
    zc_notify();
}
/* the Spotify task runs on a PSRAM stack and must not write flash: a short task with an internal stack does it */
static void sp_save_task(void *arg)
{
    char *json = (char *)arg;
    nvs_handle_t h;
    if (nvs_open("spotify", NVS_READWRITE, &h) == ESP_OK) {
        if (json[0]) nvs_set_str(h, "cred", json); else nvs_erase_key(h, "cred");
        nvs_commit(h);
        nvs_close(h);
    }
    free(json);
    vTaskDelete(NULL);
}
static void sp_save_login(const char *json)
{
    char *c = strdup(json ? json : "");
    if (c && xTaskCreate(sp_save_task, "sp_save", 4096, c, 3, NULL) != pdPASS) free(c);
}
static const zs_host_t s_sp_host = { .name = ap_name, .set_volume = ap_set_volume, .playing = sp_playing, .changed = ap_changed, .save_login = sp_save_login };
static bool sp_sounding(void) { if (!s_sp_playing) return false; zs_status_t z; zs_get(&z); return z.playing; }

static bool sp_creds(char *id, size_t idn, char *sec, size_t secn)
{
    nvs_handle_t h;
    if (nvs_open("spotify", NVS_READONLY, &h) != ESP_OK) return false;
    bool ok = nvs_get_str(h, "id", id, &idn) == ESP_OK && nvs_get_str(h, "secret", sec, &secn) == ESP_OK && id[0] && sec[0];
    nvs_close(h);
    return ok;
}

/* a string from the "spotify" store, malloc'd (NULL if missing) */
static char *sp_get_str(const char *key)
{
    nvs_handle_t h;
    size_t n = 0;
    char *v = NULL;
    if (nvs_open("spotify", NVS_READONLY, &h) != ESP_OK) return NULL;
    if (nvs_get_str(h, key, NULL, &n) == ESP_OK && n > 1 && (v = malloc(n)) && nvs_get_str(h, key, v, &n) != ESP_OK) { free(v); v = NULL; }
    nvs_close(h);
    return v;
}
static void sp_set_strs(cJSON *o, const char *const *keys, int nkeys)
{
    nvs_handle_t h;
    if (nvs_open("spotify", NVS_READWRITE, &h) != ESP_OK) return;
    for (int i = 0; i < nkeys; i++) {
        cJSON *v = cJSON_GetObjectItem(o, keys[i]);
        if (!o) nvs_erase_key(h, keys[i]);
        else if (cJSON_IsString(v) && strlen(v->valuestring) < 1000) nvs_set_str(h, keys[i], v->valuestring);
        else if (cJSON_IsNumber(v)) { char b[24]; snprintf(b, sizeof(b), "%.0f", v->valuedouble); nvs_set_str(h, keys[i], b); }
    }
    nvs_commit(h);
    nvs_close(h);
}

static void sp_try_start(void)
{
    if (s_sp_started || !s_sp_allowed) return;
    char id[80], sec[80];
    if (!sp_creds(id, sizeof(id), sec, sizeof(sec))) { ESP_LOGI(TAG, "Spotify Connect waits for a client ID and secret (box page)"); return; }
    char *cred = sp_get_str("cred");
    if (zs_start(&s_sp_host, net_audio_rate(), id, sec, cred) == ESP_OK) {
        s_sp_started = true;
        audio_add_source(zs_render);
        if (!cred) {                                /* signed in on the page before Spotify had started */
            char *u = sp_get_str("user"), *a = sp_get_str("access");
            if (a) zs_login_token(u ? u : "", a);
            free(u); free(a);
        }
    }
    free(cred);
    memset(sec, 0, sizeof(sec));
}

/* GET: is Spotify set up?  GET ?tokens=1: the Web API tokens for the box page.
   POST {"id","secret"}: the app's ID (kept on the box; the secret is never sent back).
   POST {"login":{"user","access","refresh","expires"}}: signed in on Spotify's page: keep it and sign the box in.
   POST {"tokens":{"access","refresh","expires"}}: the page refreshed the tokens.   POST {"logout":true} */
static const char *const SP_TOK[] = { "user", "access", "refresh", "expires" };
static esp_err_t h_spotify(httpd_req_t *r)
{
    if (r->method == HTTP_POST) {
        if (r->content_len <= 0 || r->content_len > 4000) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "bad request");
        char *buf = calloc(1, r->content_len + 1);
        int got = 0;
        while (buf && got < (int)r->content_len) { int n = httpd_req_recv(r, buf + got, r->content_len - got); if (n <= 0) break; got += n; }
        cJSON *j = buf ? cJSON_Parse(buf) : NULL;
        free(buf);
        cJSON *id = cJSON_GetObjectItem(j, "id"), *sec = cJSON_GetObjectItem(j, "secret");
        cJSON *login = cJSON_GetObjectItem(j, "login"), *tok = cJSON_GetObjectItem(j, "tokens");
        if (cJSON_IsString(id) && cJSON_IsString(sec) && strlen(id->valuestring) <= 64 && strlen(sec->valuestring) <= 64) {
            nvs_handle_t h;
            if (nvs_open("spotify", NVS_READWRITE, &h) == ESP_OK) {
                nvs_set_str(h, "id", id->valuestring);
                nvs_set_str(h, "secret", sec->valuestring);
                nvs_commit(h);
                nvs_close(h);
            }
            if (s_sp_started) zs_set_app(id->valuestring, sec->valuestring); else sp_try_start();
        } else if (cJSON_IsObject(login) && cJSON_IsString(cJSON_GetObjectItem(login, "access"))) {
            sp_set_strs(login, SP_TOK, 4);
            sp_try_start();
            cJSON *u = cJSON_GetObjectItem(login, "user");
            zs_login_token(cJSON_IsString(u) ? u->valuestring : "", cJSON_GetObjectItem(login, "access")->valuestring);
        } else if (cJSON_IsObject(tok)) {
            sp_set_strs(tok, SP_TOK + 1, 3);
        } else if (cJSON_IsTrue(cJSON_GetObjectItem(j, "logout"))) {
            sp_set_strs(NULL, SP_TOK, 4);
            zs_logout();
        } else {
            cJSON_Delete(j);
            return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "nothing to do");
        }
        cJSON_Delete(j);
    }
    char q[16] = "";
    bool want_tokens = httpd_req_get_url_query_str(r, q, sizeof(q)) == ESP_OK && strstr(q, "tokens=1");
    char id[80], sec[80];
    bool have = sp_creds(id, sizeof(id), sec, sizeof(sec));
    memset(sec, 0, sizeof(sec));
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "configured", have);
    cJSON_AddBoolToObject(o, "running", s_sp_started);
    cJSON_AddBoolToObject(o, "linked", zs_signed_in());
    if (have) cJSON_AddStringToObject(o, "client_id", id);
    for (int i = 0; i < 4; i++) {
        if (i > 0 && i < 3 && !want_tokens) continue;      /* tokens only when asked */
        char *v = sp_get_str(SP_TOK[i]);
        if (v) { cJSON_AddStringToObject(o, SP_TOK[i], v); free(v); }
    }
    char *out = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send(r, out ? out : "{}", HTTPD_RESP_USE_STRLEN);
    free(out);
    return e;
}

void net_airplay_start(void)
{
    xTaskCreate(ap_start_task, "ap_start", 10240, NULL, 3, NULL);   /* internal stack: it saves keys to flash */
}
static volatile src_t s_last_src = SRC_NONE;

static src_t active_src(const bt_status_t *b)
{
    if (s_radio_on) return SRC_RADIO;
    if (ap_sounding()) return SRC_AIRPLAY;
    if (sp_sounding()) return SRC_SPOTIFY;
    if (dlna_playing()) return SRC_DLNA;
    if (spin_playing()) return SRC_SPIN;
    if (b->streaming) return SRC_BT;
    if (slim_playing()) return SRC_SLIM;
    return SRC_NONE;
}

/* the source the buttons control, and whether it is playing */
static src_t ctl_src(const bt_status_t *b, bool *playing)
{
    src_t a = active_src(b);
    *playing = a != SRC_NONE;
    if (a != SRC_NONE) { s_last_src = a; return a; }
    src_t l = s_last_src;
    if (l == SRC_SPIN && !spin_connected()) l = SRC_NONE;
    if (l == SRC_BT && !(b->state == ZL_ST_CONNECTED || b->state == ZL_ST_STREAMING)) l = SRC_NONE;
    if (l == SRC_RADIO && zc_radio_last_preset() < 0) l = SRC_NONE;
    if (l == SRC_SLIM) l = SRC_NONE;                   /* the fallback player cannot be resumed from here */
    if (l == SRC_AIRPLAY) { ap_status_t a; ap_get(&a); if (!a.connected) l = SRC_NONE; }
    if (l == SRC_SPOTIFY) { zs_status_t z; zs_get(&z); if (!z.connected) l = SRC_NONE; }
    if (l == SRC_DLNA && !dlna_has_media()) l = SRC_NONE;
    return l;
}

static void fill_playback(zc_state_t *s, const bt_status_t *b)
{
    bool playing;
    src_t c = ctl_src(b, &playing);
    s->playing = playing;
    s->ctl_source = c == SRC_RADIO ? "radio" : (c == SRC_SPIN || c == SRC_SLIM) ? "Music Assistant" : c == SRC_BT ? "bluetooth" :
                    c == SRC_AIRPLAY ? "AirPlay" : c == SRC_SPOTIFY ? "Spotify" : c == SRC_DLNA ? "DLNA" : "";
    const uint16_t pp = ZC_CAP(ZC_TR_PLAY_PAUSE) | ZC_CAP(ZC_TR_PLAY) | ZC_CAP(ZC_TR_PAUSE);
    switch (c) {
    case SRC_RADIO: {
        s->caps = pp | ZC_CAP(ZC_TR_STOP);
        zc_settings_t *c = malloc(sizeof(*c));            /* next/previous need a second saved station */
        if (c) {
            zc_settings_get(c);
            int n = 0;
            for (int i = 0; i < ZC_PRESETS; i++) if (c->radio[i].url[0]) n++;
            free(c);
            if (n >= 2) s->caps |= ZC_CAP(ZC_TR_NEXT) | ZC_CAP(ZC_TR_PREV);
        }
        break;
    }
    case SRC_SPIN: {
        spin_ctl_t k; spin_get_ctl(&k);
        s->caps = k.caps;
        if (k.caps & (ZC_CAP(ZC_TR_PLAY) | ZC_CAP(ZC_TR_PAUSE))) s->caps |= ZC_CAP(ZC_TR_PLAY_PAUSE);
        s->shuffle = k.shuffle; s->repeat = k.repeat;
        s->dur_ms = k.dur_ms; s->pos_ms = k.dur_ms ? k.pos_ms : 0;
        s->seek_max_ms = k.seek_max_ms;
        if (!playing && !s->title[0])
            spin_now_playing(s->title, sizeof(s->title), s->artist, sizeof(s->artist), s->album, sizeof(s->album), s->art, sizeof(s->art));
        break;
    }
    case SRC_BT:
        s->caps = pp | ZC_CAP(ZC_TR_STOP) | ZC_CAP(ZC_TR_NEXT) | ZC_CAP(ZC_TR_PREV);
        s->dur_ms = b->dur_ms;
        if (b->pos_at_us) {
            int64_t p = (int64_t)b->pos_ms + (playing ? (esp_timer_get_time() - b->pos_at_us) / 1000 : 0);
            if (b->dur_ms && p > b->dur_ms) p = b->dur_ms;
            s->pos_ms = (uint32_t)p;
        }
        if (!playing && !s->title[0]) { strlcpy(s->title, b->title, sizeof(s->title)); strlcpy(s->artist, b->artist, sizeof(s->artist)); }
        break;
    case SRC_SLIM:
        s->caps = ZC_CAP(ZC_TR_PLAY_PAUSE) | ZC_CAP(ZC_TR_PAUSE) | ZC_CAP(ZC_TR_STOP);
        break;
    case SRC_SPOTIFY: {
        zs_status_t z; zs_get(&z);
        s->caps = pp | ZC_CAP(ZC_TR_STOP) | ZC_CAP(ZC_TR_NEXT) | ZC_CAP(ZC_TR_PREV);
        s->dur_ms = z.dur_ms;
        if (z.dur_ms) {
            int64_t p = (int64_t)z.pos_ms + (z.playing && z.pos_at_us ? (esp_timer_get_time() - z.pos_at_us) / 1000 : 0);
            s->pos_ms = (uint32_t)(p > z.dur_ms ? z.dur_ms : p);
        }
        if (!s->title[0]) {
            strlcpy(s->title, z.title, sizeof(s->title)); strlcpy(s->artist, z.artist, sizeof(s->artist));
            strlcpy(s->album, z.album, sizeof(s->album)); strlcpy(s->art, z.art, sizeof(s->art));
        }
        break;
    }
    case SRC_DLNA: {
        dlna_status_t d; dlna_get(&d);
        s->caps = pp | ZC_CAP(ZC_TR_STOP) | ZC_CAP(ZC_TR_PREV) | (d.has_next ? ZC_CAP(ZC_TR_NEXT) : 0) | (d.dur_ms ? ZC_CAP(ZC_TR_SEEK) : 0);
        s->dur_ms = d.dur_ms; s->pos_ms = d.pos_ms; s->seek_max_ms = d.dur_ms;
        if (!s->title[0]) {
            strlcpy(s->title, d.title, sizeof(s->title)); strlcpy(s->artist, d.artist, sizeof(s->artist));
            strlcpy(s->album, d.album, sizeof(s->album)); strlcpy(s->art, d.art, sizeof(s->art));
        }
        break;
    }
    case SRC_AIRPLAY: {
        ap_status_t a; ap_get(&a);
        s->caps = pp | ZC_CAP(ZC_TR_STOP) | ZC_CAP(ZC_TR_NEXT) | ZC_CAP(ZC_TR_PREV);
        s->dur_ms = a.dur_ms;
        if (a.dur_ms) {
            int64_t p = (int64_t)a.pos_ms + (a.playing && a.pos_at_us ? (esp_timer_get_time() - a.pos_at_us) / 1000 : 0);
            s->pos_ms = (uint32_t)(p > a.dur_ms ? a.dur_ms : p);
        }
        if (!s->title[0]) {
            strlcpy(s->title, a.title, sizeof(s->title)); strlcpy(s->artist, a.artist, sizeof(s->artist));
            strlcpy(s->album, a.album, sizeof(s->album));
            if (a.art_seq) snprintf(s->art, sizeof(s->art), "/api/cover?s=%lu", (unsigned long)a.art_seq);
        }
        break;
    }
    default:
        s->caps = 0;
    }
}

static void transport(zc_transport_t cmd, int32_t arg)
{
    bt_status_t b; btlink_get(&b);
    bool playing;
    src_t c = ctl_src(&b, &playing);
    if (cmd == ZC_TR_PLAY_PAUSE) cmd = playing ? ZC_TR_PAUSE : ZC_TR_PLAY;
    ESP_LOGI(TAG, "button %d for source %d", cmd, c);
    switch (c) {
    case SRC_RADIO:
        if (cmd == ZC_TR_PLAY) zc_radio_play_preset(zc_radio_last_preset());
        else if (cmd == ZC_TR_PAUSE || cmd == ZC_TR_STOP) zc_radio_stop();
        else if (cmd == ZC_TR_NEXT) zc_radio_step(1);
        else if (cmd == ZC_TR_PREV) zc_radio_step(-1);
        break;
    case SRC_SPIN:
        spin_command(cmd, arg);
        break;
    case SRC_BT:
        if (cmd == ZC_TR_PLAY) btlink_cmd(ZL_CMD_PLAY);
        else if (cmd == ZC_TR_PAUSE || cmd == ZC_TR_STOP) btlink_cmd(ZL_CMD_PAUSE);
        else if (cmd == ZC_TR_NEXT) btlink_cmd(ZL_CMD_NEXT);
        else if (cmd == ZC_TR_PREV) btlink_cmd(ZL_CMD_PREV);
        break;
    case SRC_SLIM:
        if (cmd == ZC_TR_PAUSE || cmd == ZC_TR_STOP) slim_pause();
        break;
    case SRC_SPOTIFY:
        if (cmd == ZC_TR_PLAY) zs_command(1);
        else if (cmd == ZC_TR_PAUSE || cmd == ZC_TR_STOP) zs_command(2);
        else if (cmd == ZC_TR_NEXT) zs_command(3);
        else if (cmd == ZC_TR_PREV) zs_command(4);
        break;
    case SRC_DLNA:
        dlna_command(cmd, arg);
        break;
    case SRC_AIRPLAY:
        if (cmd == ZC_TR_PLAY) ap_command(1);
        else if (cmd == ZC_TR_PAUSE || cmd == ZC_TR_STOP) ap_command(2);
        else if (cmd == ZC_TR_NEXT) ap_command(3);
        else if (cmd == ZC_TR_PREV) ap_command(4);
        break;
    default: break;
    }
    zc_notify();
}

/* Pause / play from the box's own keys. The decision is made here, so that the light answers at once; the command goes out
   from its own task: AirPlay talks to the phone over the network, too much for the key task's small stack. */
static TaskHandle_t s_pp_task;
static void pp_task(void *arg)
{
    uint32_t cmd;
    for (;;) if (xTaskNotifyWait(0, 0, &cmd, portMAX_DELAY) == pdTRUE) transport((zc_transport_t)cmd, 0);
}
int net_play_pause(void)
{
    bt_status_t b; btlink_get(&b);
    bool playing;
    if (ctl_src(&b, &playing) == SRC_NONE) return -1;
    if (!s_pp_task && xTaskCreatePinnedToCoreWithCaps(pp_task, "playpause", 5120, NULL, 5, &s_pp_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) { s_pp_task = NULL; return -1; }
    xTaskNotify(s_pp_task, playing ? ZC_TR_PAUSE : ZC_TR_PLAY, eSetValueWithOverwrite);
    return !playing;
}

bool net_source_active(void)
{
    if (diag_playing() || voice_needs_amp() || s_radio_on || s_ap_playing || s_sp_playing || dlna_playing() || spin_playing() || slim_playing()) return true;
    bt_status_t b; btlink_get(&b);
    return b.streaming;
}

static void get_state(zc_state_t *s)
{
    power_reading_t p; power_read(&p);
    sensors_t se; sensors_get(&se);
    bt_status_t b; btlink_get(&b);
    s->volume = audio_get_volume();
    s->muted = audio_get_mute();
    s->room_on = amp_requested();
    bool spin = !s_radio_on && spin_playing();
    s->source = s_radio_on ? "radio" : ap_sounding() ? "AirPlay" : sp_sounding() ? "Spotify" : dlna_playing() ? "DLNA" : (spin || slim_playing()) ? "Music Assistant" : b.streaming ? "bluetooth" : "idle";
    if (spin) spin_now_playing(s->title, sizeof(s->title), s->artist, sizeof(s->artist), s->album, sizeof(s->album), s->art, sizeof(s->art));
    else if (!s_radio_on && b.streaming) { strlcpy(s->title, b.title, sizeof(s->title)); strlcpy(s->artist, b.artist, sizeof(s->artist)); }
    s->has_power = true;
    s->supply_v = p.pvdd_v; s->current_a = p.current_a; s->amp_temp_c = p.amp_temp_c;
    s->amp_state = amp_state_name(amp_state());
    s->has_sensors = se.lux_ok || se.sht_ok || se.radar_ok;
    s->lux = se.lux; s->temp_c = se.temp_c; s->rh = se.rh; s->presence = se.presence;
    s->bt_connected = b.state == ZL_ST_CONNECTED || b.state == ZL_ST_STREAMING || (b.state == ZL_ST_PAIRING && b.peer[0]);
    s->bt_pairing = b.state == ZL_ST_PAIRING;
    strlcpy(s->bt_peer, b.peer, sizeof(s->bt_peer));
    strlcpy(s->bt_chip_fw, b.alive ? b.version : "not answering", sizeof(s->bt_chip_fw));
    strlcpy(s->bt_stored_fw, btlink_embedded_version(), sizeof(s->bt_stored_fw));
    s->bt_bytes_rx = b.bytes_rx; s->bt_frames_bad = b.frames_bad;
    s->bt_underruns = b.underruns; s->bt_overruns = b.overruns; s->bt_ppm = b.ppm; s->bt_fill_pct = b.fill_pct;
    s->bt_in_db = audio_bt_in_peak_dbfs();
    audio_bt_raw(s->bt_raw);
    s->mic_on = mic_is_on();
    fill_playback(s, &b);
    spin_skips(&s->skips, &s->skips_ms);
}

static void save_volume(void *arg)
{
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) return;
    zc_settings_get(c);
    if (c->volume != audio_get_volume()) { c->volume = audio_get_volume(); zc_settings_set(c); }
    free(c);
}

void net_volume_changed(void)
{
    esp_timer_stop(s_save_vol);
    esp_timer_start_once(s_save_vol, 5LL * 1000000);    /* flash is written once the knob stops */
    zc_notify();
}

static esp_timer_handle_t s_mic_timer;
static void save_mic_cb(void *arg)
{
    nvs_handle_t h;
    if (nvs_open("zamp", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, "mic", mic_is_on()) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}
void net_save_mic(void) { esp_timer_stop(s_mic_timer); esp_timer_start_once(s_mic_timer, 1000000); }
bool net_mic_saved(void)
{
    nvs_handle_t h; uint8_t v = 0;
    if (nvs_open("zamp", NVS_READONLY, &h) != ESP_OK) return false;
    nvs_get_u8(h, "mic", &v);
    nvs_close(h);
    return v;
}

static esp_timer_handle_t s_eq_timer;
static volatile int s_eq_dir;
static void eq_step_cb(void *arg) { zc_eq_step(s_eq_dir); }
/* light style chosen with the keys: shown at once, written to flash when the clicking stops */
static esp_timer_handle_t s_style_timer;
static volatile uint8_t s_style_new;
static void style_cb(void *arg)
{
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) return;
    zc_settings_get(c);
    if (c->light_style != s_style_new) { c->light_style = s_style_new; zc_settings_set(c); zc_notify(); }
    free(c);
}
void net_save_light_style(uint8_t st) { s_style_new = st; esp_timer_stop(s_style_timer); esp_timer_start_once(s_style_timer, 1500000); }
void net_eq_step(int dir) { s_eq_dir = dir; esp_timer_stop(s_eq_timer); esp_timer_start_once(s_eq_timer, 1000); }   /* writes flash: not on the key task's small stack */

static void set_volume(int v)
{
    audio_set_mute(false);
    audio_set_volume(v);
    btlink_set_volume((uint8_t)((audio_get_volume() * 127 + 50) / 100));
    net_volume_changed();
}
static void set_mute(bool m) { audio_set_mute(m); zc_notify(); }
void net_set_volume(int pct)
{
    audio_set_volume(pct);
    btlink_set_volume((uint8_t)((audio_get_volume() * 127 + 50) / 100));
    net_volume_changed();
}
void net_set_mute(bool m) { set_mute(m); }

/* DLNA: an app or the box page started a song (the most recently started source wins), or it ended */
void net_dlna_playing(bool on)
{
    spin_own_source(SPIN_OWN_DLNA, on);
    if (on) {
        zc_radio_stop();
        slim_pause();
        ap_yield(true);
        zs_yield(true);
        bt_status_t b; btlink_get(&b);
        if (b.streaming) btlink_cmd(ZL_CMD_PAUSE);
    }
    zc_notify();
}
static void set_room_on(bool on)
{
    amp_request(on);
    if (!on) { btlink_cmd(ZL_CMD_PAUSE); zc_radio_stop(); }
    zc_notify();
}
static void bt_pair(void) { btlink_pair(120); }

static void do_restart(void *arg) { esp_restart(); }

static void apply_settings(const zc_settings_t *c)
{
    char name[48];
    snprintf(name, sizeof(name), "Zumungo %s", c->room);
    btlink_set_name(name);
    audio_set_max_volume(c->max_volume);
    audio_set_balance(c->balance);
    ui_set_brightness(c->led_max);
    ui_set_light_style(c->light_style);
    ui_set_eq(c->eq);
    audio_set_eq(c->eq);
    if (s_rate_at_boot && c->audio_rate != s_rate_at_boot) {
        ESP_LOGW(TAG, "audio format changed to %lu Hz: restarting", (unsigned long)c->audio_rate);
        esp_timer_start_once(s_restart, 2LL * 1000000);
    }
}

static void radio_start(zc_codec_t codec, uint32_t kbps)
{
    s_radio_on = true;
    slim_pause();                                      /* the most recently started source wins */
    spin_own_source(SPIN_OWN_RADIO, true);
    ap_yield(true); zs_yield(true); dlna_yield(true);
    bt_status_t b; btlink_get(&b);
    if (b.streaming) btlink_cmd(ZL_CMD_PAUSE);
    radioplay_start(codec);
    zc_notify();
}
static void radio_audio(const uint8_t *d, size_t n) { radioplay_feed(d, n); }
static void radio_stop(void) { radioplay_stop(); s_radio_on = false; spin_own_source(SPIN_OWN_RADIO, false); zc_notify(); }

static float get_level(void) { return audio_src_peak_dbfs(); }
static void get_levels(float lv[4]) { audio_src_levels(lv); }

static const zc_platform_t s_pf = {
    .get_state = get_state, .set_volume = set_volume, .set_mute = set_mute, .set_room_on = set_room_on,
    .apply_settings = apply_settings, .bt_pair = bt_pair,
    .radio_start = radio_start, .radio_audio = radio_audio, .radio_stop = radio_stop,
    .get_level = get_level,
    .get_levels = get_levels,
    .companion_fw_stored = btlink_package_stored,
    .test_tone = audio_tone,
    .transport = transport,
    .get_cover = get_cover,
};

uint32_t net_audio_rate(void) { return s_rate_at_boot ? s_rate_at_boot : 48000; }

void net_start(void)
{
    esp_timer_create_args_t a = { .callback = save_volume, .name = "savevol" };
    esp_timer_create(&a, &s_save_vol);
    esp_timer_create_args_t q = { .callback = eq_step_cb, .name = "eqstep" };
    esp_timer_create(&q, &s_eq_timer);
    esp_timer_create_args_t ls = { .callback = style_cb, .name = "lstyle" };
    esp_timer_create(&ls, &s_style_timer);
    esp_timer_create_args_t m = { .callback = save_mic_cb, .name = "savemic" };
    esp_timer_create(&m, &s_mic_timer);
    esp_timer_create_args_t r = { .callback = do_restart, .name = "restart" };
    esp_timer_create(&r, &s_restart);
    zc_start(&s_pf, "Streamer-Amp Rev C");
    zc_settings_t *c = malloc(sizeof(*c));
    if (c) {
        zc_settings_get(c);
        s_rate_at_boot = c->audio_rate;
        audio_set_volume(c->volume);                    /* volume survives a power cut */
        free(c);
    }
}
