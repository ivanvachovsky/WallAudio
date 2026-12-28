/*
 * Improv Wi-Fi over the USB serial port (https://www.improv-wifi.com/serial/), so the web installer
 * can finish by asking for the Wi-Fi name and password and then link straight to the settings page.
 *
 * Packet: "IMPROV" | version 1 | type | length | data | checksum (sum of all bytes before it).
 * The console shares the port: bytes that are not part of an Improv packet are handed back to the
 * caller (the command line), so both work on one cable.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include "zcore.h"
#include "esp_log.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

static const char *TAG = "improv";
static const char HDR[6] = { 'I', 'M', 'P', 'R', 'O', 'V' };

enum { T_STATE = 1, T_ERROR = 2, T_RPC = 3, T_RESULT = 4 };
enum { ST_READY = 2, ST_PROVISIONING = 3, ST_PROVISIONED = 4 };
enum { E_NONE = 0, E_INVALID = 1, E_UNKNOWN_CMD = 2, E_NO_CONNECT = 3, E_UNKNOWN = 0xFF };
enum { C_WIFI = 1, C_STATE = 2, C_INFO = 3, C_SCAN = 4, C_HOSTNAME = 5, C_NAME = 6 };

static void (*s_write)(const uint8_t *d, size_t n);
static uint8_t s_buf[300];
static size_t s_n;
static QueueHandle_t s_q;                        /* complete packets, handled off the reading task */

static void send_pkt(uint8_t type, const uint8_t *data, uint8_t len)
{
    uint8_t p[11 + 255];
    memcpy(p, HDR, 6);
    p[6] = 1; p[7] = type; p[8] = len;
    if (len) memcpy(p + 9, data, len);
    uint8_t sum = 0;
    for (int i = 0; i < 9 + len; i++) sum += p[i];
    p[9 + len] = sum;
    p[10 + len] = '\n';                           /* the installer reads line by line */
    if (s_write) s_write(p, 11 + len);
}

static void send_state(uint8_t st) { send_pkt(T_STATE, &st, 1); }
static void send_error(uint8_t e) { send_pkt(T_ERROR, &e, 1); }

/* RPC result: command, total length, then each string with its own length byte */
static void send_result(uint8_t cmd, const char *const *strs, int count)
{
    uint8_t d[250];
    int k = 2;
    for (int i = 0; i < count; i++) {
        size_t l = strlen(strs[i]);
        if (k + 1 + l > sizeof(d)) break;
        d[k++] = (uint8_t)l;
        memcpy(d + k, strs[i], l);
        k += l;
    }
    d[0] = cmd; d[1] = (uint8_t)(k - 2);
    send_pkt(T_RESULT, d, (uint8_t)k);
}

static void url(char *out, size_t n)
{
    char ip[16];
    zc_wifi_ip(ip, sizeof(ip));
    snprintf(out, n, "http://%s/", ip);
}

static void handle(const uint8_t *p, size_t n)
{
    uint8_t type = p[7], len = p[8];
    const uint8_t *d = p + 9;
    if (type != T_RPC || len < 2) { send_error(E_INVALID); return; }
    uint8_t cmd = d[0], dl = d[1];
    if (dl + 2 > len) { send_error(E_INVALID); return; }
    const uint8_t *a = d + 2;
    send_error(E_NONE);
    switch (cmd) {
    case C_STATE: {
        if (zc_wifi_state() == ZC_WIFI_CONNECTED) {
            send_state(ST_PROVISIONED);
            char u[40]; url(u, sizeof(u));
            const char *s[] = { u };
            send_result(C_STATE, s, 1);
        } else {
            send_state(ST_READY);
        }
        break;
    }
    case C_INFO: {
        char name[48];
        zc_full_name(name, sizeof(name));
        esp_chip_info_t ci; esp_chip_info(&ci);
        const char *chip = ci.model == CHIP_ESP32S3 ? "ESP32-S3" : ci.model == CHIP_ESP32 ? "ESP32" : "ESP32-other";
        const char *s[] = { "Zumungo Streamer-Amp", esp_app_get_description()->version, chip, name };
        send_result(C_INFO, s, 4);
        break;
    }
    case C_SCAN: {
        wifi_scan_config_t sc = { .show_hidden = false };
        if (esp_wifi_scan_start(&sc, true) != ESP_OK) { vTaskDelay(pdMS_TO_TICKS(800)); esp_wifi_scan_start(&sc, true); }
        uint16_t cnt = 20;
        wifi_ap_record_t aps[20];
        if (esp_wifi_scan_get_ap_records(&cnt, aps) != ESP_OK) cnt = 0;
        for (int i = 0; i < cnt; i++) {
            if (!aps[i].ssid[0]) continue;
            bool dup = false;
            for (int k = 0; k < i; k++) if (!strcmp((char *)aps[k].ssid, (char *)aps[i].ssid)) { dup = true; break; }
            if (dup) continue;
            char rssi[8]; snprintf(rssi, sizeof(rssi), "%d", aps[i].rssi);
            const char *s[] = { (char *)aps[i].ssid, rssi, aps[i].authmode == WIFI_AUTH_OPEN ? "NO" : "YES" };
            send_result(C_SCAN, s, 3);
        }
        send_result(C_SCAN, NULL, 0);             /* empty result ends the list */
        break;
    }
    case C_WIFI: {
        if (dl < 2) { send_error(E_INVALID); return; }
        uint8_t sl = a[0];
        if (1 + sl + 1 > dl) { send_error(E_INVALID); return; }
        uint8_t pl = a[1 + sl];
        if (2 + sl + pl > dl || sl == 0 || sl > 32 || pl > 64) { send_error(E_INVALID); return; }
        char ssid[33] = {0}, pass[65] = {0};
        memcpy(ssid, a + 1, sl);
        memcpy(pass, a + 2 + sl, pl);
        ESP_LOGI(TAG, "installer sent Wi-Fi \"%s\"", ssid);
        send_state(ST_PROVISIONING);
        if (zc_wifi_try(ssid, pass, 30000) == ESP_OK) {
            send_state(ST_PROVISIONED);
            char u[40]; url(u, sizeof(u));
            const char *s[] = { u };
            send_result(C_WIFI, s, 1);
        } else {
            send_error(E_NO_CONNECT);
            send_state(ST_READY);
        }
        break;
    }
    case C_NAME: {                                /* device name = "Zumungo <room>"; set changes the room */
        if (dl >= 1 && a[0] > 0 && 1 + a[0] <= dl) {
            char nm[48] = {0};
            size_t l = a[0] < sizeof(nm) - 1 ? a[0] : sizeof(nm) - 1;
            memcpy(nm, a + 1, l);
            const char *room = !strncasecmp(nm, "Zumungo ", 8) ? nm + 8 : nm;
            while (*room == ' ') room++;
            if (*room) {
                zc_settings_t *st = malloc(sizeof(*st));
                if (st) { zc_settings_get(st); strlcpy(st->room, room, sizeof(st->room)); zc_settings_set(st); free(st); }
                ESP_LOGI(TAG, "installer named the room \"%s\"", room);
            }
        }
        char name[48];
        zc_full_name(name, sizeof(name));
        const char *s[] = { name };
        send_result(C_NAME, s, 1);
        break;
    }
    case C_HOSTNAME: {
        char h[48];
        zc_hostname(h, sizeof(h));
        const char *s[] = { h };
        send_result(C_HOSTNAME, s, 1);
        break;
    }
    default:
        send_error(E_UNKNOWN_CMD);
        break;
    }
}

static void improv_task(void *arg)
{
    static uint8_t pkt[300];
    for (;;) {
        size_t n;
        if (xQueueReceive(s_q, pkt, portMAX_DELAY) != pdTRUE) continue;
        n = 9 + pkt[8] + 1;
        handle(pkt, n);
        if (pkt[9] == C_WIFI || pkt[9] == C_NAME)
            ESP_LOGI(TAG, "setup task: %u bytes of stack never used", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }
}

void zc_improv_init(void (*write_fn)(const uint8_t *d, size_t n))
{
    s_write = write_fn;
    s_q = xQueueCreate(2, sizeof(s_buf));
}

/* Saving the room or the Wi-Fi runs everything a changed setting touches (flash, sound, names on the network) on this
   task: 6 kB was too little, and the board restarted instead of answering the installer (Dec 27). The task starts with
   the installer's first packet, so a box in the wall does not give up fast memory for it. */
static void start_task(void)
{
    static bool on;
    if (!on) on = xTaskCreate(improv_task, "zc_improv", 12288, NULL, 5, NULL) == pdPASS;
    if (!on) on = xTaskCreate(improv_task, "zc_improv", 8192, NULL, 5, NULL) == pdPASS;     /* no piece that large free */
}

/* Feed every byte read from the port. Bytes that turn out not to be Improv go to passthrough. */
void zc_improv_feed(uint8_t b, void (*passthrough)(uint8_t))
{
    if (s_n < 6) {                                /* still matching the "IMPROV" header */
        if (b == (uint8_t)HDR[s_n]) { s_buf[s_n++] = b; return; }
        for (size_t i = 0; i < s_n; i++) if (passthrough) passthrough(s_buf[i]);   /* was ordinary text */
        s_n = 0;
        if (b == (uint8_t)HDR[0]) { s_buf[s_n++] = b; return; }
        if (passthrough) passthrough(b);
        return;
    }
    s_buf[s_n++] = b;
    if (s_n == 7 && b != 1) { s_n = 0; return; } /* unknown version */
    if (s_n >= 9) {
        size_t want = 9 + s_buf[8] + 1;
        if (s_n == want) {
            uint8_t sum = 0;
            for (size_t i = 0; i < want - 1; i++) sum += s_buf[i];
            if (sum == s_buf[want - 1]) { if (s_q) { start_task(); xQueueSend(s_q, s_buf, 0); } }
            else send_error(E_INVALID);
            s_n = 0;
        }
    }
    if (s_n >= sizeof(s_buf)) s_n = 0;
}
