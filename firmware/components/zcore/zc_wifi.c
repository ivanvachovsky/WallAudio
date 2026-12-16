/*
 * Wi-Fi: joins the saved network (roaming between access points with 802.11k/v), and opens an
 * open setup hotspot "Zumungo-Setup-XXXX" with a captive page when no network is saved, or when
 * the saved one has not been reachable for 5 minutes since start-up. The box keeps retrying the
 * saved network while the hotspot is up.
 */
#include "esp_sntp.h"
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include "zcore.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mdns.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

static const char *TAG = "wifi";
static esp_netif_t *s_sta, *s_ap;
static volatile zc_wifi_t s_state = ZC_WIFI_CONNECTING;
static bool s_have_creds, s_ap_on, s_ever_connected;
static int64_t s_start_us;
static int s_retry;
static char s_ip[16];
static TaskHandle_t s_dns_task;
static EventGroupHandle_t s_ev;
#define EV_GOT_IP BIT0
#define EV_FAILED BIT1
static esp_timer_handle_t s_retry_timer, s_apoff_timer;

static void retry_now(void *arg) { esp_wifi_connect(); }

/* was on the network, then off it for 5 minutes: start over (a stuck radio or driver, seen on the bench).
   A box that never got on since start-up keeps the set-up hotspot path instead. */
static int64_t s_offline_since;
static void net_watch(void *arg)
{
    int64_t now = esp_timer_get_time();
    if (!s_have_creds || !s_ever_connected || s_ap_on || s_state == ZC_WIFI_CONNECTED) { s_offline_since = 0; return; }
    if (!s_offline_since) { s_offline_since = now; return; }
    if (now - s_offline_since > 300LL * 1000000) {
        ESP_LOGE(TAG, "off the network for 5 minutes: restarting");
        esp_restart();
    }
}

/* ---------- roaming: move to a clearly stronger access point of the same network ---------- */
#define ROAM_RSSI   (-70)        /* start looking below this */
#define ROAM_GAIN   8            /* only move for at least this much better */
static TaskHandle_t s_roam_task;
static volatile bool s_roaming, s_pinned;   /* roaming = our own disconnect; pinned = locked to one AP */

static void roam_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(60000));      /* on a weak-signal event, or once a minute */
        wifi_ap_record_t cur;
        if (s_state != ZC_WIFI_CONNECTED || s_ap_on || esp_wifi_sta_get_ap_info(&cur) != ESP_OK) continue;
        if (cur.rssi >= ROAM_RSSI) { esp_wifi_set_rssi_threshold(ROAM_RSSI); continue; }
        wifi_scan_config_t sc = { .ssid = cur.ssid, .show_hidden = false, .scan_type = WIFI_SCAN_TYPE_ACTIVE };
        if (esp_wifi_scan_start(&sc, true) != ESP_OK) continue;
        uint16_t n = 12;
        wifi_ap_record_t aps[12];
        if (esp_wifi_scan_get_ap_records(&n, aps) != ESP_OK) continue;
        int best = -1;
        for (int i = 0; i < n; i++) {
            if (!memcmp(aps[i].bssid, cur.bssid, 6)) continue;
            if (aps[i].rssi >= cur.rssi + ROAM_GAIN && (best < 0 || aps[i].rssi > aps[best].rssi)) best = i;
        }
        if (best >= 0) {
            ESP_LOGI(TAG, "moving to a stronger access point: %d -> %d dBm (channel %d)", cur.rssi, aps[best].rssi, aps[best].primary);
            wifi_config_t c;
            esp_wifi_get_config(WIFI_IF_STA, &c);
            c.sta.bssid_set = true;
            memcpy(c.sta.bssid, aps[best].bssid, 6);
            c.sta.channel = aps[best].primary;
            esp_wifi_set_config(WIFI_IF_STA, &c);
            s_pinned = s_roaming = true;
            esp_wifi_disconnect();                                  /* the disconnect handler reconnects at once */
        }
        esp_wifi_set_rssi_threshold(ROAM_RSSI);
    }
}

static void unpin(void)                                          /* back to "any access point of this network" */
{
    if (!s_pinned) return;
    s_pinned = false;
    wifi_config_t c;
    esp_wifi_get_config(WIFI_IF_STA, &c);
    c.sta.bssid_set = false;
    c.sta.channel = 0;
    esp_wifi_set_config(WIFI_IF_STA, &c);                        /* only called while disconnected */
}

zc_wifi_t zc_wifi_state(void) { return s_state; }
bool zc_wifi_ap_on(void) { return s_ap_on; }
void zc_wifi_ip(char *out, size_t n) { strlcpy(out, s_state == ZC_WIFI_CONNECTED ? s_ip : (s_ap_on ? "192.168.4.1" : ""), n); }

int zc_wifi_rssi(void)
{
    wifi_ap_record_t ap;
    return (s_state == ZC_WIFI_CONNECTED && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;
}

/* "Zumungo Living Room" -> "zumungo-living-room" */
void zc_hostname(char *out, size_t n)
{
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) { strlcpy(out, "zumungo", n); return; }
    zc_settings_get(c);
    size_t k = strlcpy(out, "zumungo-", n);
    bool dash = true;
    for (const char *p = c->room; *p && k < n - 1; p++) {
        char ch = tolower((unsigned char)*p);
        if (isalnum((unsigned char)ch)) { out[k++] = ch; dash = false; }
        else if (!dash) { out[k++] = '-'; dash = true; }
    }
    while (k > 0 && out[k - 1] == '-') k--;
    out[k] = 0;
    free(c);
}

void zc_wifi_apply_name(void)
{
    char host[48], full[48];
    zc_hostname(host, sizeof(host));
    zc_full_name(full, sizeof(full));
    if (s_sta) esp_netif_set_hostname(s_sta, host);
    mdns_hostname_set(host);
    mdns_instance_name_set(full);
    mdns_service_instance_name_set("_http", "_tcp", full);
    ESP_LOGI(TAG, "name %s (%s.local)", full, host);
}

/* ---------- captive-portal DNS: every name resolves to the box while the hotspot is up ---------- */
static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (sock < 0 || bind(sock, (struct sockaddr *)&a, sizeof(a)) < 0) { ESP_LOGE(TAG, "dns bind"); vTaskDelete(NULL); }
    uint8_t buf[512];
    for (;;) {
        struct sockaddr_in from; socklen_t fl = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12 || !s_ap_on) continue;
        if (buf[2] & 0x80) continue;                         /* a response, not a query */
        int q = 12;                                          /* skip the question name */
        while (q < n && buf[q]) q += buf[q] + 1;
        q += 5;                                              /* zero byte + type + class */
        if (q > n) continue;
        uint16_t qtype = (buf[q - 4] << 8) | buf[q - 3];
        buf[2] = 0x84 | (buf[2] & 0x01); buf[3] = 0x00;     /* response, authoritative, keep "recursion desired", no error */
        buf[6] = 0; buf[7] = (qtype == 1) ? 1 : 0;           /* one answer for A queries only */
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        int len = q;
        if (qtype == 1) {
            const uint8_t ans[16] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1 };
            memcpy(buf + q, ans, sizeof(ans));
            len += sizeof(ans);
        }
        sendto(sock, buf, len, 0, (struct sockaddr *)&from, fl);
    }
}

static void ap_on(void)
{
    if (s_ap_on) return;
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t ap = { .ap = { .channel = 0, .max_connection = 4, .authmode = WIFI_AUTH_OPEN } };
    int n = snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "Zumungo-Setup-%02X%02X", mac[4], mac[5]);
    ap.ap.ssid_len = n;
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    s_ap_on = true;
    if (!s_dns_task) xTaskCreate(dns_task, "zc_dns", 3072, NULL, 4, &s_dns_task);
    if (s_state != ZC_WIFI_CONNECTED) s_state = ZC_WIFI_SETUP;
    ESP_LOGW(TAG, "setup hotspot \"%s\" is on: join it from a phone", (char *)ap.ap.ssid);
}

static void ap_off(void)
{
    if (!s_ap_on) return;
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_ap_on = false;
    ESP_LOGI(TAG, "setup hotspot off");
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_have_creds) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = data;
        if (s_roaming) { s_roaming = false; s_state = ZC_WIFI_CONNECTING; esp_wifi_connect(); return; }   /* to the chosen AP */
        unpin();                                                  /* any later drop: any access point will do */
        if (s_state == ZC_WIFI_CONNECTED) ESP_LOGW(TAG, "lost Wi-Fi (reason %d)", d->reason);
        xEventGroupSetBits(s_ev, EV_FAILED);
        s_ip[0] = 0;
        if (s_state != ZC_WIFI_SETUP) s_state = ZC_WIFI_CONNECTING;
        zc_notify();
        if (!s_have_creds) return;
        s_retry++;
        /* fall back to the setup hotspot if the saved network has never worked for 5 minutes */
        if (!s_ever_connected && esp_timer_get_time() - s_start_us > 300LL * 1000000) ap_on();
        int delay_ms = s_retry < 5 ? 500 : s_retry < 20 ? 3000 : 10000;
        esp_timer_stop(s_retry_timer);
        esp_timer_start_once(s_retry_timer, delay_ms * 1000LL);   /* never block the event loop */
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
        s_state = ZC_WIFI_CONNECTED;
        s_retry = 0;
        s_ever_connected = true;
        if (!esp_sntp_enabled()) {                            /* the clock, for "played 5 min ago" */
            esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
            esp_sntp_setservername(0, "pool.ntp.org");
            esp_sntp_init();
        }
        xEventGroupSetBits(s_ev, EV_GOT_IP);
        esp_wifi_set_rssi_threshold(ROAM_RSSI);
        wifi_ap_record_t ap = {0};
        esp_wifi_sta_get_ap_info(&ap);
        ESP_LOGI(TAG, "connected to \"%s\", %s, %d dBm", (char *)ap.ssid, s_ip, ap.rssi);
        if (s_ap_on) {                                        /* give a phone on the hotspot time to see the result */
            esp_timer_stop(s_apoff_timer);
            esp_timer_start_once(s_apoff_timer, 90LL * 1000000);
        }
        zc_notify();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_BSS_RSSI_LOW) {
        if (s_roam_task) xTaskNotifyGive(s_roam_task);
    }
}

/* Tries a new network now (used by the web installer). Saves it only if it works. */
esp_err_t zc_wifi_try(const char *ssid, const char *pass, int timeout_ms)
{
    wifi_config_t old, c;
    esp_wifi_get_config(WIFI_IF_STA, &old);
    c = old;
    memset(c.sta.ssid, 0, sizeof(c.sta.ssid));
    memset(c.sta.password, 0, sizeof(c.sta.password));
    strlcpy((char *)c.sta.ssid, ssid, sizeof(c.sta.ssid));
    strlcpy((char *)c.sta.password, pass, sizeof(c.sta.password));
    c.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    c.sta.bssid_set = false; c.sta.channel = 0;
    s_pinned = s_roaming = false;
    bool had = s_have_creds;
    s_have_creds = true;
    esp_timer_stop(s_retry_timer);
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
    xEventGroupClearBits(s_ev, EV_GOT_IP | EV_FAILED);
    esp_wifi_set_config(WIFI_IF_STA, &c);
    s_state = s_ap_on ? ZC_WIFI_SETUP : ZC_WIFI_CONNECTING;
    esp_wifi_connect();
    /* a few failed attempts are normal while the access point accepts us: wait for the address */
    EventBits_t b = xEventGroupWaitBits(s_ev, EV_GOT_IP, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    if (b & EV_GOT_IP) {
        zc_settings_t *st = malloc(sizeof(*st));
        if (st) {
            zc_settings_get(st);
            strlcpy(st->wifi_ssid, ssid, sizeof(st->wifi_ssid));
            strlcpy(st->wifi_pass, pass, sizeof(st->wifi_pass));
            zc_settings_set(st);
            free(st);
        }
        return ESP_OK;
    }
    ESP_LOGW(TAG, "could not join \"%s\"", ssid);
    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &old);                     /* back to the saved network, if any */
    s_have_creds = had;
    if (had) esp_wifi_connect(); else ap_on();
    return ESP_FAIL;
}

void zc_wifi_start(void)
{
    s_ev = xEventGroupCreate();
    s_start_us = esp_timer_get_time();
    esp_timer_create_args_t rt = { .callback = retry_now, .name = "wifi_retry" };
    esp_timer_create(&rt, &s_retry_timer);
    esp_timer_create_args_t at = { .callback = (esp_timer_cb_t)ap_off, .name = "wifi_apoff" };
    esp_timer_create(&at, &s_apoff_timer);
    esp_timer_handle_t wt;
    esp_timer_create_args_t wa = { .callback = net_watch, .name = "wifi_watch" };
    if (esp_timer_create(&wa, &wt) == ESP_OK) esp_timer_start_periodic(wt, 30LL * 1000000);
    esp_netif_init();
    esp_err_t e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(e);
    s_sta = esp_netif_create_default_wifi_sta();
    s_ap = esp_netif_create_default_wifi_ap();
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);                   /* credentials live in our own settings */
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    xTaskCreate(roam_task, "zc_roam", 4096, NULL, 3, &s_roam_task);

    zc_settings_t *c = malloc(sizeof(*c));
    zc_settings_get(c);
    s_have_creds = c->wifi_ssid[0] != 0;
    wifi_config_t sta = { 0 };
    strlcpy((char *)sta.sta.ssid, c->wifi_ssid, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, c->wifi_pass, sizeof(sta.sta.password));
    free(c);
    sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;              /* strongest access point, not the first found */
    sta.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    sta.sta.threshold.authmode = sta.sta.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta.sta.pmf_cfg.capable = true;
    sta.sta.rm_enabled = 1;                                   /* 802.11k neighbour reports */
    sta.sta.btm_enabled = 1;                                  /* 802.11v: the access points can steer us */
    sta.sta.ft_enabled = 1;                                   /* 802.11r fast roaming where offered */
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &sta);

    ESP_ERROR_CHECK(mdns_init());
    char host[48];
    zc_hostname(host, sizeof(host));
    esp_netif_set_hostname(s_sta, host);
    mdns_hostname_set(host);
    char full[48];
    zc_full_name(full, sizeof(full));
    mdns_instance_name_set(full);
    char id[24];
    zc_device_id(id, sizeof(id));
    mdns_txt_item_t txt[] = { { "product", zc_product() }, { "id", id } };
    mdns_service_add(full, "_http", "_tcp", 80, txt, 2);

    if (!s_have_creds) ap_on();
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);                            /* no power save: steady audio */
    if (s_have_creds) { s_state = ZC_WIFI_CONNECTING; ESP_LOGI(TAG, "joining \"%s\"", (char *)sta.sta.ssid); }
}
