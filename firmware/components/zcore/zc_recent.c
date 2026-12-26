/*
 * Recent plays: the last 20 things the box played, newest first, kept in flash so they survive a
 * restart. Something counts once it has played for 15 seconds (skipped tracks are left out). A radio
 * station is one entry, with the last song under it; playing it again moves it back to the top.
 * Flash is written only when the list really changes, and at most every few minutes for song updates.
 */
#include <string.h>
#include <time.h>
#include "zcore.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "zc_recent";
#define STABLE_US   (15LL * 1000000)

static zc_recent_t *s_list;            /* ZC_RECENT entries, PSRAM */
static size_t s_n;
static SemaphoreHandle_t s_lock;
static bool s_dirty;

static uint32_t now_unix(void)
{
    time_t t = time(NULL);
    return t > 1700000000 ? (uint32_t)t : 0;
}

static void load(void)
{
    nvs_handle_t h;
    if (nvs_open("recent", NVS_READONLY, &h) != ESP_OK) return;
    size_t sz = sizeof(zc_recent_t) * ZC_RECENT;
    if (nvs_get_blob(h, "list", s_list, &sz) == ESP_OK && sz % sizeof(zc_recent_t) == 0) s_n = sz / sizeof(zc_recent_t);
    nvs_close(h);
}

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("recent", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, "list", s_list, sizeof(zc_recent_t) * s_n) == ESP_OK) nvs_commit(h);
    nvs_close(h);
    s_dirty = false;
}

void zc_recent_flush(bool now)
{
    if (!s_dirty || !s_lock || (!now && !zc_quiet())) return;
    xSemaphoreTake(s_lock, portMAX_DELAY); save(); xSemaphoreGive(s_lock);
}

static bool same(const zc_recent_t *a, const zc_recent_t *b)
{
    if (strcmp(a->source, b->source)) return false;
    if (!strcmp(a->source, "radio")) return a->preset >= 0 ? a->preset == b->preset : !strcmp(a->title, b->title);
    return !strcmp(a->title, b->title) && !strcmp(a->sub, b->sub);
}

/* puts e at the top; an older copy of the same thing is removed */
static void commit(const zc_recent_t *e)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t i;
    for (i = 0; i < s_n; i++) if (same(&s_list[i], e)) break;
    if (i == s_n) { if (s_n < ZC_RECENT) s_n++; i = s_n - 1; }
    memmove(&s_list[1], &s_list[0], sizeof(zc_recent_t) * i);
    s_list[0] = *e;
    s_dirty = true;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "played: %s \"%s\"", e->source, e->title);
}

size_t zc_recent_get(zc_recent_t *out, size_t max)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_n < max ? s_n : max;
    memcpy(out, s_list, sizeof(zc_recent_t) * n);
    xSemaphoreGive(s_lock);
    return n;
}

static void recent_task(void *arg)
{
    zc_state_t *st = heap_caps_malloc(sizeof(*st), MALLOC_CAP_SPIRAM);
    zc_radio_status_t *rs = heap_caps_malloc(sizeof(*rs), MALLOC_CAP_SPIRAM);
    zc_recent_t *cur = heap_caps_calloc(1, sizeof(*cur), MALLOC_CAP_SPIRAM);
    zc_recent_t *cand = heap_caps_calloc(1, sizeof(*cand), MALLOC_CAP_SPIRAM);
    if (!st || !rs || !cur || !cand) { vTaskDelete(NULL); return; }
    int64_t since = 0;
    bool done = false;
    for (;;) {
        for (int i = 0; i < 20; i++) { vTaskDelay(pdMS_TO_TICKS(100)); zc_flush(false); zc_recent_flush(false); }     /* catches the gap between two songs */
        const zc_platform_t *pf = zc_platform();
        memset(st, 0, sizeof(*st));
        st->source = "idle"; st->ctl_source = "";
        if (pf && pf->get_state) pf->get_state(st);
        zc_radio_status(rs);
        memset(cur, 0, sizeof(*cur));
        cur->preset = -1;
        if (rs->playing) {
            strlcpy(cur->source, "radio", sizeof(cur->source));
            cur->preset = (int8_t)rs->preset;
            strlcpy(cur->title, rs->station[0] ? rs->station : "Internet radio", sizeof(cur->title));
            strlcpy(cur->sub, rs->title, sizeof(cur->sub));
            strlcpy(cur->art, rs->art, sizeof(cur->art));
        } else if (st->playing && st->ctl_source && st->ctl_source[0] && st->title[0]) {
            strlcpy(cur->source, st->ctl_source, sizeof(cur->source));
            strlcpy(cur->title, st->title, sizeof(cur->title));
            strlcpy(cur->sub, st->artist, sizeof(cur->sub));
            if (st->art[0] != '/') strlcpy(cur->art, st->art, sizeof(cur->art));   /* "/api/cover" is only the current one */
        }
        int64_t now = esp_timer_get_time();
        if (!cur->source[0]) {
            cand->source[0] = 0; done = false;
            continue;
        }
        if (!same(cur, cand)) { *cand = *cur; since = now; done = false; continue; }
        if (!done && now - since >= STABLE_US) {
            cur->t = now_unix();
            commit(cur);
            done = true;
            continue;
        }
        /* radio: the song under the station changes; keep the top entry current */
        if (done && !strcmp(cur->source, "radio")) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_n && same(&s_list[0], cur) && (strcmp(s_list[0].sub, cur->sub) || strcmp(s_list[0].art, cur->art))) {
                strlcpy(s_list[0].sub, cur->sub, sizeof(s_list[0].sub));
                strlcpy(s_list[0].art, cur->art, sizeof(s_list[0].art));
                s_dirty = true;
            }
            xSemaphoreGive(s_lock);
        }
    }
}

void zc_recent_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_list = heap_caps_calloc(ZC_RECENT, sizeof(zc_recent_t), MALLOC_CAP_SPIRAM);
    if (!s_list) return;
    load();
    ESP_LOGI(TAG, "%u recent plays kept", (unsigned)s_n);
    /* internal stack: it writes flash */
    xTaskCreate(recent_task, "zc_recent", 4096, NULL, 2, NULL);
}
