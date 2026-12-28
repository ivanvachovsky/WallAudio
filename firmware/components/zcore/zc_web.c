/*
 * The settings web page and its JSON API (port 80).
 *   GET  /                 the page (also answers phones' captive-portal checks while in setup)
 *   GET  /api/state        what the box is doing
 *   GET  /api/settings     saved settings (passwords are never sent back, only whether one is set)
 *   POST /api/settings     change any settings (JSON, partial)
 *   POST /api/control      {"volume":40} {"mute":true} {"room_on":false} {"bt_pair":true}
 *   POST /api/radio        {"preset":2} | {"url":"http://..."} | {"stop":true}
 *   GET  /api/scan         nearby Wi-Fi networks
 *   POST /api/wifi         {"ssid":"..","pass":".."}: saves and restarts onto that network
 *   POST /api/update       raw firmware .bin: written to the spare slot, then restart
 *   POST /api/reboot
 */
#include <time.h>
#include <string.h>
#include <stdlib.h>
#include "zcore.h"
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "web";
extern const char index_gz_start[] asm("_binary_index_html_gz_start");
extern const char index_gz_end[]   asm("_binary_index_html_gz_end");

static esp_err_t send_json(httpd_req_t *r, cJSON *j)
{
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!s) return httpd_resp_send_500(r);
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(r, s);
    free(s);
    return e;
}

static esp_err_t send_ok(httpd_req_t *r) { httpd_resp_set_type(r, "application/json"); return httpd_resp_sendstr(r, "{\"ok\":true}"); }

static esp_err_t send_err(httpd_req_t *r, const char *status, const char *msg)
{
    httpd_resp_set_status(r, status);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "error", msg);
    return send_json(r, j);
}

static cJSON *read_json(httpd_req_t *r)
{
    if (r->content_len <= 0 || r->content_len > 8192) return NULL;
    char *b = malloc(r->content_len + 1);
    if (!b) return NULL;
    int got = 0;
    while (got < r->content_len) {
        int n = httpd_req_recv(r, b + got, r->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) { free(b); return NULL; }
        got += n;
    }
    b[got] = 0;
    cJSON *j = cJSON_Parse(b);
    free(b);
    return j;
}

static void delayed_restart(void *arg) { esp_restart(); }
static void restart_soon(void)
{
    static esp_timer_handle_t t;
    esp_timer_create_args_t a = { .callback = delayed_restart, .name = "restart" };
    if (!t) esp_timer_create(&a, &t);
    esp_timer_start_once(t, 1500 * 1000);
}

/* ---------- page ---------- */
static esp_err_t h_index(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
    return httpd_resp_send(r, index_gz_start, index_gz_end - index_gz_start);
}

/* Anything unknown goes to the page: this is what makes phones pop the setup page up. */
static esp_err_t h_404(httpd_req_t *r, httpd_err_code_t err)
{
    if (!zc_wifi_ap_on()) return httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "Not found");
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", "http://192.168.4.1/");
    return httpd_resp_send(r, NULL, 0);
}

/* ---------- cover picture sent by the source itself (AirPlay) ---------- */
static esp_err_t h_cover(httpd_req_t *r)
{
    const zc_platform_t *pf = zc_platform();
    if (!pf || !pf->get_cover) return httpd_resp_send_404(r);
    const size_t cap = 512 * 1024;
    uint8_t *b = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!b) return httpd_resp_send_500(r);
    char ct[24] = "image/jpeg";
    size_t n = pf->get_cover(b, cap, ct, sizeof(ct));
    esp_err_t e;
    if (!n) e = httpd_resp_send_404(r);
    else {
        httpd_resp_set_type(r, ct);
        httpd_resp_set_hdr(r, "Cache-Control", "max-age=3600");   /* the address changes with each cover */
        e = httpd_resp_send(r, (const char *)b, n);
    }
    free(b);
    return e;
}

/* ---------- recent plays ---------- */
static esp_err_t h_recent(httpd_req_t *r)
{
    zc_recent_t *l = heap_caps_malloc(sizeof(zc_recent_t) * ZC_RECENT, MALLOC_CAP_SPIRAM);
    if (!l) return httpd_resp_send_500(r);
    size_t n = zc_recent_get(l, ZC_RECENT);
    time_t now = time(NULL);
    cJSON *a = cJSON_CreateArray();
    for (size_t i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "source", l[i].source);
        cJSON_AddStringToObject(e, "title", l[i].title);
        cJSON_AddStringToObject(e, "sub", l[i].sub);
        cJSON_AddStringToObject(e, "art", l[i].art);
        cJSON_AddNumberToObject(e, "preset", l[i].preset);
        /* seconds ago, -1 if the time is not known */
        cJSON_AddNumberToObject(e, "ago_s", l[i].t && now > 1700000000 ? (double)(now - l[i].t) : -1);
        cJSON_AddItemToArray(a, e);
    }
    free(l);
    return send_json(r, a);
}

/* ---------- state ---------- */
static esp_err_t h_state(httpd_req_t *r)
{
    zc_state_t st = {0};
    st.source = "idle"; st.amp_state = "";
    const zc_platform_t *pf = zc_platform();
    if (pf && pf->get_state) pf->get_state(&st);
    zc_radio_status_t *rs = malloc(sizeof(*rs));
    if (!rs) return httpd_resp_send_500(r);
    zc_radio_status(rs);
    char name[48], ip[16], id[24];
    zc_full_name(name, sizeof(name));
    zc_wifi_ip(ip, sizeof(ip));
    zc_device_id(id, sizeof(id));

    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j, "eq_preset", zc_eq_preset());
    cJSON_AddStringToObject(j, "name", name);
    cJSON_AddStringToObject(j, "id", id);
    cJSON_AddStringToObject(j, "product", zc_product());
    cJSON_AddStringToObject(j, "firmware", esp_app_get_description()->version);
    cJSON_AddNumberToObject(j, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON *mem = cJSON_AddObjectToObject(j, "mem");                 /* free memory, kB: internal RAM and PSRAM */
    cJSON_AddNumberToObject(mem, "int_free", heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    cJSON_AddNumberToObject(mem, "int_largest", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024);
    cJSON_AddNumberToObject(mem, "int_min", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024);
    cJSON_AddNumberToObject(mem, "ps_free", heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    cJSON_AddNumberToObject(mem, "ps_largest", heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024);
    cJSON_AddNumberToObject(j, "heap_free", esp_get_free_heap_size());
    cJSON_AddNumberToObject(j, "heap_internal", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(j, "heap_internal_block", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(j, "heap_psram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddStringToObject(j, "reset", zc_reset_reason());
    cJSON *w = cJSON_AddObjectToObject(j, "wifi");
    static const char *ws[] = { "setup", "connecting", "connected" };
    cJSON_AddStringToObject(w, "state", ws[zc_wifi_state()]);
    cJSON_AddStringToObject(w, "ip", ip);
    cJSON_AddNumberToObject(w, "rssi", zc_wifi_rssi());
    wifi_ap_record_t ap;
    if (zc_wifi_state() == ZC_WIFI_CONNECTED && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddStringToObject(w, "ssid", (char *)ap.ssid);
        char b[18]; snprintf(b, sizeof(b), "%02x:%02x:%02x:%02x:%02x:%02x", ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5]);
        cJSON_AddStringToObject(w, "ap", b);
        cJSON_AddNumberToObject(w, "channel", ap.primary);
    }
    cJSON_AddNumberToObject(j, "volume", st.volume);
    cJSON_AddBoolToObject(j, "muted", st.muted);
    cJSON_AddBoolToObject(j, "room_on", st.room_on);
    cJSON_AddStringToObject(j, "source", st.source ? st.source : "idle");
    /* now playing, the same three lines for every source */
    cJSON_AddStringToObject(j, "song", rs->playing ? rs->song : st.title);
    cJSON_AddStringToObject(j, "artist", rs->playing ? rs->artist : st.artist);
    cJSON_AddStringToObject(j, "station", rs->playing ? rs->station : "");
    cJSON_AddStringToObject(j, "album", rs->playing ? rs->album : st.album);
    cJSON_AddStringToObject(j, "art", rs->playing ? rs->art : st.art);
    {   /* playback: which source the buttons act on, what they can do, where the track is */
        cJSON *p = cJSON_AddObjectToObject(j, "playback");
        cJSON_AddStringToObject(p, "source", st.ctl_source ? st.ctl_source : "");
        cJSON_AddBoolToObject(p, "playing", st.playing);
        static const char *tn[] = { "play_pause", "play", "pause", "stop", "next", "previous", "shuffle", "repeat", "seek" };
        cJSON *c = cJSON_AddArrayToObject(p, "can");
        for (int i = 0; i < (int)(sizeof(tn) / sizeof(tn[0])); i++)
            if (st.caps & ZC_CAP(i)) cJSON_AddItemToArray(c, cJSON_CreateString(tn[i]));
        cJSON_AddBoolToObject(p, "shuffle", st.shuffle);
        static const char *rn[] = { "off", "one", "all" };
        cJSON_AddStringToObject(p, "repeat", rn[st.repeat < 3 ? st.repeat : 0]);
        cJSON_AddNumberToObject(p, "skips", st.skips);
        cJSON_AddNumberToObject(p, "skips_ms", st.skips_ms);
        cJSON_AddNumberToObject(p, "pos_ms", st.pos_ms);
        cJSON_AddNumberToObject(p, "dur_ms", st.dur_ms);
        cJSON_AddNumberToObject(p, "seek_max_ms", st.seek_max_ms);
    }
    if (st.has_power) {
        cJSON *p = cJSON_AddObjectToObject(j, "power");
        cJSON_AddNumberToObject(p, "supply_v", st.supply_v);
        cJSON_AddNumberToObject(p, "current_a", st.current_a);
        cJSON_AddNumberToObject(p, "amp_temp_c", st.amp_temp_c);
        cJSON_AddStringToObject(p, "amp", st.amp_state ? st.amp_state : "");
    }
    if (st.has_sensors) {
        cJSON *s = cJSON_AddObjectToObject(j, "sensors");
        cJSON_AddNumberToObject(s, "lux", st.lux);
        cJSON_AddNumberToObject(s, "temp_c", st.temp_c);
        cJSON_AddNumberToObject(s, "rh", st.rh);
        cJSON_AddBoolToObject(s, "presence", st.presence);
    }
    cJSON *b = cJSON_AddObjectToObject(j, "bluetooth");
    cJSON_AddBoolToObject(b, "connected", st.bt_connected);
    cJSON_AddBoolToObject(b, "pairing", st.bt_pairing);
    cJSON_AddStringToObject(b, "phone", st.bt_peer);
    cJSON_AddStringToObject(b, "chip_fw", st.bt_chip_fw);
    cJSON_AddStringToObject(b, "stored_fw", st.bt_stored_fw);
    cJSON_AddNumberToObject(b, "bytes_rx", st.bt_bytes_rx);
    cJSON_AddNumberToObject(b, "frames_bad", st.bt_frames_bad);
    cJSON_AddNumberToObject(b, "underruns", st.bt_underruns);
    cJSON_AddNumberToObject(b, "overruns", st.bt_overruns);
    cJSON_AddNumberToObject(b, "ppm", st.bt_ppm);
    cJSON_AddNumberToObject(b, "fill_pct", st.bt_fill_pct);
    cJSON_AddNumberToObject(b, "in_peak_db", st.bt_in_db);
    { char hx[8 * 9 + 1]; for (int i = 0; i < 8; i++) snprintf(hx + 9 * i, 10, "%08lx ", (unsigned long)st.bt_raw[i]);
      cJSON_AddStringToObject(b, "raw", hx); }
    cJSON_AddBoolToObject(j, "mic_on", st.mic_on);
    cJSON *ra = cJSON_AddObjectToObject(j, "radio");
    cJSON_AddBoolToObject(ra, "playing", rs->playing);
    cJSON_AddNumberToObject(ra, "preset", rs->preset);
    cJSON_AddStringToObject(ra, "station", rs->station);
    cJSON_AddStringToObject(ra, "title", rs->title);
    cJSON_AddStringToObject(ra, "song", rs->song);
    cJSON_AddStringToObject(ra, "artist", rs->artist);
    cJSON_AddStringToObject(ra, "codec", rs->codec == ZC_CODEC_MP3 ? "MP3" : rs->codec == ZC_CODEC_AAC ? "AAC" : "");
    cJSON_AddNumberToObject(ra, "kbps", rs->kbps_nominal);
    cJSON_AddNumberToObject(ra, "kbps_measured", (int)(rs->kbps_measured + 0.5f));
    cJSON_AddNumberToObject(ra, "reconnects", rs->reconnects);
    cJSON_AddStringToObject(ra, "error", rs->error);
    free(rs);
    return send_json(r, j);
}

/* ---------- settings ---------- */
static esp_err_t h_settings_get(httpd_req_t *r)
{
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) return httpd_resp_send_500(r);
    zc_settings_get(c);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "room", c->room);
    cJSON_AddStringToObject(j, "wifi_ssid", c->wifi_ssid);
    cJSON_AddNumberToObject(j, "eq_preset", c->eq_preset);
    cJSON *eq = cJSON_AddArrayToObject(j, "eq");
    for (int i = 0; i < ZC_EQ_BANDS; i++) cJSON_AddItemToArray(eq, cJSON_CreateNumber(c->eq[i]));
    int8_t cu[ZC_EQ_BANDS]; zc_eq_custom_get(cu);
    cJSON *ec = cJSON_AddArrayToObject(j, "eq_custom");
    for (int i = 0; i < ZC_EQ_BANDS; i++) cJSON_AddItemToArray(ec, cJSON_CreateNumber(cu[i]));
    cJSON *names = cJSON_AddArrayToObject(j, "eq_names");
    for (int i = 0; i <= ZC_EQ_CUSTOM; i++) cJSON_AddItemToArray(names, cJSON_CreateString(zc_eq_names[i]));
    cJSON *pre = cJSON_AddArrayToObject(j, "eq_presets");
    for (int p = 0; p < ZC_EQ_CUSTOM; p++) {
        cJSON *row = cJSON_CreateArray();
        for (int i = 0; i < ZC_EQ_BANDS; i++) cJSON_AddItemToArray(row, cJSON_CreateNumber(zc_eq_presets[p][i]));
        cJSON_AddItemToArray(pre, row);
    }
    cJSON *fr = cJSON_AddArrayToObject(j, "eq_freqs");
    for (int i = 0; i < ZC_EQ_BANDS; i++) cJSON_AddItemToArray(fr, cJSON_CreateNumber(zc_eq_freqs[i]));
    cJSON_AddNumberToObject(j, "max_volume", c->max_volume);
    cJSON_AddNumberToObject(j, "balance", c->balance);
    cJSON_AddNumberToObject(j, "light_style", c->light_style);
    cJSON_AddNumberToObject(j, "led_max", c->led_max);
    cJSON_AddBoolToObject(j, "presence_flash", c->presence_flash);
    cJSON_AddNumberToObject(j, "presence_clear_s", c->presence_clear_s);
    cJSON_AddNumberToObject(j, "audio_rate", c->audio_rate);
    cJSON *ra = cJSON_AddArrayToObject(j, "radio");
    for (int i = 0; i < ZC_PRESETS; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", c->radio[i].name);
        cJSON_AddStringToObject(o, "url", c->radio[i].url);
        cJSON_AddItemToArray(ra, o);
    }
    cJSON_AddStringToObject(j, "mqtt_uri", c->mqtt_uri);
    cJSON_AddStringToObject(j, "mqtt_user", c->mqtt_user);
    cJSON_AddBoolToObject(j, "mqtt_pass_set", c->mqtt_pass[0] != 0);
    free(c);
    return send_json(r, j);
}

static void take_str(cJSON *j, const char *k, char *dst, size_t n)
{
    cJSON *v = cJSON_GetObjectItem(j, k);
    if (cJSON_IsString(v)) strlcpy(dst, v->valuestring, n);
}
static void take_num(cJSON *j, const char *k, double lo, double hi, void *dst, int size)
{
    cJSON *v = cJSON_GetObjectItem(j, k);
    if (!cJSON_IsNumber(v)) return;
    double d = v->valuedouble < lo ? lo : v->valuedouble > hi ? hi : v->valuedouble;
    if (size == 1) *(uint8_t *)dst = (uint8_t)d;
    else if (size == 2) *(uint16_t *)dst = (uint16_t)d;
    else *(uint32_t *)dst = (uint32_t)d;
}

static esp_err_t h_settings_post(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_err(r, "400 Bad Request", "bad JSON");
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) { cJSON_Delete(j); return httpd_resp_send_500(r); }
    zc_settings_get(c);
    take_str(j, "room", c->room, sizeof(c->room));
    take_num(j, "eq_preset", 0, ZC_EQ_CUSTOM, &c->eq_preset, 1);
    cJSON *eq = cJSON_GetObjectItem(j, "eq");
    if (cJSON_IsArray(eq) && cJSON_GetArraySize(eq) == ZC_EQ_BANDS) {
        for (int i = 0; i < ZC_EQ_BANDS; i++) {
            double v = cJSON_GetArrayItem(eq, i)->valuedouble;
            c->eq[i] = (int8_t)(v > 12 ? 12 : v < -12 ? -12 : v);
        }
        if (!cJSON_GetObjectItem(j, "eq_preset")) c->eq_preset = ZC_EQ_CUSTOM;
    }
    take_num(j, "max_volume", 10, 100, &c->max_volume, 1);
    { cJSON *b = cJSON_GetObjectItem(j, "balance");
      if (cJSON_IsNumber(b)) c->balance = (int8_t)(b->valuedouble < -100 ? -100 : b->valuedouble > 100 ? 100 : b->valuedouble); }
    take_num(j, "light_style", 0, ZC_LIGHT_EQ, &c->light_style, 1);
    take_num(j, "led_max", 0, 100, &c->led_max, 1);
    take_num(j, "presence_clear_s", 5, 3600, &c->presence_clear_s, 2);
    cJSON *pf = cJSON_GetObjectItem(j, "presence_flash");
    if (cJSON_IsBool(pf)) c->presence_flash = cJSON_IsTrue(pf);
    cJSON *ar = cJSON_GetObjectItem(j, "audio_rate");
    if (cJSON_IsNumber(ar)) c->audio_rate = ar->valueint == 96000 ? 96000 : 48000;
    cJSON *ra = cJSON_GetObjectItem(j, "radio");
    if (cJSON_IsArray(ra)) {
        for (int i = 0; i < ZC_PRESETS && i < cJSON_GetArraySize(ra); i++) {
            cJSON *o = cJSON_GetArrayItem(ra, i);
            take_str(o, "name", c->radio[i].name, sizeof(c->radio[i].name));
            take_str(o, "url", c->radio[i].url, sizeof(c->radio[i].url));
        }
    }
    take_str(j, "mqtt_uri", c->mqtt_uri, sizeof(c->mqtt_uri));
    take_str(j, "mqtt_user", c->mqtt_user, sizeof(c->mqtt_user));
    take_str(j, "mqtt_pass", c->mqtt_pass, sizeof(c->mqtt_pass));   /* only sent when changed */
    cJSON_Delete(j);
    esp_err_t e = zc_settings_set(c);
    free(c);
    return e == ESP_OK ? send_ok(r) : send_err(r, "500 Internal Server Error", "could not save");
}

/* ---------- control ---------- */
static esp_err_t h_control(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_err(r, "400 Bad Request", "bad JSON");
    const zc_platform_t *pf = zc_platform();
    cJSON *v;
    if (cJSON_IsNumber(v = cJSON_GetObjectItem(j, "volume")) && pf->set_volume) pf->set_volume(v->valueint);
    if (cJSON_IsBool(v = cJSON_GetObjectItem(j, "mute")) && pf->set_mute) pf->set_mute(cJSON_IsTrue(v));
    if (cJSON_IsBool(v = cJSON_GetObjectItem(j, "room_on")) && pf->set_room_on) pf->set_room_on(cJSON_IsTrue(v));
    if (cJSON_IsTrue(cJSON_GetObjectItem(j, "bt_pair")) && pf->bt_pair) pf->bt_pair();
    if (cJSON_IsString(v = cJSON_GetObjectItem(j, "transport")) && pf->transport) {
        /* {"transport":"next"}  {"transport":"shuffle","value":1}  {"transport":"seek","value":30000} */
        static const char *tn[] = { "play_pause", "play", "pause", "stop", "next", "previous", "shuffle", "repeat", "seek" };
        cJSON *a = cJSON_GetObjectItem(j, "value");
        int32_t arg = cJSON_IsNumber(a) ? (int32_t)a->valuedouble : 0;
        for (int i = 0; i < (int)(sizeof(tn) / sizeof(tn[0])); i++)
            if (!strcmp(v->valuestring, tn[i])) { pf->transport((zc_transport_t)i, arg); break; }
    }
    if (cJSON_IsNumber(v = cJSON_GetObjectItem(j, "tone_hz")) && pf->test_tone) {   /* measurement */
        cJSON *d = cJSON_GetObjectItem(j, "tone_dbfs");
        pf->test_tone((float)v->valuedouble, cJSON_IsNumber(d) ? (float)d->valuedouble : -30.0f);
    }
    cJSON_Delete(j);
    zc_notify();
    return send_ok(r);
}

static esp_err_t h_radio(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_err(r, "400 Bad Request", "bad JSON");
    esp_err_t e = ESP_OK;
    cJSON *v;
    if (cJSON_IsTrue(cJSON_GetObjectItem(j, "stop"))) zc_radio_stop();
    else if (cJSON_IsNumber(v = cJSON_GetObjectItem(j, "preset"))) e = zc_radio_play_preset(v->valueint);
    else if (cJSON_IsString(v = cJSON_GetObjectItem(j, "url"))) e = zc_radio_play_url(v->valuestring);
    cJSON_Delete(j);
    return e == ESP_OK ? send_ok(r) : send_err(r, "400 Bad Request", "that preset is empty");
}

/* ---------- Wi-Fi ---------- */
static esp_err_t h_scan(httpd_req_t *r)
{
    wifi_scan_config_t sc = { .show_hidden = false };
    esp_err_t e = ESP_FAIL;
    for (int i = 0; i < 3 && e != ESP_OK; i++) {            /* a connect attempt may be busy: retry */
        e = esp_wifi_scan_start(&sc, true);
        if (e != ESP_OK) vTaskDelay(pdMS_TO_TICKS(700));
    }
    if (e != ESP_OK) return send_err(r, "503 Service Unavailable", "busy, try again");
    uint16_t n = 30;
    wifi_ap_record_t *aps = calloc(n, sizeof(*aps));
    if (!aps) return httpd_resp_send_500(r);
    esp_wifi_scan_get_ap_records(&n, aps);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        if (!aps[i].ssid[0]) continue;
        bool dup = false;                                     /* one line per network name (strongest first) */
        for (int k = 0; k < i; k++) if (!strcmp((char *)aps[k].ssid, (char *)aps[i].ssid)) { dup = true; break; }
        if (dup) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", (char *)aps[i].ssid);
        cJSON_AddNumberToObject(o, "rssi", aps[i].rssi);
        cJSON_AddBoolToObject(o, "secure", aps[i].authmode != WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(arr, o);
    }
    free(aps);
    return send_json(r, arr);
}

static esp_err_t h_wifi(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_err(r, "400 Bad Request", "bad JSON");
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) { cJSON_Delete(j); return httpd_resp_send_500(r); }
    zc_settings_get(c);
    take_str(j, "ssid", c->wifi_ssid, sizeof(c->wifi_ssid));
    take_str(j, "pass", c->wifi_pass, sizeof(c->wifi_pass));
    take_str(j, "room", c->room, sizeof(c->room));
    cJSON_Delete(j);
    bool ok = c->wifi_ssid[0] != 0;
    if (ok) zc_settings_set(c);
    free(c);
    if (!ok) return send_err(r, "400 Bad Request", "network name missing");
    ESP_LOGI(TAG, "new Wi-Fi saved: restarting to join it");
    send_ok(r);
    restart_soon();
    return ESP_OK;
}

/* ---------- firmware upload ---------- */
/* A companion-chip package ("ZBTF" header, see tools/make_bt_package.py) goes to the "btfw"
   partition; the platform checks it and installs it on that chip. */
static esp_err_t store_companion(httpd_req_t *r, char *buf, int n)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "btfw");
    if (!p) return send_err(r, "400 Bad Request", "this box has no place for it yet: install once from the web page");
    if (r->content_len > (int)p->size) return send_err(r, "400 Bad Request", "file too large");
    size_t erase = (r->content_len + 4095) & ~4095;
    ESP_LOGW(TAG, "receiving Bluetooth firmware, %d bytes", r->content_len);
    if (esp_partition_erase_range(p, 0, erase) != ESP_OK) return send_err(r, "500 Internal Server Error", "erase failed");
    size_t off = 0;
    int left = r->content_len;
    for (;;) {
        if (esp_partition_write(p, off, buf, n) != ESP_OK) return send_err(r, "500 Internal Server Error", "write failed");
        off += n; left -= n;
        if (left <= 0) break;
        do { n = httpd_req_recv(r, buf, left < 4096 ? left : 4096); } while (n == HTTPD_SOCK_ERR_TIMEOUT);
        if (n <= 0) return ESP_FAIL;
    }
    ESP_LOGW(TAG, "Bluetooth firmware stored");
    send_ok(r);
    const zc_platform_t *pf = zc_platform();
    if (pf && pf->companion_fw_stored) pf->companion_fw_stored();
    return ESP_OK;
}

static esp_err_t h_update(httpd_req_t *r)
{
    if (r->content_len <= 0) return send_err(r, "400 Bad Request", "empty file");
    char *buf = malloc(4096);
    if (!buf) return httpd_resp_send_500(r);
    int left = r->content_len;
    int n;
    do { n = httpd_req_recv(r, buf, left < 4096 ? left : 4096); } while (n == HTTPD_SOCK_ERR_TIMEOUT);
    if (n <= 0) { free(buf); return ESP_FAIL; }
    if (n >= 4 && !memcmp(buf, "ZBTF", 4)) {                 /* Bluetooth chip package */
        esp_err_t e = store_companion(r, buf, n);
        free(buf);
        return e;
    }
    if ((uint8_t)buf[0] != 0xE9) { free(buf); return send_err(r, "400 Bad Request", "not a firmware file"); }
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    if (!slot) { free(buf); return send_err(r, "500 Internal Server Error", "no update slot"); }
    if (r->content_len > (int)slot->size) { free(buf); return send_err(r, "400 Bad Request", "file too large for the slot"); }
    zc_radio_stop();
    esp_ota_handle_t h;
    if (esp_ota_begin(slot, r->content_len, &h) != ESP_OK) { free(buf); return send_err(r, "500 Internal Server Error", "could not start"); }
    ESP_LOGW(TAG, "receiving firmware, %d bytes", left);
    unsigned chunks = 0;
    for (;;) {
        if (esp_ota_write(h, buf, n) != ESP_OK) { free(buf); esp_ota_abort(h); return send_err(r, "500 Internal Server Error", "write failed"); }
        left -= n;
        if (left <= 0) break;
        if (++chunks % 16 == 0) vTaskDelay(1);                /* or the idle task starves and the watchdog restarts the box */
        do { n = httpd_req_recv(r, buf, left < 4096 ? left : 4096); } while (n == HTTPD_SOCK_ERR_TIMEOUT);
        if (n <= 0) { free(buf); esp_ota_abort(h); return ESP_FAIL; }
    }
    free(buf);
    esp_err_t e = esp_ota_end(h);                             /* checks the image and its chip type */
    if (e != ESP_OK) return send_err(r, "400 Bad Request", e == ESP_ERR_OTA_VALIDATE_FAILED ? "file is not valid for this box" : "check failed");
    if (esp_ota_set_boot_partition(slot) != ESP_OK) return send_err(r, "500 Internal Server Error", "could not switch slot");
    ESP_LOGW(TAG, "firmware written: restarting");
    send_ok(r);
    restart_soon();
    return ESP_OK;
}

static esp_err_t h_log(httpd_req_t *r)
{
    /* /api/log: the last 12 kB. ?all=1: everything kept. ?prev=1: the last lines before the previous restart. */
    char *b = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) return httpd_resp_send_500(r);
    char q[16] = "";
    httpd_req_get_url_query_str(r, q, sizeof(q));
    httpd_resp_set_type(r, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = ESP_OK;
    if (strstr(q, "prev=1")) e = httpd_resp_send(r, b, zc_log_prev_copy(b, 8192));
    else {
        const size_t end = zc_log_size();
        size_t at = strstr(q, "all=1") || end < 12288 ? 0 : end - 12288, n;
        while (e == ESP_OK && at < end && (n = zc_log_read(&at, b, 1024)) > 0) e = httpd_resp_send_chunk(r, b, n);
        if (e == ESP_OK) e = httpd_resp_send_chunk(r, NULL, 0);
    }
    free(b);
    return e;
}

/* CPU use per task since start, for diagnosing audio dropouts */
static esp_err_t h_tasks(httpd_req_t *r)
{
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    char *b = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!b) return httpd_resp_send_500(r);
    vTaskGetRunTimeStats(b);
    httpd_resp_set_type(r, "text/plain");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(r, b);
    free(b);
    return e;
#else
    return httpd_resp_sendstr(r, "run-time stats are off in this build");
#endif
}

/* small and fast: the page polls it several times a second for its level meter */
static esp_err_t h_level(httpd_req_t *r)
{
    const zc_platform_t *pf = zc_platform();
    float db = pf && pf->get_level ? pf->get_level() : 1.0f;
    zc_radio_status_t *rs = malloc(sizeof(*rs));
    bool radio = false; float kbps = 0;
    if (rs) { zc_radio_status(rs); radio = rs->playing; kbps = rs->kbps_measured; free(rs); }
    float lv[4] = { 1, 1, 1, 1 };
    if (pf && pf->get_levels) pf->get_levels(lv);
    char b[200];
    int n = snprintf(b, sizeof(b), "{\"db\":%.1f,\"known\":%s,\"radio\":%s,\"kbps\":%.0f",
             db > 0 ? 0.0f : db, db > 0 ? "false" : "true", radio ? "true" : "false", kbps);
    if (lv[0] <= 0 && n > 0 && n < (int)sizeof(b))
        n += snprintf(b + n, sizeof(b) - n, ",\"l\":%.1f,\"r\":%.1f,\"pl\":%.1f,\"pr\":%.1f",
                      lv[0], lv[1], lv[2], lv[3]);
    if (n > 0 && n < (int)sizeof(b) - 1) { b[n] = '}'; b[n + 1] = 0; }
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, b);
}

static esp_err_t h_reboot(httpd_req_t *r) { send_ok(r); restart_soon(); return ESP_OK; }

static httpd_handle_t s_srv;

/* lets a source add its own pages (Spotify's login handshake) to the box's web server on port 80 */
esp_err_t zc_web_add(const char *uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t *r))
{
    if (!s_srv) return ESP_ERR_INVALID_STATE;
    httpd_uri_t u = { .uri = uri, .method = method, .handler = handler, .user_ctx = NULL };
    return httpd_register_uri_handler(s_srv, &u);
}

void zc_web_start(void)
{
    httpd_handle_t srv = NULL;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 60;
    cfg.uri_match_fn = httpd_uri_match_wildcard;      /* /upnp/... for DLNA */
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;
    cfg.max_open_sockets = 7;
    cfg.recv_wait_timeout = 15;
    if (httpd_start(&srv, &cfg) != ESP_OK) { ESP_LOGE(TAG, "web server did not start"); return; }
    const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = h_index, .user_ctx = NULL },
        { .uri = "/api/state", .method = HTTP_GET, .handler = h_state, .user_ctx = NULL },
        { .uri = "/api/settings", .method = HTTP_GET, .handler = h_settings_get, .user_ctx = NULL },
        { .uri = "/api/settings", .method = HTTP_POST, .handler = h_settings_post, .user_ctx = NULL },
        { .uri = "/api/control", .method = HTTP_POST, .handler = h_control, .user_ctx = NULL },
        { .uri = "/api/recent", .method = HTTP_GET, .handler = h_recent, .user_ctx = NULL },
        { .uri = "/api/cover", .method = HTTP_GET, .handler = h_cover, .user_ctx = NULL },
        { .uri = "/api/radio", .method = HTTP_POST, .handler = h_radio, .user_ctx = NULL },
        { .uri = "/api/scan", .method = HTTP_GET, .handler = h_scan, .user_ctx = NULL },
        { .uri = "/api/wifi", .method = HTTP_POST, .handler = h_wifi, .user_ctx = NULL },
        { .uri = "/api/update", .method = HTTP_POST, .handler = h_update, .user_ctx = NULL },
        { .uri = "/api/reboot", .method = HTTP_POST, .handler = h_reboot, .user_ctx = NULL },
        { .uri = "/api/log", .method = HTTP_GET, .handler = h_log, .user_ctx = NULL },
        { .uri = "/api/level", .method = HTTP_GET, .handler = h_level, .user_ctx = NULL },
        { .uri = "/api/tasks", .method = HTTP_GET, .handler = h_tasks, .user_ctx = NULL },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) httpd_register_uri_handler(srv, &uris[i]);
    httpd_register_err_handler(srv, HTTPD_404_NOT_FOUND, h_404);
    s_srv = srv;
    ESP_LOGI(TAG, "settings page on port 80");
}
