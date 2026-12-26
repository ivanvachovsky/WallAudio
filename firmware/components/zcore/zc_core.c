/* zcore: settings storage and start-up */
#include <string.h>
#include <stddef.h>
#include <stdio.h>
#include "zcore.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_ota_ops.h"
#include "esp_heap_caps.h"
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "zcore";
#define SETTINGS_KEY  "cfg"
#define SETTINGS_VER  2

const char *const zc_eq_names[ZC_EQ_CUSTOM + 1] = { "Flat", "Warm", "Clear", "Vocal", "Dynamic", "FSLV", "Custom" };
const uint16_t zc_eq_freqs[ZC_EQ_BANDS] = { 31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000 };
const int8_t zc_eq_presets[ZC_EQ_CUSTOM][ZC_EQ_BANDS] = {
    {  0,  0,  0,  0,  0,  0,  0,  0,  0,  0 },   /* Flat */
    {  3,  3,  2,  1,  0,  0, -1, -1, -2, -2 },   /* Warm */
    { -1, -1,  0,  0,  0,  1,  2,  3,  3,  2 },   /* Clear */
    { -2, -2, -1,  1,  3,  3,  2,  1,  0, -1 },   /* Vocal */
    {  4,  3,  1,  0, -1, -1,  0,  1,  3,  4 },   /* Dynamic */
    {  4,  6,  6,  4,  1,  0,  0,  1,  3,  4 },   /* FSLV: fuller sound at low volume */
};

static EXT_RAM_BSS_ATTR zc_settings_t s_cfg;
static int8_t s_eq_custom[ZC_EQ_BANDS];
#define EQ_CUSTOM_KEY "eqcustom"
static SemaphoreHandle_t s_lock;
static const zc_platform_t *s_pf;

/* ---------- recent log lines, readable from the settings page (/api/log) for remote diagnosis ---------- */
#define LOG_RING 131072                          /* about 12 hours: routine "all is well" lines are not written */
#define LOG_MAGIC 0x5A4C4F48u
/* The ring sits in PSRAM that a restart does not clear, so after a crash the page can still show
   the last lines before it (/api/log?prev=1). */
typedef struct { uint32_t magic; volatile size_t head; char buf[LOG_RING]; } log_ring_t;
static EXT_RAM_NOINIT_ATTR log_ring_t s_ring;
static char *s_log;
#define s_log_head (s_ring.head)                 /* total bytes ever written */
static char *s_prev_log;
static size_t s_prev_len;
static const char *s_reset;
static portMUX_TYPE s_log_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_prev_vprintf;

static int log_hook(const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    char line[256];
    int n = vsnprintf(line, sizeof(line), fmt, ap2);
    va_end(ap2);
    if (s_log && n > 0) {
        if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;
        portENTER_CRITICAL(&s_log_mux);
        for (int i = 0; i < n; i++) s_log[(s_log_head + i) % LOG_RING] = line[i];
        s_log_head += n;
        portEXIT_CRITICAL(&s_log_mux);
    }
    return s_prev_vprintf ? s_prev_vprintf(fmt, ap) : vprintf(fmt, ap);
}

/* for the crash handler: no locks, no formatting */
void zc_log_raw(const char *s)
{
    if (!s_log || !s) return;
    for (; *s; s++) { s_log[s_log_head % LOG_RING] = *s; s_log_head++; }
}

size_t zc_log_prev_copy(char *out, size_t cap)
{
    size_t n = s_prev_len < cap ? s_prev_len : cap;
    if (s_prev_log && n) memcpy(out, s_prev_log + (s_prev_len - n), n);
    return n;
}

const char *zc_reset_reason(void) { return s_reset ? s_reset : "unknown"; }

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_SW: return "restart";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "power dip (brownout)";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_EXT: return "reset pin";
    case ESP_RST_USB: return "USB";
    default: return "other";
    }
}

/* Piece by piece: *at is a position in everything ever written (0 = the oldest line still kept). The lock stops the
   interrupts, so a piece is small (1 kB). */
size_t zc_log_read(size_t *at, char *out, size_t cap)
{
    if (!s_log || !cap) return 0;
    if (cap > 1024) cap = 1024;
    portENTER_CRITICAL(&s_log_mux);
    const size_t head = s_log_head, oldest = head < LOG_RING ? 0 : head - LOG_RING;
    if (*at < oldest) *at = oldest;
    size_t n = *at < head ? head - *at : 0;
    if (n > cap) n = cap;
    for (size_t i = 0; i < n; i++) out[i] = s_log[(*at + i) % LOG_RING];
    portEXIT_CRITICAL(&s_log_mux);
    *at += n;
    return n;
}
size_t zc_log_size(void) { return s_log ? s_log_head : 0; }
static const char *s_product;

typedef struct { uint32_t ver; zc_settings_t s; } stored_t;

/* "Streamer 3F89": unnamed boxes stay distinct; same 4 characters as the setup hotspot */
static void default_room(char *out, size_t n)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(out, n, "Streamer %02X%02X", mac[4], mac[5]);
}

static void defaults(zc_settings_t *c)
{
    memset(c, 0, sizeof(*c));
    default_room(c->room, sizeof(c->room));
    c->eq_preset = 0;
    c->volume = 30;
    c->max_volume = 100;
    c->light_style = ZC_LIGHT_NORMAL;
    c->led_max = 60;
    c->presence_clear_s = 30;
    c->audio_rate = 48000;
    /* radio presets start empty: stations are found and saved from the settings page */
}

static void sanitize(zc_settings_t *c)
{
    c->room[sizeof(c->room) - 1] = 0;
    c->wifi_ssid[sizeof(c->wifi_ssid) - 1] = 0;
    c->wifi_pass[sizeof(c->wifi_pass) - 1] = 0;
    if (c->eq_preset > ZC_EQ_CUSTOM) c->eq_preset = 0;
    if (c->eq_preset < ZC_EQ_CUSTOM) memcpy(c->eq, zc_eq_presets[c->eq_preset], ZC_EQ_BANDS);
    for (int i = 0; i < ZC_EQ_BANDS; i++) { if (c->eq[i] > 12) c->eq[i] = 12; if (c->eq[i] < -12) c->eq[i] = -12; }
    if (c->max_volume < 10 || c->max_volume > 100) c->max_volume = 100;
    if (c->volume > c->max_volume) c->volume = c->max_volume;
    if (c->light_style > ZC_LIGHT_EQ) c->light_style = ZC_LIGHT_NORMAL;
    if (c->led_max > 100) c->led_max = 100;
    if (c->presence_clear_s < 5 || c->presence_clear_s > 3600) c->presence_clear_s = 30;
    if (c->audio_rate != 96000) c->audio_rate = 48000;
    if (c->balance > 100) c->balance = 100;
    if (c->balance < -100) c->balance = -100;
    for (int i = 0; i < ZC_PRESETS; i++) {
        c->radio[i].name[sizeof(c->radio[i].name) - 1] = 0;
        c->radio[i].url[sizeof(c->radio[i].url) - 1] = 0;
    }
    c->mqtt_uri[sizeof(c->mqtt_uri) - 1] = 0;
    c->mqtt_user[sizeof(c->mqtt_user) - 1] = 0;
    c->mqtt_pass[sizeof(c->mqtt_pass) - 1] = 0;
    if (!c->room[0] || !strcmp(c->room, "Streamer")) default_room(c->room, sizeof(c->room));
}

static void load(void)
{
    nvs_handle_t h;
    static EXT_RAM_BSS_ATTR stored_t st;
    size_t sz = sizeof(st);
    defaults(&s_cfg);
    if (nvs_open("zcore", NVS_READONLY, &h) == ESP_OK) {
        /* An older version is a shorter blob with the same fields in front: keep them, default the rest. */
        sz = sizeof(st);
        if (nvs_get_blob(h, SETTINGS_KEY, &st, &sz) == ESP_OK && sz >= sizeof(uint32_t) + offsetof(zc_settings_t, balance) &&
            sz <= sizeof(st) && st.ver >= 1 && st.ver <= SETTINGS_VER) {
            zc_settings_t d = s_cfg;                       /* defaults */
            s_cfg = st.s;
            if (st.ver < 2) s_cfg.balance = d.balance;     /* fields new in version 2 */
            ESP_LOGI(TAG, "settings loaded (version %lu), room \"%s\"", (unsigned long)st.ver, s_cfg.room);
        } else {
            ESP_LOGW(TAG, "no saved settings: defaults");
        }
        size_t cs = sizeof(s_eq_custom);
        if (nvs_get_blob(h, EQ_CUSTOM_KEY, s_eq_custom, &cs) != ESP_OK || cs != sizeof(s_eq_custom)) {
            memset(s_eq_custom, 0, sizeof(s_eq_custom));
            if (s_cfg.eq_preset == ZC_EQ_CUSTOM) memcpy(s_eq_custom, s_cfg.eq, sizeof(s_eq_custom));
        }
        nvs_close(h);
    }
    sanitize(&s_cfg);
}

static esp_err_t save(const zc_settings_t *c)
{
    nvs_handle_t h;
    static EXT_RAM_BSS_ATTR stored_t st;
    st.ver = SETTINGS_VER; st.s = *c;
    esp_err_t e = nvs_open("zcore", NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_set_blob(h, SETTINGS_KEY, &st, sizeof(st));
    if (e == ESP_OK && c->eq_preset == ZC_EQ_CUSTOM) e = nvs_set_blob(h, EQ_CUSTOM_KEY, s_eq_custom, sizeof(s_eq_custom));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

static volatile int64_t s_loud_at = -5000001;         /* when music was last heard */
bool zc_quiet(void)
{
    if (!s_pf || !s_pf->get_level) return true;
    if (s_pf->get_level() > -65.0f) { s_loud_at = esp_timer_get_time(); return false; }
    return esp_timer_get_time() - s_loud_at > 5000000;
}

/* Changes made with the music playing (volume, sound, lights) work at once and are written down later. */
static volatile bool s_unsaved;
static int64_t s_unsaved_since;
void zc_flush(bool now)
{
    if (!s_unsaved) return;
    if (!now && !zc_quiet() && esp_timer_get_time() - s_unsaved_since < 15LL * 60 * 1000000) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_unsaved = false;
    esp_err_t e = save(&s_cfg);
    xSemaphoreGive(s_lock);
    if (e != ESP_OK) ESP_LOGE(TAG, "saving settings failed: %s", esp_err_to_name(e));
}
static void at_restart(void) { zc_flush(true); zc_recent_flush(true); }

/* only things that may wait: volume, sound, lights */
static bool may_wait(const zc_settings_t *a, const zc_settings_t *b)
{
    static EXT_RAM_BSS_ATTR zc_settings_t t;              /* with s_lock */
    t = *a;
    t.eq_preset = b->eq_preset; memcpy(t.eq, b->eq, sizeof(t.eq)); t.volume = b->volume; t.max_volume = b->max_volume;
    t.light_style = b->light_style; t.led_max = b->led_max; t.balance = b->balance;
    return !memcmp(&t, b, sizeof(t));
}

void zc_eq_custom_get(int8_t out[ZC_EQ_BANDS])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(out, s_eq_custom, ZC_EQ_BANDS);
    xSemaphoreGive(s_lock);
}
uint8_t zc_eq_preset(void) { return s_cfg.eq_preset; }

void zc_eq_step(int dir)
{
    static const int8_t none[ZC_EQ_BANDS];
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) return;
    zc_settings_get(c);
    const int n = memcmp(s_eq_custom, none, sizeof(none)) ? ZC_EQ_CUSTOM + 1 : ZC_EQ_CUSTOM;
    int p = c->eq_preset + (dir > 0 ? 1 : -1);
    c->eq_preset = p < 0 ? n - 1 : p >= n ? 0 : p;
    ESP_LOGI(TAG, "sound: %s", zc_eq_names[c->eq_preset]);
    zc_settings_set(c);
    free(c);
}

void zc_settings_get(zc_settings_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_lock);
}

esp_err_t zc_settings_set(const zc_settings_t *in)
{
    static EXT_RAM_BSS_ATTR zc_settings_t old;          /* static: settings are ~1.4 kB, keep them off task stacks */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    old = s_cfg;
    s_cfg = *in;
    if (s_cfg.eq_preset == ZC_EQ_CUSTOM && old.eq_preset != ZC_EQ_CUSTOM && !memcmp(in->eq, old.eq, sizeof(old.eq)))
        memcpy(s_cfg.eq, s_eq_custom, sizeof(s_eq_custom));      /* back to Custom: its own curve, not the last preset's */
    sanitize(&s_cfg);
    if (s_cfg.eq_preset == ZC_EQ_CUSTOM) memcpy(s_eq_custom, s_cfg.eq, sizeof(s_eq_custom));
    esp_err_t e = ESP_OK;
    if (may_wait(&old, &s_cfg) && !zc_quiet()) { if (!s_unsaved) { s_unsaved_since = esp_timer_get_time(); s_unsaved = true; } }
    else { s_unsaved = false; e = save(&s_cfg); }
    zc_settings_t now = s_cfg;
    xSemaphoreGive(s_lock);
    if (e != ESP_OK) ESP_LOGE(TAG, "saving settings failed: %s", esp_err_to_name(e));
    if (s_pf && s_pf->apply_settings) s_pf->apply_settings(&now);
    if (strcmp(old.room, now.room)) zc_wifi_apply_name();
    if (strcmp(old.mqtt_uri, now.mqtt_uri) || strcmp(old.mqtt_user, now.mqtt_user) ||
        strcmp(old.mqtt_pass, now.mqtt_pass) || strcmp(old.room, now.room)) zc_mqtt_restart();
    else if (memcmp(old.radio, now.radio, sizeof(old.radio))) zc_mqtt_reannounce();   /* radio list in Home Assistant */
    zc_notify();
    return e;
}

void zc_full_name(char *out, size_t n)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(out, n, "Zumungo %s", s_cfg.room);
    xSemaphoreGive(s_lock);
}

void zc_device_id(char *out, size_t n)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, n, "zumungo_%02x%02x%02x", mac[3], mac[4], mac[5]);
}

const zc_platform_t *zc_platform(void) { return s_pf; }
const char *zc_product(void) { return s_product; }

/* A new firmware is trusted once it has run 60 s; a crash before that rolls back to the old one. */
/* New firmware is kept only once it has proved itself on the network: on Wi-Fi with an address for
   a full minute. If that does not happen within 5 minutes, restart: the bootloader then goes back to
   the previous firmware, which did work here. (A box with no saved network confirms after a minute.) */
static void mark_valid_task(void *arg)
{
    esp_ota_img_states_t st;
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (esp_ota_get_state_partition(run, &st) != ESP_OK || st != ESP_OTA_IMG_PENDING_VERIFY) { vTaskDelete(NULL); return; }
    int64_t t0 = esp_timer_get_time(), online_since = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        int64_t now = esp_timer_get_time();
        bool online = zc_wifi_state() == ZC_WIFI_CONNECTED || (zc_wifi_ap_on() && now - t0 > 60000000);
        if (!online) online_since = 0;
        else if (!online_since) online_since = now;
        if (online_since && now - online_since >= 60000000) {
            esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGI(TAG, "new firmware confirmed: it works on the network");
            break;
        }
        if (now - t0 > 300LL * 1000000) {
            ESP_LOGE(TAG, "new firmware never got onto the network: going back to the previous one");
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_restart();
        }
    }
    vTaskDelete(NULL);
}

esp_err_t zc_start(const zc_platform_t *platform, const char *product)
{
    s_pf = platform;
    s_product = product;
    s_reset = reset_name(esp_reset_reason());
    if (s_ring.magic == LOG_MAGIC && s_ring.head && esp_reset_reason() != ESP_RST_POWERON) {
        size_t n = s_ring.head < LOG_RING ? s_ring.head : LOG_RING;
        if (n > 8192) n = 8192;                     /* the last lines before the restart */
        s_prev_log = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_prev_log) {
            size_t start = s_ring.head - n;
            for (size_t i = 0; i < n; i++) s_prev_log[i] = s_ring.buf[(start + i) % LOG_RING];
            s_prev_len = n;
        }
    }
    s_ring.magic = LOG_MAGIC;
    s_ring.head = 0;
    s_log = s_ring.buf;
    s_prev_vprintf = esp_log_set_vprintf(log_hook);
    ESP_LOGW(TAG, "started after %s", s_reset);
    esp_log_level_set("httpd_uri", ESP_LOG_ERROR);       /* something at home asks for a page we do not have, twice a minute */
    esp_log_level_set("httpd_txrx", ESP_LOG_ERROR);
    s_lock = xSemaphoreCreateMutex();
    esp_register_shutdown_handler(at_restart);
    load();
    if (s_pf && s_pf->apply_settings) s_pf->apply_settings(&s_cfg);
    zc_wifi_start();
    zc_web_start();
    zc_radio_init();
    zc_recent_init();
    zc_mqtt_start();
    xTaskCreate(mark_valid_task, "zc_valid", 2560, NULL, 1, NULL);
    return ESP_OK;
}
