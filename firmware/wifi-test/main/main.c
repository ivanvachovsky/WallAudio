/*
 * Zumungo Wi-Fi test build for a plain ESP32 dev board (e.g. ESP32-WROOM-32).
 * Runs the box's real network code (Wi-Fi setup, settings page, Home Assistant link, internet
 * radio download) with simulated box hardware: volume, mute and room power are remembered,
 * sensors show made-up values, and radio audio is counted instead of played.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "zcore.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"

static const char *TAG = "test";
static int s_vol = 30, s_max = 100;
static bool s_mute, s_room = true;
static int64_t s_pair_until;
static volatile uint64_t s_radio_bytes;
static volatile bool s_radio_on;

static void get_state(zc_state_t *s)
{
    float t = esp_timer_get_time() / 1e6f;
    s->volume = s_vol; s->muted = s_mute; s->room_on = s_room;
    s->source = s_radio_on ? "radio" : "idle";
    s->has_power = true; s->supply_v = 47.8f; s->current_a = 0.12f + (s_radio_on ? 0.2f : 0); s->amp_temp_c = 31.0f;
    s->amp_state = s_room ? "on (simulated)" : "off (simulated)";
    s->has_sensors = true;
    s->lux = 180 + 40 * sinf(t / 60); s->temp_c = 21.5f + 0.5f * sinf(t / 300); s->rh = 42 + 3 * sinf(t / 400);
    s->presence = ((int)t / 45) % 2 == 0;                        /* flips every 45 s so Home Assistant sees changes */
    s->bt_pairing = esp_timer_get_time() < s_pair_until;
    s->bt_connected = false;
}
static void set_volume(int v) { if (v < 0) v = 0; if (v > s_max) v = s_max; s_vol = v; ESP_LOGI(TAG, "volume %d %%", v); }
static void set_mute(bool m) { s_mute = m; ESP_LOGI(TAG, "%s", m ? "muted" : "unmuted"); }
static void set_room_on(bool on) { s_room = on; ESP_LOGI(TAG, "room %s", on ? "on" : "off"); if (!on) zc_radio_stop(); }
static void apply_settings(const zc_settings_t *c)
{
    s_max = c->max_volume;
    if (s_vol > s_max) s_vol = s_max;
    ESP_LOGI(TAG, "settings: room \"%s\", EQ %s [%d %d %d %d %d %d %d %d %d %d], max %d %%, lights %d, %lu Hz",
             c->room, zc_eq_names[c->eq_preset], c->eq[0], c->eq[1], c->eq[2], c->eq[3], c->eq[4], c->eq[5], c->eq[6],
             c->eq[7], c->eq[8], c->eq[9], c->max_volume, c->light_style, (unsigned long)c->audio_rate);
}
static void bt_pair(void) { s_pair_until = esp_timer_get_time() + 120000000LL; ESP_LOGI(TAG, "Bluetooth pairing (simulated)"); }
static void radio_start(zc_codec_t c, uint32_t kbps) { s_radio_on = true; s_radio_bytes = 0; ESP_LOGI(TAG, "radio stream started (%s)", c == ZC_CODEC_MP3 ? "MP3" : "AAC"); }
static void radio_audio(const uint8_t *d, size_t n) { s_radio_bytes += n; }
static void radio_stop(void) { s_radio_on = false; ESP_LOGI(TAG, "radio stream stopped after %llu kB", (unsigned long long)(s_radio_bytes / 1024)); zc_notify(); }

static const zc_platform_t s_pf = {
    .get_state = get_state, .set_volume = set_volume, .set_mute = set_mute, .set_room_on = set_room_on,
    .apply_settings = apply_settings, .bt_pair = bt_pair,
    .radio_start = radio_start, .radio_audio = radio_audio, .radio_stop = radio_stop,
};

/* The USB serial port carries the log and the web installer's Wi-Fi setup (Improv). */
static void uart_write(const uint8_t *d, size_t n) { uart_write_bytes(UART_NUM_0, d, n); }
static void serial_task(void *arg)
{
    uint8_t buf[64];
    for (;;) {
        int n = uart_read_bytes(UART_NUM_0, buf, sizeof(buf), pdMS_TO_TICKS(100));
        for (int i = 0; i < n; i++) zc_improv_feed(buf[i], NULL);
    }
}

void app_main(void)
{
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) { nvs_flash_erase(); nvs_flash_init(); }
    ESP_LOGI(TAG, "Zumungo Wi-Fi test build");
    zc_start(&s_pf, "Streamer-Amp (Wi-Fi test board)");
    uart_driver_install(UART_NUM_0, 1024, 2048, 0, NULL, 0);
    uart_vfs_dev_use_driver(UART_NUM_0);
    zc_improv_init(uart_write);
    xTaskCreate(serial_task, "serial", 4096, NULL, 3, NULL);
    for (;;) {                                                   /* a heartbeat line every 30 s */
        vTaskDelay(pdMS_TO_TICKS(30000));
        char ip[16]; zc_wifi_ip(ip, sizeof(ip));
        zc_radio_status_t r; zc_radio_status(&r);
        ESP_LOGI(TAG, "Wi-Fi %s %s %d dBm | radio %s %.0f kbps \"%s\" | free %lu B",
                 zc_wifi_state() == ZC_WIFI_CONNECTED ? "connected" : zc_wifi_state() == ZC_WIFI_SETUP ? "SETUP HOTSPOT" : "connecting",
                 ip, zc_wifi_rssi(), r.playing ? "on" : "off", r.kbps_measured, r.title, (unsigned long)esp_get_free_heap_size());
    }
}
