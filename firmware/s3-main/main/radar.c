/* Presence sensor (HLK-LD2410B, UART 256000): who is here, and its adjustments on the box's page.
 *   GET  /api/radar            state, settings and the beep test;  ?watch=1 also asks for the strength per distance (for 5 s)
 *   POST /api/radar            {"move_gate":8,"still_gate":8,"empty_s":5}  {"sens":[{"g":3,"move":30,"still":40}]}
 *                              {"fine":true}  {"bt":false}  {"factory":true}  {"learn":true}  {"beep":true}
 * All settings live in the sensor. As long as nobody opens the page's adjustments the box only listens to it, as always.
 * Everything here runs in the sensor's own task; its data is in PSRAM and nothing is written to flash.
 */
#include <string.h>
#include <stdio.h>
#include "zamp.h"
#include "zcore.h"
#include "board.h"
#include "radar_core.h"
#include "cJSON.h"
#include "driver/uart.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "radar";
static EXT_RAM_BSS_ATTR rc_t s_r;                     /* used by the radar task only */
static EXT_RAM_BSS_ATTR char s_json[1200];            /* used by the web server's task only */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
/* what the others may see, copied under s_mux */
typedef struct {
    bool ok, presence, live, busy, learning;
    uint8_t target, move_e, still_e, lm[RC_GATES], ls[RC_GATES];
    uint16_t move_cm, still_cm, detect_cm;
    uint32_t frames, bad;
    const char *err, *note;
    rc_cfg_t cfg;
} view_t;
static EXT_RAM_BSS_ATTR view_t s_v;
static EXT_RAM_BSS_ATTR rc_want_t s_want;                              /* collected by the page, taken by the radar task */
static volatile int64_t s_watch_until, s_beep_until;  /* ms */
static volatile int8_t s_beep_last = -1;
#define BEEP_MS (30 * 60 * 1000)                      /* a forgotten test ends by itself */

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static int rd(uint8_t *b, int max, int ms) { return uart_read_bytes(RADAR_UART, b, max, pdMS_TO_TICKS(ms)); }
static void wr(const uint8_t *b, int n) { uart_write_bytes(RADAR_UART, b, n); }

static void publish(bool ok)
{
    portENTER_CRITICAL(&s_mux);
    s_v.ok = ok;
    if (s_r.got) s_v.presence = s_r.target != 0;
    s_v.target = s_r.target; s_v.move_cm = s_r.move_cm; s_v.still_cm = s_r.still_cm; s_v.detect_cm = s_r.detect_cm;
    s_v.move_e = s_r.move_e; s_v.still_e = s_r.still_e; s_v.frames = s_r.frames; s_v.bad = s_r.bad;
    s_v.live = s_r.live;
    memcpy(s_v.lm, s_r.lm, RC_GATES); memcpy(s_v.ls, s_r.ls, RC_GATES);
    s_v.cfg = s_r.cfg;
    portEXIT_CRITICAL(&s_mux);
}
static void say(const char *err, const char *note)
{
    portENTER_CRITICAL(&s_mux);
    s_v.err = err; s_v.note = note;
    portEXIT_CRITICAL(&s_mux);
    if (err) ESP_LOGW(TAG, "%s", err); else if (note) ESP_LOGI(TAG, "%s", note);
}

static esp_err_t h_get(httpd_req_t *r);
static esp_err_t h_post(httpd_req_t *r);
static void radar_task(void *arg)
{
    bool web = false;
    int64_t learn_end = 0, learn_next = 0, retry = 0, rescue = 15000;
    for (;;) {
        rc_pump(&s_r, 200);
        const int64_t t = now_ms();
        const bool ok = s_r.got && t - s_r.last < 2000;
        publish(ok);
        if (!web) {                                   /* the web server starts after us */
            const esp_err_t e = zc_web_add("/api/radar", HTTP_GET, h_get);
            if (e != ESP_ERR_INVALID_STATE) { zc_web_add("/api/radar", HTTP_POST, h_post); web = true; }
        }
        /* left in its command mode by a restart of the box half-way: it stays silent until told to go on */
        if (!ok && t > rescue) { static const uint8_t go[] = { 0xFD, 0xFC, 0xFB, 0xFA, 2, 0, 0xFE, 0, 4, 3, 2, 1 }; wr(go, sizeof(go)); rescue = t + 30000; }
        if (ok) rescue = t + 15000;

        if (learn_end) {                              /* it measures the empty room */
            if (s_r.learn == 5 || s_r.learn == 6 || t > learn_end || (t > learn_next && rc_learn_poll(&s_r) == 2)) {
                const bool good = s_r.learn != 6 && t <= learn_end;
                learn_end = 0;
                const rc_want_t w = { .what = RC_READ };
                rc_apply(&s_r, &w); publish(true);
                portENTER_CRITICAL(&s_mux); s_v.learning = false; portEXIT_CRITICAL(&s_mux);
                say(good ? NULL : "The sensor could not learn the empty room. Was somebody still in it?", good ? "The sensor has learned the empty room." : NULL);
            } else if (t > learn_next) learn_next = t + 1000;
            continue;
        }
        portENTER_CRITICAL(&s_mux);
        const rc_want_t w = s_want;
        memset(&s_want, 0, sizeof(s_want));
        s_v.busy = w.what != 0;
        portEXIT_CRITICAL(&s_mux);
        if (w.what) {
            const char *e = rc_apply(&s_r, &w);
            s_r.got = s_r.got && !e;
            if (s_r.got) s_r.last = now_ms();         /* no reports while it was being set: that is not a failure */
            const bool learn = (w.what & RC_LEARN) && !e;
            if (learn) { learn_end = now_ms() + 28000; learn_next = now_ms() + 3000; }
            publish(ok || !e);
            portENTER_CRITICAL(&s_mux); s_v.busy = false; s_v.learning = learn; portEXIT_CRITICAL(&s_mux);
            if (w.what != RC_READ || e) say(e, learn ? NULL : e ? NULL : "Saved in the sensor.");
            continue;
        }
        const bool watch = t < s_watch_until;
        if (t > retry && ((watch && !s_r.cfg.known) || watch != s_r.detail)) {
            bool good = true;
            if (watch && !s_r.cfg.known) { const rc_want_t rw = { .what = RC_READ }; const char *e = rc_apply(&s_r, &rw); if (e) { say(e, NULL); good = false; } else say(NULL, NULL); }
            if (good) good = rc_detail(&s_r, watch);
            if (good) s_r.last = now_ms();
            retry = good ? 0 : now_ms() + 5000;
        }
    }
}

esp_err_t radar_start(void)
{
    const uart_config_t uc = { .baud_rate = 256000, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
                               .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT };
    ESP_RETURN_ON_ERROR(uart_driver_install(RADAR_UART, 1024, 0, 0, NULL, 0), TAG, "uart");
    ESP_RETURN_ON_ERROR(uart_param_config(RADAR_UART, &uc), TAG, "uart cfg");
    ESP_RETURN_ON_ERROR(uart_set_pin(RADAR_UART, PIN_RADAR_TX, PIN_RADAR_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE), TAG, "pins");
    const gpio_config_t in = { .pin_bit_mask = 1ULL << PIN_RADAR_OUT, .mode = GPIO_MODE_INPUT };
    gpio_config(&in);
    s_r.read = rd; s_r.write = wr; s_r.now = now_ms;
    s_r.cfg.fine = s_r.cfg.bt = s_v.cfg.fine = s_v.cfg.bt = -1;
    xTaskCreatePinnedToCore(radar_task, "radar", 3072, NULL, 4, NULL, 0);
    return ESP_OK;
}
void radar_fill(sensors_t *o)
{
    portENTER_CRITICAL(&s_mux);
    o->radar_ok = s_v.ok; o->presence = s_v.presence; o->target = s_v.target;
    o->move_cm = s_v.move_cm; o->still_cm = s_v.still_cm; o->detect_cm = s_v.detect_cm;
    o->radar_frames = s_v.frames; o->radar_bad = s_v.bad;
    portEXIT_CRITICAL(&s_mux);
    o->radar_pin = gpio_get_level(PIN_RADAR_OUT);
}

/* The coverage test: 1 = somebody came, 2 = the room became empty, 0 = nothing new. Asked by the voice task, which plays it. */
int radar_beep(void)
{
    if (!s_beep_until) return 0;
    if (now_ms() > s_beep_until) { s_beep_until = 0; ESP_LOGI(TAG, "presence beep: ended after 30 minutes"); return 0; }
    portENTER_CRITICAL(&s_mux);
    const bool sure = s_v.ok && !s_v.busy && !s_v.learning, here = s_v.presence;
    portEXIT_CRITICAL(&s_mux);
    if (!sure || s_beep_last == here) return 0;
    s_beep_last = here;
    return here ? 1 : 2;
}

/* ---------- page ---------- */
static int list(char *o, int n, const char *name, const uint8_t *v)
{
    int c = snprintf(o, n, ",\"%s\":[", name);
    for (int i = 0; i < RC_GATES; i++) c += snprintf(o + c, n - c, i ? ",%u" : "%u", v[i]);
    return c + snprintf(o + c, n - c, "]");
}
static esp_err_t h_get(httpd_req_t *r)
{
    static EXT_RAM_BSS_ATTR view_t v;
    char q[16] = "";
    if (httpd_req_get_url_query_str(r, q, sizeof(q)) == ESP_OK && strstr(q, "watch=1")) s_watch_until = now_ms() + 5000;
    portENTER_CRITICAL(&s_mux);
    v = s_v;
    if (s_want.what) v.busy = true;
    portEXIT_CRITICAL(&s_mux);
    const int64_t left = s_beep_until ? s_beep_until - now_ms() : 0;
    const int n = sizeof(s_json);
    int c = snprintf(s_json, n, "{\"ok\":%s,\"presence\":%s,\"target\":%u,\"move_cm\":%u,\"still_cm\":%u,\"move_e\":%u,\"still_e\":%u,\"busy\":%s,\"learning\":%s,\"beep_s\":%d",
                     v.ok ? "true" : "false", v.presence ? "true" : "false", v.target, v.move_cm, v.still_cm, v.move_e, v.still_e,
                     v.busy ? "true" : "false", v.learning ? "true" : "false", left > 0 ? (int)(left / 1000) + 1 : 0);
    if (v.err) c += snprintf(s_json + c, n - c, ",\"error\":\"%s\"", v.err);
    if (v.note) c += snprintf(s_json + c, n - c, ",\"note\":\"%s\"", v.note);
    if (v.live) { c += list(s_json + c, n - c, "live_move", v.lm); c += list(s_json + c, n - c, "live_still", v.ls); }
    if (v.cfg.known) {
        c += snprintf(s_json + c, n - c, ",\"move_gate\":%u,\"still_gate\":%u,\"empty_s\":%u,\"fw\":\"%u.%02X.%08lX\",\"can_learn\":%s",
                      v.cfg.move_gate, v.cfg.still_gate, v.cfg.empty_s, v.cfg.major, v.cfg.minor, (unsigned long)v.cfg.build, rc_can_learn(&v.cfg) ? "true" : "false");
        if (v.cfg.fine >= 0) c += snprintf(s_json + c, n - c, ",\"fine\":%s", v.cfg.fine ? "true" : "false");
        if (v.cfg.bt >= 0) c += snprintf(s_json + c, n - c, ",\"bt\":%s", v.cfg.bt ? "true" : "false");
        c += list(s_json + c, n - c, "move", v.cfg.move); c += list(s_json + c, n - c, "still", v.cfg.still);
    }
    snprintf(s_json + c, n - c, "}");
    httpd_resp_set_type(r, "application/json"); httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, s_json);
}
static esp_err_t reply(httpd_req_t *r, const char *err)
{
    httpd_resp_set_type(r, "application/json");
    if (err) httpd_resp_set_status(r, "409 Conflict");
    char o[128]; snprintf(o, sizeof(o), err ? "{\"ok\":false,\"error\":\"%s\"}" : "{\"ok\":true}", err);
    return httpd_resp_sendstr(r, o);
}
static bool num(const cJSON *j, const char *k, int lo, int hi, int *out)
{
    const cJSON *v = cJSON_GetObjectItem(j, k);
    if (!cJSON_IsNumber(v)) return true;
    if (v->valuedouble < lo || v->valuedouble > hi) return false;
    *out = v->valueint;
    return true;
}
static esp_err_t h_post(httpd_req_t *r)
{
    char b[700];
    const int n = r->content_len < sizeof(b) ? httpd_req_recv(r, b, sizeof(b) - 1) : -1;
    if (n <= 0) return reply(r, "bad request");
    b[n] = 0;
    cJSON *j = cJSON_Parse(b), *v;
    if (!j) return reply(r, "bad request");
    const char *err = NULL;
    portENTER_CRITICAL(&s_mux);
    const rc_cfg_t c = s_v.cfg;
    const bool learning = s_v.learning;
    portEXIT_CRITICAL(&s_mux);
    if (cJSON_IsBool(v = cJSON_GetObjectItem(j, "beep"))) {
        s_beep_last = -1;                             /* the first beep tells how it is now */
        s_beep_until = cJSON_IsTrue(v) ? now_ms() + BEEP_MS : 0;
        ESP_LOGI(TAG, "presence beep: %s", cJSON_IsTrue(v) ? "on for 30 minutes" : "off");
    }
    rc_want_t w = { 0 };
    int mg = c.move_gate, sg = c.still_gate, es = c.empty_s;
    if (cJSON_HasObjectItem(j, "move_gate") || cJSON_HasObjectItem(j, "still_gate") || cJSON_HasObjectItem(j, "empty_s")) {
        if (!num(j, "move_gate", 2, 8, &mg) || !num(j, "still_gate", 2, 8, &sg) || !num(j, "empty_s", 1, 65535, &es)) err = "That value is not possible";
        w.what |= RC_GATE; w.move_gate = mg; w.still_gate = sg; w.empty_s = es;
    }
    memcpy(w.move, c.move, RC_GATES); memcpy(w.still, c.still, RC_GATES);
    const cJSON *s;
    cJSON_ArrayForEach(s, cJSON_GetObjectItem(j, "sens")) {
        int g = -1, m, st;
        if (!num(s, "g", 0, RC_GATES - 1, &g) || g < 0) { err = "That value is not possible"; break; }
        m = c.move[g]; st = c.still[g];
        if (!num(s, "move", 0, 100, &m) || !num(s, "still", 0, 100, &st)) { err = "That value is not possible"; break; }
        w.move[g] = m; w.still[g] = st; w.sens_mask |= 1 << g; w.what |= RC_SENS;
    }
    if (cJSON_IsBool(v = cJSON_GetObjectItem(j, "fine"))) { w.what |= RC_STEP; w.fine = cJSON_IsTrue(v); }
    if (cJSON_IsBool(v = cJSON_GetObjectItem(j, "bt"))) { w.what |= RC_BT; w.bt = cJSON_IsTrue(v); }
    if (cJSON_IsTrue(cJSON_GetObjectItem(j, "factory"))) w.what |= RC_FACTORY;
    if (cJSON_IsTrue(cJSON_GetObjectItem(j, "learn"))) w.what |= RC_LEARN;
    cJSON_Delete(j);
    if (!err && w.what && !c.known) err = "The presence sensor has not been read yet";
    if (!err && w.what && learning) err = "The sensor is still learning the empty room";
    if (!err && w.what) {
        portENTER_CRITICAL(&s_mux);
        if (s_want.what || s_v.busy) err = "Still saving the last change; try again in a moment";
        else { s_want = w; s_v.err = s_v.note = NULL; }
        portEXIT_CRITICAL(&s_mux);
    }
    return reply(r, err);
}
