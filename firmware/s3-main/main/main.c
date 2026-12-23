/*
 * Zumungo Streamer-Amp Rev C — ESP32-S3 main firmware, stage 1 (bring-up).
 * What works: supply/current/temperature, amplifier supervision, I2S out with a test tone and volume,
 * Bluetooth music through the Bluetooth ESP32 (flashed automatically by this chip), 28 LEDs, keys,
 * light / temperature / humidity / radar, microphone levels, and a USB console for testing.
 * Wi-Fi, receivers, voice and home-server links arrive in later stages.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "lightshow.h"
#include "zamp.h"
#include "board.h"
#include "zlink.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_console.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "nvs_flash.h"
#include "zcore.h"

static const char *TAG = "main";
#define AUDIO_RATE 48000
#define ROOM_NAME "Zumungo Streamer"

static int64_t s_bar_until;        /* show the volume bar until this time */
static int64_t s_mic_until;        /* show the microphone colour until this time */

/* ---------------- keys ---------------- */
static void on_key(key_event_t ev)
{
    int v = audio_get_volume();
    switch (ev) {
    case KEY_UP_TAP: audio_set_mute(false); audio_set_volume(v + 5); s_bar_until = esp_timer_get_time() + 3000000; break;
    case KEY_DN_TAP: audio_set_volume(v - 5); s_bar_until = esp_timer_get_time() + 3000000; break;
    case KEY_BOTH_TAP: audio_set_mute(!audio_get_mute()); break;
    case KEY_UP_HOLD: btlink_pair(120); ESP_LOGI(TAG, "Bluetooth pairing for 2 minutes"); break;
    case KEY_DN_HOLD: mic_power(!mic_is_on()); if (!mic_is_on()) voice_stop(); net_save_mic(); ESP_LOGI(TAG, "mics %s", mic_is_on() ? "on" : "off (muted)"); s_mic_until = esp_timer_get_time() + 3000000; break;
    case KEY_UP_REPEAT: net_eq_step(1); return;
    case KEY_DN_REPEAT: net_eq_step(-1); return;
    case KEY_BOTH_HOLD:
        amp_request(!amp_requested());
        if (!amp_requested()) { btlink_cmd(ZL_CMD_PAUSE); zc_radio_stop(); }
        ESP_LOGI(TAG, "room %s (keys)", amp_requested() ? "on" : "off");
        break;
    default: break;
    }
    if (ev == KEY_UP_TAP || ev == KEY_DN_TAP) {
        btlink_set_volume((uint8_t)((audio_get_volume() * 127 + 50) / 100));
        net_volume_changed();
    } else {
        zc_notify();
    }
}

/* ---------------- LED user interface ---------------- */
static volatile uint8_t s_light_style;
static int8_t s_eq_db[10];
static volatile int64_t s_eq_until;              /* show the curve until then, even without music */
void ui_set_light_style(uint8_t style)
{
    if (style == ZC_LIGHT_EQ && s_light_style != style) s_eq_until = esp_timer_get_time() + 10000000;
    s_light_style = style;
}
void ui_set_eq(const int8_t db[10])
{
    if (memcmp(s_eq_db, db, sizeof(s_eq_db))) { memcpy(s_eq_db, db, sizeof(s_eq_db)); s_eq_until = esp_timer_get_time() + 10000000; }
}
void ui_show_mics(uint32_t ms) { s_mic_until = esp_timer_get_time() + ms * 1000LL; }

static void ui_task(void *arg)
{
    int last_vol = -1;
    static light_t show;
    int64_t heard = 0;
    static uint8_t line[LED_LINE_N][3];
    int64_t prev = esp_timer_get_time();
    for (;;) {
        int64_t now = esp_timer_get_time();
        bool room = amp_requested();
        int vol = audio_get_volume();               /* changed from anywhere (page, phone, server): show it too */
        if (last_vol >= 0 && vol != last_vol && room) s_bar_until = now + 3000000;
        last_vol = vol;
        bt_status_t bt; btlink_get(&bt);
        sensors_t s; sensors_get(&s);
        amp_state_t a = amp_state();
        bool blink = (now / 500000) & 1;         /* 1 Hz */
        const int style = s_light_style;
        bool music = style && room && !audio_get_mute();
        float lv[4]; audio_src_levels(lv);
        const int bal = audio_get_balance();
        bool moving = music && light_frame(&show, style, lv[0], lv[1], bal > 0 ? 1.0f - bal / 100.0f : 1.0f, bal < 0 ? 1.0f + bal / 100.0f : 1.0f, (now - prev) / 1e6f, line, LED_LINE_N);
        prev = now;
        keys_set_repeat(style == ZC_LIGHT_EQ && room);
        if (style == ZC_LIGHT_EQ) {                  /* the curve, while something plays (and 5 s of silence) or it just changed */
            if (lv[0] > -60 || lv[1] > -60) heard = now;
            moving = music && (now < s_eq_until || (heard && now - heard < 5000000));
            if (moving) light_eq(s_eq_db, line, LED_LINE_N);
        }

        leds_fill(0, 0, 0);
        /* light line, highest priority first */
        if (a == AMP_FAULT_RETRY || a == AMP_FAULT_LOCKED) {
            int lvl = (int)(127 + 127 * sinf((now % 100000000) * 4e-6f));
            for (int i = 0; i < LED_LINE_N; i++) leds_set(LED_LINE0 + i, lvl, 0, 0);
        } else if (bt.state == ZL_ST_PAIRING) {
            if (blink) for (int i = 0; i < LED_LINE_N; i++) leds_set(LED_LINE0 + i, 0, 40, 255);
        } else if (now < s_bar_until) {
            leds_bar(vol, 255, 255, 255);
        } else if (now < s_mic_until) {              /* otherwise the line stays dark (chosen Dec 22) */
            uint8_t g = mic_is_on() ? 0 : 60, b = mic_is_on() ? 60 : 0;   /* blue listening, green muted */
            for (int i = 0; i < LED_LINE_N; i++) leds_set(LED_LINE0 + i, 0, g, b);
        } else if (voice_light()) {
            const int vl = voice_light();                /* listening: blue; thinking: blue breathing; answering: soft blue; failed: amber blinking */
            const float br = 0.5f + 0.5f * sinf((now % 100000000) * 6e-6f);
            const int b = vl == 1 ? 255 : vl == 2 ? (int)(40 + 215 * br) : 110;
            for (int i = 0; i < LED_LINE_N; i++) {
                if (vl == 4) { if (blink) leds_set(LED_LINE0 + i, 255, 100, 0); }
                else leds_set(LED_LINE0 + i, 0, b / 6, b);
            }
        } else if (moving) {                         /* music styles; the line is wired right to left */
            for (int i = 0; i < LED_LINE_N; i++) leds_set(LED_LINE0 + LED_LINE_N - 1 - i, line[i][0], line[i][1], line[i][2]);
        }
        /* key halos: blue when the room is on, yellow while muted */
        uint8_t hr = 0, hg = 0, hb = 0;
        if (room) { if (audio_get_mute()) { hr = 255; hg = 160; } else hb = 255; }
        for (int i = 0; i < 2; i++) { leds_set(LED_HALO_UP0 + i, hr, hg, hb); leds_set(LED_HALO_DN0 + i, hr, hg, hb); }
        /* status dots */
        if (bt.state == ZL_ST_PAIRING) { if (blink) leds_set(LED_ST_BT, 0, 0, 255); }
        else if (bt.state == ZL_ST_CONNECTED || bt.state == ZL_ST_STREAMING) leds_set(LED_ST_BT, 0, 0, 255);
        leds_set(LED_ST_MIC, mic_is_on() ? 0 : 255, mic_is_on() ? 255 : 0, 0);
        if (s.presence) leds_set(LED_ST_RADAR, 120, 120, 120);
        zc_wifi_t w = zc_wifi_state();                   /* green = on Wi-Fi, blinking = connecting, amber blink = setup hotspot */
        if (w == ZC_WIFI_CONNECTED) leds_set(LED_ST_WIFI, 0, 255, 0);
        else if (blink) leds_set(LED_ST_WIFI, w == ZC_WIFI_SETUP ? 255 : 0, w == ZC_WIFI_SETUP ? 140 : 255, 0);
        leds_even(moving && style == 3);
        leds_show();
        vTaskDelay(pdMS_TO_TICKS(music ? 25 : 50));
    }
}

static void on_bt_change(void) { /* the UI task polls; nothing else needed in stage 1 */ }

/* ---------------- console ---------------- */
static int cmd_status(int argc, char **argv)
{
    power_reading_t p; power_read(&p);
    sensors_t s; sensors_get(&s);
    bt_status_t b; btlink_get(&b);
    static const char *bst[] = { "idle", "pairing", "connected", "streaming", "asleep" };
    printf("firmware   %s\n", esp_app_get_description()->version);
    printf("supply     %.1f V  %.2f A  %.1f W  (%s)\n", p.pvdd_v, p.current_a, p.power_w, power_supply_ok(&p) ? "ok" : "out of range");
    printf("amplifier  %s, temp %.1f C, faults %lu, over-temp warning %s\n", amp_state_name(amp_state()),
           p.amp_temp_c, (unsigned long)amp_fault_count(), amp_otw_active() ? "YES" : "no");
    printf("audio      %lu Hz, volume %d %%%s, out peak %.1f dBFS, BT in peak %.1f dBFS\n", (unsigned long)audio_rate(),
           audio_get_volume(), audio_get_mute() ? " (muted)" : "", audio_out_peak_dbfs(), audio_bt_in_peak_dbfs());
    printf("light      %s %.1f lx\n", s.lux_ok ? "" : "(no answer)", s.lux);
    printf("climate    %s %.2f C  %.1f %%RH\n", s.sht_ok ? "" : "(no answer)", s.temp_c, s.rh);
    printf("radar      %s, presence %s, target %u, moving %u cm, still %u cm, out pin %d, frames %lu bad %lu\n",
           s.radar_ok ? "ok" : "NO DATA", s.presence ? "yes" : "no", s.target, s.move_cm, s.still_cm, s.radar_pin,
           (unsigned long)s.radar_frames, (unsigned long)s.radar_bad);
    printf("mics       %s\n", mic_is_on() ? "powered" : "off");
    printf("bluetooth  %s, fw %s (embedded %s), %s, phone \"%s\", %s %lu Hz\n", b.alive ? "answering" : "NOT ANSWERING",
           b.version[0] ? b.version : "-", btlink_embedded_version(), bst[b.state < 5 ? b.state : 0], b.peer,
           b.streaming ? "streaming" : "not streaming", (unsigned long)b.src_rate);
    if (b.title[0]) printf("           \"%s\" - %s\n", b.title, b.artist);
    printf("           link errors %lu, underruns %lu, overruns %lu, trim %ld ppm, buffer %u %%\n",
           (unsigned long)b.frames_bad, (unsigned long)b.underruns, (unsigned long)b.overruns, (long)b.ppm, b.fill_pct);
    return 0;
}

static int cmd_amp(int argc, char **argv)
{
    if (argc < 2) { printf("amp on|off\n"); return 1; }
    amp_request(strcmp(argv[1], "on") == 0);
    return 0;
}

static int cmd_vol(int argc, char **argv)
{
    if (argc < 2) { printf("volume %d %%\n", audio_get_volume()); return 0; }
    audio_set_volume(atoi(argv[1]));
    audio_set_mute(false);
    s_bar_until = esp_timer_get_time() + 3000000;
    return 0;
}

static int cmd_mute(int argc, char **argv) { audio_set_mute(!audio_get_mute()); printf("%s\n", audio_get_mute() ? "muted" : "unmuted"); return 0; }

static int cmd_tone(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "off") == 0) { audio_tone(0, 0); return 0; }
    float hz = atof(argv[1]), db = argc > 2 ? atof(argv[2]) : -20.0f;
    if (db > -3) db = -3;
    audio_tone(hz, db);
    printf("tone %.0f Hz at %.0f dBFS (then volume %d %%)\n", hz, db, audio_get_volume());
    return 0;
}

static int cmd_leds(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "bright") == 0) { leds_set_brightness(atoi(argv[2])); return 0; }
    printf("walking every LED red, green, blue, white (chain order 0..27)\n");
    leds_test();
    return 0;
}

static int cmd_mic(int argc, char **argv)
{
    float l, r;
    if (mic_measure(2000, &l, &r) != ESP_OK) { printf("no PDM data\n"); return 1; }
    printf("mic levels over 2 s: left (x=-28) %.1f dBFS, right (x=+28) %.1f dBFS\n", l, r);
    printf("quiet room is about -70..-60; speaking at 1 m about -40..-30; a sealed hole drops 25 dB or more\n");
    return 0;
}

static int cmd_i2c(int argc, char **argv) { sensors_i2c_scan(); return 0; }

static int cmd_bt(int argc, char **argv)
{
    if (argc < 2) { cmd_status(0, NULL); return 0; }
    if (!strcmp(argv[1], "pair")) btlink_pair(argc > 2 ? atoi(argv[2]) : 120);
    else if (!strcmp(argv[1], "flash")) btlink_flash();
    else if (!strcmp(argv[1], "reset")) btlink_reset();
    else if (!strcmp(argv[1], "play")) btlink_cmd(ZL_CMD_PLAY);
    else if (!strcmp(argv[1], "pause")) btlink_cmd(ZL_CMD_PAUSE);
    else if (!strcmp(argv[1], "next")) btlink_cmd(ZL_CMD_NEXT);
    else if (!strcmp(argv[1], "prev")) btlink_cmd(ZL_CMD_PREV);
    else if (!strcmp(argv[1], "forget")) btlink_cmd(ZL_CMD_FORGET_ALL);
    else { printf("bt [pair N|flash|reset|play|pause|next|prev|forget]\n"); return 1; }
    return 0;
}

static int cmd_reboot(int argc, char **argv) { esp_restart(); return 0; }

/* The USB port carries both the test command line and the web installer's Wi-Fi setup (Improv). */
static char s_line[128];
static size_t s_line_n;

static void usb_write(const uint8_t *d, size_t n) { usb_serial_jtag_write_bytes(d, n, pdMS_TO_TICKS(100)); }

static void line_char(uint8_t c)
{
    if (c == '\r' || c == '\n') {
        if (!s_line_n) return;
        s_line[s_line_n] = 0;
        printf("\n");
        int ret;
        esp_err_t e = esp_console_run(s_line, &ret);
        if (e == ESP_ERR_NOT_FOUND) printf("unknown command; type 'help'\n");
        s_line_n = 0;
        printf("zamp> ");
        fflush(stdout);
    } else if (c == 8 || c == 127) {
        if (s_line_n) { s_line_n--; printf("\b \b"); fflush(stdout); }
    } else if (c >= 32 && s_line_n < sizeof(s_line) - 1) {
        s_line[s_line_n++] = c;
        putchar(c); fflush(stdout);                  /* echo */
    }
}

static void console_task(void *arg)
{
    uint8_t buf[64];
    for (;;) {
        int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(100));
        for (int i = 0; i < n; i++) zc_improv_feed(buf[i], line_char);
    }
}

static void console_start(void)
{
    usb_serial_jtag_driver_config_t uc = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&uc));
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    usb_serial_jtag_vfs_use_driver();
#endif
    esp_console_config_t cc = ESP_CONSOLE_CONFIG_DEFAULT();
    cc.max_cmdline_length = sizeof(s_line);
    ESP_ERROR_CHECK(esp_console_init(&cc));
    const esp_console_cmd_t cmds[] = {
        { .command = "status", .help = "everything at a glance", .func = cmd_status },
        { .command = "amp",    .help = "amp on|off", .func = cmd_amp },
        { .command = "vol",    .help = "vol [0-100]", .func = cmd_vol },
        { .command = "mute",   .help = "toggle mute", .func = cmd_mute },
        { .command = "tone",   .help = "tone <Hz> [dBFS, default -20] | tone off", .func = cmd_tone },
        { .command = "leds",   .help = "leds (walk test) | leds bright <0-100>", .func = cmd_leds },
        { .command = "mic",    .help = "measure both microphones for 2 s", .func = cmd_mic },
        { .command = "i2c",    .help = "scan the sensor bus", .func = cmd_i2c },
        { .command = "bt",     .help = "bt [pair N|flash|reset|play|pause|next|prev|forget]", .func = cmd_bt },
        { .command = "reboot", .help = "restart", .func = cmd_reboot },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
    esp_console_register_help_command();
    zc_improv_init(usb_write);
    xTaskCreate(console_task, "console", 6144, NULL, 3, NULL);
    printf("zamp> ");
    fflush(stdout);
}

void app_main(void)
{
    /* amp held in reset and DAC muted by hardware pull-downs until the supervisor starts;
       the supervisor reads the supply, so the ADC comes first */
    ESP_ERROR_CHECK(power_init());
    ESP_ERROR_CHECK(amp_init());
    if (nvs_flash_init() != ESP_OK) { nvs_flash_erase(); nvs_flash_init(); }
    if (keys_both_held_at_boot(10000)) {
        ESP_LOGW(TAG, "both keys held 10 s at power-up: factory reset");
        nvs_flash_erase();
        esp_restart();
    }
    ESP_ERROR_CHECK(leds_init());
    net_start();                                     /* settings, Wi-Fi, settings page, home server */
    ESP_ERROR_CHECK(audio_init(net_audio_rate()));   /* clocks must run before the Bluetooth chip streams */
    if (slim_init(net_audio_rate()) != ESP_OK) ESP_LOGE(TAG, "music server player not started");
    if (spin_init(net_audio_rate()) != ESP_OK) ESP_LOGE(TAG, "Sendspin player not started");
    net_airplay_start();
    if (radioplay_init(net_audio_rate()) != ESP_OK) ESP_LOGE(TAG, "radio player not started");
    if (dlna_init(net_audio_rate()) != ESP_OK) ESP_LOGE(TAG, "DLNA player not started");
    diag_init();
    ESP_ERROR_CHECK(sensors_init());
    mic_power(net_mic_saved());                      /* as the key left them; off until it was used */
    if (voice_init() != ESP_OK) ESP_LOGE(TAG, "voice not started");
    if (wake_init() != ESP_OK) ESP_LOGE(TAG, "wake word not started");
    ESP_ERROR_CHECK(keys_init(on_key));
    ESP_ERROR_CHECK(btlink_init(ROOM_NAME, net_audio_rate(), on_bt_change));
    xTaskCreatePinnedToCore(ui_task, "ui", 4096, NULL, 4, NULL, 0);
    amp_request(true);                               /* comes on once the supply is in range */
    ESP_LOGI(TAG, "Streamer-Amp %s ready. Type 'help'.", esp_app_get_description()->version);
    console_start();
}
