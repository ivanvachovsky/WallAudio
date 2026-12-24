/*
 * "Hey ..." : listens for a wake word on the box itself. No sound leaves the box before it is heard.
 * The model is not part of the firmware: it is loaded once per box from the page into the "model" partition
 *   "ZWW1", length of the description, length of the model, CRC-32 of both (each padded to 16 bytes)
 *   description (microWakeWord JSON), model (.tflite)
 *   GET /api/wakeword   state;  POST {"on":true,"limit":0 or 40..99,"chime":true} (0 = the model's own);  POST /api/wakeword/model   the file above
 */
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "zamp.h"
#include "zcore.h"
#include "ww_core.h"
#include "cJSON.h"
#include "nvs.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"

static const char *TAG = "wake";
typedef struct { char magic[4]; uint32_t json_len, model_len, crc; } hdr_t;
#define PAD(n) (((n) + 15) & ~15u)
#define ARENA_MAX 200000

static const esp_partition_t *s_part;
static const uint8_t *s_map;
static esp_partition_mmap_handle_t s_mh;
static ww_t *s_w;
static uint8_t *s_arena;
static char s_phrase[48], s_err[64] = "no wake word loaded";
static float s_cut = 0.9f;
static uint8_t s_on = 1, s_limit = 0, s_chime = 1;       /* s_limit: percent, 0 = as the model says */
static uint8_t s_hist[8], s_hist_n;                      /* last calls and near misses, percent, newest first */
static SemaphoreHandle_t s_lock;                      /* s_w and the partition */
static volatile float s_score;                        /* best result of the last seconds, for the page */
static volatile uint32_t s_count, s_us, s_late;
static volatile float s_level = -120;                 /* loudness of what the detector gets, dB, last second's peak */

void *ww_ext_malloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
void *ww_ext_calloc(size_t a, size_t b) { return heap_caps_calloc(a, b, MALLOC_CAP_SPIRAM); }

static float cutoff(void) { return s_limit ? s_limit / 100.0f : s_cut; }
static void remember(float p)
{
    memmove(s_hist + 1, s_hist, sizeof(s_hist) - 1);
    s_hist[0] = (uint8_t)(p * 100 + 0.5f);
    if (s_hist_n < sizeof(s_hist)) s_hist_n++;
}

static void unload(void)
{
    if (s_w) { ww_close(s_w); s_w = NULL; }
    if (s_arena) { free(s_arena); s_arena = NULL; }
}

static const char *load_(void)                        /* with s_lock */
{
    unload();
    if (!s_part) return "no space for a model on this box";
    if (!s_map && esp_partition_mmap(s_part, 0, s_part->size, ESP_PARTITION_MMAP_DATA, (const void **)&s_map, &s_mh) != ESP_OK) { s_map = NULL; return "cannot read the model"; }
    hdr_t h; memcpy(&h, s_map, sizeof(h));
    if (memcmp(h.magic, "ZWW1", 4)) return "no wake word loaded";
    if (h.json_len > 8192 || h.model_len > s_part->size || sizeof(h) + PAD(h.json_len) + PAD(h.model_len) > s_part->size) return "damaged model";
    const uint8_t *j = s_map + sizeof(h), *m = j + PAD(h.json_len);
    if (esp_rom_crc32_le(0, j, PAD(h.json_len) + PAD(h.model_len)) != h.crc) return "damaged model";
    cJSON *c = cJSON_ParseWithLength((const char *)j, h.json_len);
    const cJSON *mi = cJSON_GetObjectItem(c, "micro"), *ph = cJSON_GetObjectItem(c, "wake_word");
    const cJSON *cu = cJSON_GetObjectItem(mi, "probability_cutoff"), *wi = cJSON_GetObjectItem(mi, "sliding_window_size"), *ar = cJSON_GetObjectItem(mi, "tensor_arena_size");
    const char *e = NULL;
    if (!cJSON_IsString(ph) || !cJSON_IsNumber(cu) || cu->valuedouble <= 0 || cu->valuedouble > 1 || !cJSON_IsNumber(wi)) e = "bad description file";
    if (!e) {
        strlcpy(s_phrase, ph->valuestring, sizeof(s_phrase));
        s_cut = cu->valuedouble;
        size_t an = cJSON_IsNumber(ar) && ar->valueint > 0 ? ar->valueint + 8192 : 60000;      /* our tensor library needs a little more */
        if (an > ARENA_MAX) an = ARENA_MAX;
        for (int k = 0; k < 3 && !s_w; k++, an *= 2) {
            free(s_arena);
            s_arena = heap_caps_aligned_alloc(16, an, MALLOC_CAP_SPIRAM);
            if (!s_arena) { e = "not enough memory"; break; }
            s_w = ww_open(m, h.model_len, wi->valueint, s_arena, an, &e);
        }
        if (s_w) e = NULL;
    }
    cJSON_Delete(c);
    if (e) unload(); else ESP_LOGI(TAG, "listening for \"%s\" (cutoff %.2f, %u bytes of work memory)", s_phrase, s_cut, (unsigned)ww_arena_used(s_w));
    return e;
}
static void load(void)
{
    const char *e = load_();
    strlcpy(s_err, e ? e : "", sizeof(s_err));
    if (e) ESP_LOGW(TAG, "%s", e);
}

static void wake_task(void *arg)
{
    int16_t b[160];
    bool was = false;
    int64_t quiet_until = 0, best_at = 0, near_at = 0, lv_at = 0;
    float near = 0; int pk = 0;
    for (;;) {
        const bool go = s_on && mic_is_on() && s_w && !diag_busy();
        mic_wake_feed(go);
        if (!go) { was = false; s_score = 0; vTaskDelay(pdMS_TO_TICKS(200)); continue; }
        if (!mic_wake_read(b)) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
        for (int i = 0; i < 160; i++) { int a = abs(b[i]); if (a > pk) pk = a; }
        if (esp_timer_get_time() - lv_at > 1000000) { lv_at = esp_timer_get_time(); s_level = pk ? 20 * log10f(pk / 32768.0f) : -120; pk = 0; }
        if (voice_active()) { was = false; near = 0; continue; }                /* the conversation has the microphones */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        float p = -1;
        if (s_w) {
            if (!was) { ww_reset(s_w); was = true; }
            int64_t t = esp_timer_get_time();
            p = ww_feed(s_w, b);
            if (p >= 0) { uint32_t us = esp_timer_get_time() - t; s_us = s_us ? (s_us * 31 + us) / 32 : us; }
        }
        xSemaphoreGive(s_lock);
        if (p < 0) continue;
        const int64_t now = esp_timer_get_time();
        if (p >= s_score || now - best_at > 10000000) { s_score = p; best_at = now; }
        /* near misses go to the log: the only way to see later why a call was not heard */
        if (p > 0.08f && p > near) { near = p; near_at = now; }
        if (near > 0 && now - near_at > 1000000) { if (near > 0.25f) remember(near); ESP_LOGI(TAG, "almost: %.2f of %.2f, sound peak %.0f dB", near, cutoff(), s_level); near = 0; }
        if (p > cutoff() && now > quiet_until) {
            near = 0;
            remember(p);
            quiet_until = now + 2000000;
            s_count++;
            ESP_LOGI(TAG, "\"%s\" heard (%.2f)", s_phrase, p);
            mic_mark();                                               /* what follows belongs to the sentence */
            voice_wake(s_phrase, s_chime);
            was = false;
        }
    }
}

/* ---------- page ---------- */
static esp_err_t reply(httpd_req_t *r, const char *err)
{
    httpd_resp_set_type(r, "application/json");
    if (err) httpd_resp_set_status(r, "409 Conflict");
    char o[128]; snprintf(o, sizeof(o), err ? "{\"ok\":false,\"error\":\"%s\"}" : "{\"ok\":true}", err);
    return httpd_resp_sendstr(r, o);
}
static esp_err_t h_get(httpd_req_t *r)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "loaded", s_w != NULL);
    cJSON_AddStringToObject(j, "phrase", s_w ? s_phrase : "");
    cJSON_AddStringToObject(j, "error", s_err);
    cJSON_AddBoolToObject(j, "on", s_on); cJSON_AddNumberToObject(j, "limit", s_limit); cJSON_AddNumberToObject(j, "model_limit", (int)(s_cut * 100 + 0.5f));
    cJSON *hi = cJSON_AddArrayToObject(j, "last"); for (int i = 0; i < s_hist_n; i++) cJSON_AddItemToArray(hi, cJSON_CreateNumber(s_hist[i]));
    cJSON_AddBoolToObject(j, "chime", s_chime);
    cJSON_AddBoolToObject(j, "mic_on", mic_is_on());
    cJSON_AddNumberToObject(j, "cutoff", (int)(cutoff() * 1000) / 1000.0); cJSON_AddNumberToObject(j, "score", (int)(s_score * 1000) / 1000.0);
    cJSON_AddNumberToObject(j, "count", s_count); cJSON_AddNumberToObject(j, "step_us", s_us); cJSON_AddNumberToObject(j, "lost", mic_wake_lost()); cJSON_AddNumberToObject(j, "level_db", (int)s_level);
    char *s = cJSON_PrintUnformatted(j); cJSON_Delete(j);
    if (!s) return httpd_resp_send_500(r);
    httpd_resp_set_type(r, "application/json"); httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(r, s); free(s); return e;
}
static esp_err_t h_post(httpd_req_t *r)
{
    char b[128] = "";
    int n = r->content_len < sizeof(b) ? httpd_req_recv(r, b, sizeof(b) - 1) : -1;
    cJSON *j = n > 0 ? cJSON_Parse(b) : NULL, *v;
    if (!j) return reply(r, "bad request");
    if (cJSON_IsBool(v = cJSON_GetObjectItem(j, "on"))) s_on = cJSON_IsTrue(v);
    if (cJSON_IsNumber(v = cJSON_GetObjectItem(j, "limit")) && (!v->valueint || (v->valueint >= 40 && v->valueint <= 99))) s_limit = v->valueint;
    if (cJSON_IsBool(v = cJSON_GetObjectItem(j, "chime"))) { s_chime = cJSON_IsTrue(v); if (s_chime) voice_chime_test(); }     /* let them hear it */
    if (cJSON_IsTrue(cJSON_GetObjectItem(j, "play_chime"))) { voice_chime_test(); cJSON_Delete(j); return reply(r, NULL); }
    if (cJSON_IsTrue(cJSON_GetObjectItem(j, "rewrite")) && s_map) {   /* self-test: write the same model again and load it, as an upload does */
        hdr_t h; memcpy(&h, s_map, sizeof(h));
        const size_t n = sizeof(h) + PAD(h.json_len) + PAD(h.model_len);
        uint8_t *c = !memcmp(h.magic, "ZWW1", 4) && n < 600000 ? heap_caps_malloc(n, MALLOC_CAP_SPIRAM) : NULL, *b = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL);
        if (c && b) {
            memcpy(c, s_map, n);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            unload();
            esp_partition_erase_range(s_part, 0, (n + 4095) & ~4095u);
            for (size_t o = 0; o < n; o += 4096) { size_t k = n - o < 4096 ? n - o : 4096; memcpy(b, c + o, k); esp_partition_write(s_part, o, b, k); }
            load();
            xSemaphoreGive(s_lock);
        }
        free(c); free(b);
        cJSON_Delete(j);
        return reply(r, s_w ? NULL : s_err);
    }
    cJSON_Delete(j);
    nvs_handle_t h;
    if (nvs_open("zamp", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "wwon", s_on); nvs_set_u8(h, "wwlimit", s_limit); nvs_set_u8(h, "wwchime", s_chime); nvs_commit(h); nvs_close(h); }
    return reply(r, NULL);
}
static esp_err_t h_model(httpd_req_t *r)
{
    const size_t n = r->content_len;
    if (!s_part || n < 1000 || n > s_part->size || (n & 15)) return reply(r, "This is not a wake-word file.");
    uint8_t *b = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!b) return reply(r, "not enough memory");
    const char *err = NULL;
    hdr_t h = { 0 };
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t at = 0, have = 0;
    bool opened = false;
    while (at < n && !err) {
        size_t want = n - at - have; if (want > 4096 - have) want = 4096 - have;
        int k = httpd_req_recv(r, (char *)b + have, want);
        if (k == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (k <= 0) { err = "The transfer stopped."; break; }
        have += k;
        if (have < 4096 && at + have < n) continue;
        if (!at) {
            memcpy(&h, b, sizeof(h));
            if (memcmp(h.magic, "ZWW1", 4) || sizeof(h) + PAD(h.json_len) + PAD(h.model_len) != n) { err = "This is not a wake-word file."; break; }
            unload(); opened = true;
            if (esp_partition_erase_range(s_part, 0, (n + 4095) & ~4095u) != ESP_OK) { err = "Cannot write."; break; }
            memset(b, 0xFF, sizeof(h));                               /* the header goes in last: a broken transfer leaves no model */
        }
        if (esp_partition_write(s_part, at, b, have) != ESP_OK) err = "Cannot write.";
        at += have; have = 0;
    }
    if (!err && esp_partition_write(s_part, 0, &h, sizeof(h)) != ESP_OK) err = "Cannot write.";
    if (opened) { load(); s_hist_n = 0; }
    xSemaphoreGive(s_lock);
    free(b);
    if (!err && !s_w) err = s_err;
    return reply(r, err);
}
/* POST /api/wakeword/test          body: 16 kHz 16-bit mono sound, up to 8 s
 * POST /api/wakeword/test?rec=GAIN  the last recording of the microphone test, times GAIN
 * runs it through the detector on this chip and returns the best match */
static esp_err_t h_test(httpd_req_t *r)
{
    enum { MAX = 8 * 16000, LEAD = 24000 };
    char q[32] = "", g[12] = "";
    int16_t *m = heap_caps_calloc(LEAD + MAX, 2, MALLOC_CAP_SPIRAM);
    if (!m) return reply(r, "not enough memory");
    size_t n = 0;
    if (httpd_req_get_url_query_str(r, q, sizeof(q)) == ESP_OK && httpd_query_key_value(q, "rec", g, sizeof(g)) == ESP_OK) {
        n = diag_mic_copy(m + LEAD, MAX, atof(g));
    } else {
        size_t want = r->content_len < MAX * 2 ? r->content_len : MAX * 2, at = 0;
        while (at < want) { int k = httpd_req_recv(r, (char *)(m + LEAD) + at, want - at); if (k == HTTPD_SOCK_ERR_TIMEOUT) continue; if (k <= 0) break; at += k; }
        n = at / 2;
    }
    if (n < 1600) { free(m); return reply(r, "no sound to test"); }
    float best = 0; size_t where = 0; char curve[260]; int c = 0; float seg = 0; curve[0] = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_w) {
        ww_reset(s_w);
        for (size_t i = 0; i + 160 <= LEAD + n; i += 160) {
            float p = ww_feed(s_w, m + i);
            if (p > best) { best = p; where = i; }
            if (p > seg) seg = p;
            if ((i / 160) % 30 == 29) vTaskDelay(1);                 /* the idle task must run: the watchdog restarts the box otherwise */
            if (i >= LEAD && (i / 160) % 20 == 19) { if (c < 250) c += snprintf(curve + c, sizeof(curve) - c, "%s%d", c ? "," : "", (int)(seg * 100)); seg = 0; }
        }
        ww_reset(s_w);
    }
    xSemaphoreGive(s_lock);
    int pk = 0; for (size_t i = 0; i < n; i++) { int a = abs(m[LEAD + i]); if (a > pk) pk = a; }
    free(m);
    char o[400];
    snprintf(o, sizeof(o), "{\"ok\":true,\"best\":%.3f,\"at_s\":%.2f,\"peak_db\":%.0f,\"per_200ms\":[%s]}", best, ((int)where - LEAD) / 16000.0, pk ? 20 * log10f(pk / 32768.0f) : -120.0f, curve);
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_sendstr(r, o);
}
static void reg_task(void *arg)
{
    while (zc_web_add("/api/wakeword", HTTP_GET, h_get) == ESP_ERR_INVALID_STATE) vTaskDelay(pdMS_TO_TICKS(500));
    zc_web_add("/api/wakeword", HTTP_POST, h_post);
    zc_web_add("/api/wakeword/model", HTTP_POST, h_model);
    zc_web_add("/api/wakeword/test", HTTP_POST, h_test);
    vTaskDelete(NULL);
}

esp_err_t wake_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    nvs_handle_t h;
    if (nvs_open("zamp", NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "wwon", &s_on); nvs_get_u8(h, "wwlimit", &s_limit); nvs_get_u8(h, "wwchime", &s_chime); nvs_close(h); }
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "model");
    load();
    xTaskCreate(reg_task, "wakereg", 2560, NULL, 3, NULL);
    return xTaskCreatePinnedToCoreWithCaps(wake_task, "wake", 8192, NULL, 3, NULL, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
