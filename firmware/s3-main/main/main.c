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

#define BAR_US  10000000LL            /* the volume bar stays this long ... */
#define FADE_US  1500000LL            /* ... and then fades away */
#define DOUBLE_US 650000LL            /* longest pause between quick clicks */
static volatile int64_t s_bar_until;  /* show the volume bar until this time, then fade */
static volatile int64_t s_mic_until;  /* show the microphone colour until this time */
static volatile int64_t s_preview_until;   /* a style was just chosen: show it even without music */
static volatile int64_t s_close_at;   /* back to dark: the line closes towards the middle, so that he sees it was understood */
static volatile bool s_opening;       /* the same line the other way: music starts again */
#define CLOSE_US 700000LL
static volatile uint8_t s_light_style;

/* ---------------- keys ----------------
 * room off:  any press switches it on, with everything as it was
 * + or -:    the first click only shows the volume; clicks while the bar is there change it
 * + + quickly: next light style, round and round;   - - quickly: back to dark.  At once, with and without the bar.
 *              If the clicks go on at the same pace it was volume after all: the style goes back. (His own clicks,
 *              measured: 210 to 450 ms inside a pair, 650 between pairs.)
 * both, short: pause / play, for whatever plays or played last; the line closes / opens. Muted: sound back on
 * held 2 s, both keys: see keys.c */
static void bar_show(void) { s_bar_until = esp_timer_get_time() + BAR_US; }
static void style_pick(uint8_t st)
{
    s_bar_until = 0;
    s_opening = false;
    s_close_at = st ? 0 : esp_timer_get_time();
    s_preview_until = st ? esp_timer_get_time() + 10000000 : 0;
    ui_set_light_style(st);
    net_save_light_style(st);
    ESP_LOGI(TAG, "light style %u", st);
}
/* The volume changed, from anywhere (keys, page, phone, server): show it. Not when a double click puts it back: the bar
   would cover the new style for ten seconds (0.14.1 and 0.14.2 did that). */
static volatile int64_t s_vol_quiet;
static void vol_watch(bool room)
{
    static int last = -1;
    const int v = audio_get_volume();
    if (last >= 0 && v != last && room && esp_timer_get_time() >= s_vol_quiet) bar_show();
    last = v;
}
static void vol_to(int v)
{
    audio_set_volume(v);
    btlink_set_volume((uint8_t)((audio_get_volume() * 127 + 50) / 100));
    net_volume_changed();
}
/* Paused = nothing plays, and the two keys together would play on. A new song or another station stops the music for a
   moment too, 2 to 4 s between two songs of Music Assistant: that is not a pause, and at 2 s the keys flashed purple there
   (Ivan, Dec 26). So it has to last 10 s. After his own press it shows at once; the source gets 3 s to obey. */
static volatile bool s_paused;
static volatile int64_t s_pause_at = -10000000;
void ui_set_playing(bool playing, bool can_go_on)            /* four times a second, level.c */
{
    static int64_t since;
    const int64_t now = esp_timer_get_time();
    if (playing || !can_go_on) {
        since = 0;
        if (!can_go_on || now - s_pause_at > 3000000) s_paused = false;
    } else if (!since) since = now;
    else if (now - since > 10000000) s_paused = true;
}
/* a run of quick clicks on one key */
static struct { int n; key_event_t key; int64_t at, gap; int vol; bool mute, bar; uint8_t style; } s_run;
static void on_click(key_event_t ev, int64_t now, bool power_on)
{
    const int64_t gap = now - s_run.at;
    const bool pair_done = s_run.n == 2 && gap > 400000 && gap * 10 > s_run.gap * 13;     /* a clear pause after a pair: a new one begins */
    if (!s_run.n || s_run.key != ev || gap >= DOUBLE_US || pair_done) {
        s_run.n = 0; s_run.key = ev;
        s_run.vol = audio_get_volume(); s_run.mute = audio_get_mute(); s_run.style = s_light_style;
        s_run.bar = !power_on && now < s_bar_until + FADE_US;
    }
    s_run.at = now; s_run.gap = gap;
    s_run.n++;
    ESP_LOGI(TAG, "click %c %d", ev == KEY_UP_TAP ? '+' : '-', s_run.n);
    if (s_run.n == 2) {
        s_vol_quiet = now + 500000;
        if (s_run.bar) { vol_to(s_run.vol); audio_set_mute(s_run.mute); }                  /* the first click had changed the volume */
        style_pick(ev == KEY_DN_TAP ? ZC_LIGHT_NORMAL : s_run.style >= ZC_LIGHT_EQ ? ZC_LIGHT_PULSE_BAR : s_run.style + 1);
        return;
    }
    int steps = 1;
    if (s_run.n == 3) { style_pick(s_run.style); s_preview_until = s_close_at = 0; steps = s_run.bar ? 3 : 2; }
    bar_show();
    if (s_run.n == 1 && !s_run.bar) return;                                /* only shows the volume */
    if (ev == KEY_UP_TAP) audio_set_mute(false);
    vol_to(audio_get_volume() + (ev == KEY_UP_TAP ? 5 : -5) * steps);
}
static void on_key(key_event_t ev)
{
    const int64_t now = esp_timer_get_time();
    const bool tap = ev == KEY_UP_TAP || ev == KEY_DN_TAP;
    if (!amp_requested()) {
        amp_request(true);
        bar_show();
        s_run.n = 0;
        ESP_LOGI(TAG, "room on (key)");
        if (tap) on_click(ev, now, true);
        zc_notify();
        return;
    }
    if (tap) { on_click(ev, now, false); return; }
    s_run.n = 0;
    switch (ev) {
    case KEY_BOTH_TAP: {                                    /* pause / play (Ivan, Dec 26; it was mute before) */
        if (audio_get_mute()) { audio_set_mute(false); ESP_LOGI(TAG, "keys: sound back on"); break; }     /* muted from the page */
        const int p = net_play_pause();
        ESP_LOGI(TAG, "keys: %s", p < 0 ? "nothing to play" : p ? "play" : "pause");
        if (p == 0) { s_pause_at = now; s_paused = true; } else s_pause_at = -10000000;
        if (p >= 0) { s_bar_until = 0; s_preview_until = 0; s_opening = p; s_close_at = now; }
        break;
    }
    case KEY_UP_HOLD: s_bar_until = 0; btlink_pair(120); ESP_LOGI(TAG, "Bluetooth pairing for 2 minutes"); break;
    case KEY_DN_HOLD: s_bar_until = 0; mic_power(!mic_is_on()); if (!mic_is_on()) voice_stop(); net_save_mic(); ESP_LOGI(TAG, "mics %s", mic_is_on() ? "on" : "off (muted)"); s_mic_until = now + 3000000; break;
    case KEY_UP_REPEAT: s_bar_until = 0; net_eq_step(1); return;
    case KEY_DN_REPEAT: s_bar_until = 0; net_eq_step(-1); return;
    case KEY_BOTH_HOLD:
        amp_request(false);
        btlink_cmd(ZL_CMD_PAUSE); zc_radio_stop();
        s_bar_until = 0;
        ESP_LOGI(TAG, "room off (keys)");
        break;
    default: break;
    }
    zc_notify();
}

/* ---------------- LED user interface ---------------- */
static int8_t s_eq_db[10];
void ui_set_light_style(uint8_t style)
{
    s_light_style = style;
}
void ui_set_eq(const int8_t db[10])
{
    memcpy(s_eq_db, db, sizeof(s_eq_db));
}
void ui_show_mics(uint32_t ms) { s_mic_until = esp_timer_get_time() + ms * 1000LL; }

/* The lights follow the room: bright by day, dim at night. The owner's setting is what he sees at about 30 lx behind the
   plastic (a lit room in the evening). The lights shine on the sensor themselves: that part is taken off first. */
static volatile uint8_t s_led_pct = 15;
void ui_set_brightness(uint8_t pct) { s_led_pct = pct; }
static float room_factor(float lux)
{
    static const float at[][2] = { { 0, 0.30f }, { 3, 0.40f }, { 10, 0.70f }, { 30, 1.0f }, { 100, 1.8f }, { 300, 3.0f }, { 1000, 5.0f } };
    const int n = sizeof(at) / sizeof(at[0]);
    if (!(lux > 0)) return at[0][1];
    for (int i = 1; i < n; i++) if (lux < at[i][0]) {
        const float a = log1pf(at[i - 1][0]), b = log1pf(at[i][0]);
        return at[i - 1][1] + (at[i][1] - at[i - 1][1]) * (log1pf(lux) - a) / (b - a);
    }
    return at[n - 1][1];
}
#define OWN_LUX 0.28f                                /* lx the status dots add per % of brightness (measured Dec 24) */
static void follow_room(const sensors_t *s, bool lit, float dt)
{
    static float f = 1.0f;
    static float out = 15;
    if (s->lux_ok) {
        const float want = room_factor(s->lux - (lit ? OWN_LUX * out : 0));
        f += (want - f) * fminf(1.0f, dt / 2.5f);
    }
    out = fminf(100.0f, s_led_pct * f);
    leds_set_brightness(out);
}

static void ui_task(void *arg)
{
    static light_t show;
    static uint8_t line[LED_LINE_N][3];
    int64_t prev = esp_timer_get_time();
    for (;;) {
        int64_t now = esp_timer_get_time();
        bool room = amp_requested();
        const int vol = audio_get_volume();
        vol_watch(room);
        bt_status_t bt; btlink_get(&bt);
        sensors_t s; sensors_get(&s);
        amp_state_t a = amp_state();
        bool blink = (now / 500000) & 1;         /* 1 Hz */
        const int style = s_light_style;
        const bool preview = now < s_preview_until;
        bool music = style && room && (preview || !audio_get_mute());
        float lv[4]; audio_src_levels(lv);
        if (preview && lv[0] < -60 && lv[1] < -60) {    /* nothing plays: move the lights as music would */
            const float t = (now % 60000000) * 1e-6f;
            lv[0] = -19 + 6 * sinf(5.0f * t); lv[1] = -19 + 6 * sinf(5.0f * t + 1.3f);
        }
        const int bal = audio_get_balance();
        bool moving = music && light_frame(&show, style, lv[0], lv[1], bal > 0 ? 1.0f - bal / 100.0f : 1.0f, bal < 0 ? 1.0f + bal / 100.0f : 1.0f, (now - prev) / 1e6f, line, LED_LINE_N);
        follow_room(&s, room, (now - prev) / 1e6f);
        prev = now;
        keys_set_repeat(style == ZC_LIGHT_EQ && room);
        if (style == ZC_LIGHT_EQ) {                  /* a setting, not music: stays as long as the room is on (Ivan, Dec 24) */
            moving = room;
            light_eq(s_eq_db, line, LED_LINE_N);
        }

        leds_fill(0, 0, 0);
        if (!room) { leds_even(false); leds_show(); vTaskDelay(pdMS_TO_TICKS(50)); continue; }     /* room off: the box works on, in the dark */
        bool fading = false;
        /* light line, highest priority first */
        if (a == AMP_FAULT_RETRY || a == AMP_FAULT_LOCKED || a == AMP_HOT) {
            int lvl = (int)(127 + 127 * sinf((now % 100000000) * 4e-6f));
            for (int i = 0; i < LED_LINE_N; i++) leds_set(LED_LINE0 + i, lvl, 0, 0);
        } else if (bt.state == ZL_ST_PAIRING) {
            if (blink) for (int i = 0; i < LED_LINE_N; i++) leds_set(LED_LINE0 + i, 0, 40, 255);
        } else if (now < s_bar_until + FADE_US) {
            float w = now < s_bar_until ? 1.0f : 1.0f - (now - s_bar_until) / (float)FADE_US;
            fading = w < 1.0f;
            w = powf(w < 0 ? 0 : w, 2.2f) * 255;                /* even steps for the eye */
            if (audio_get_mute()) leds_bar(vol, w, w * 0.63f, 0); else leds_bar(vol, w, w, w);      /* yellow while muted */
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
        } else if (s_close_at && now < s_close_at + CLOSE_US) {
            const float gone = (now - s_close_at) / (float)CLOSE_US, open = s_opening ? gone : 1.0f - gone;      /* 1 .. 0, or 0 .. 1 */
            for (int i = 0; i < LED_LINE_N; i++) {
                float w = open * LED_LINE_N / 2 - fabsf(i - (LED_LINE_N - 1) / 2.0f) + 0.5f;
                w = (w < 0 ? 0 : w > 1 ? 1 : w) * 255;
                leds_set(LED_LINE0 + i, w, w, w);
            }
            fading = true;
        } else if (moving) {                         /* music styles; the line is wired right to left */
            for (int i = 0; i < LED_LINE_N; i++) leds_set(LED_LINE0 + LED_LINE_N - 1 - i, line[i][0], line[i][1], line[i][2]);
        }
        /* key halos: blue when the room is on, yellow while muted, purple while paused (Ivan, Dec 26) */
        uint8_t hr = 0, hg = 0, hb = 0;
        if (room) { if (audio_get_mute()) { hr = 255; hg = 160; } else if (s_paused) { hr = 170; hb = 200; } else hb = 255; }
        /* one light at each key, the one towards the edge of the plate: 0 at "+", 23 at "-" (Ivan, Dec 26: two do not make a
           halo and only confuse). The inner ones, 1 and 22, stay dark. */
        leds_set(LED_HALO_UP0, hr, hg, hb); leds_set(LED_HALO_DN0 + 1, hr, hg, hb);
        /* status dots */
        if (bt.state == ZL_ST_PAIRING) { if (blink) leds_set(LED_ST_BT, 0, 0, 255); }
        else if (bt.state == ZL_ST_CONNECTED || bt.state == ZL_ST_STREAMING) leds_set(LED_ST_BT, 0, 0, 255);
        leds_set(LED_ST_MIC, mic_is_on() ? 0 : 255, mic_is_on() ? 255 : 0, 0);
        if (s.presence) leds_set(LED_ST_RADAR, 120, 120, 120);
        zc_wifi_t w = zc_wifi_state();                   /* green = on Wi-Fi, blinking = connecting, amber blink = setup hotspot */
        if (w == ZC_WIFI_CONNECTED) leds_set(LED_ST_WIFI, 0, 255, 0);
        else if (blink) leds_set(LED_ST_WIFI, w == ZC_WIFI_SETUP ? 255 : 0, w == ZC_WIFI_SETUP ? 140 : 255, 0);
        {   /* every change of the key and status lights is written down: a flash without a line here is not a decision of ours */
            static uint32_t was;
            const uint32_t is = 1u << 31 | (hr ? hb ? 3 : 1 : 2) | bt.state << 4 | (mic_is_on() ? 256 : 0) | (s.presence ? 512 : 0) | w << 12;
            if (is != was) {
                ESP_LOGI(TAG, "lights: keys %s, Bluetooth %d, mics %s, presence %s, Wi-Fi %d", hr ? hb ? "purple" : "yellow" : "blue", bt.state, mic_is_on() ? "on" : "off", s.presence ? "yes" : "no", w);
                was = is;
            }
        }
        leds_even(fading || (moving && style == 3));
        leds_show();
        vTaskDelay(pdMS_TO_TICKS(music || fading ? 25 : 50));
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
    static RTC_NOINIT_ATTR uint32_t s_reset_once;            /* stuck keys must not reset the box for ever */
    const bool again = esp_reset_reason() == ESP_RST_SW && s_reset_once == 0x5A52ACE1;
    s_reset_once = 0;
    if (again) {
        ESP_LOGW(TAG, "factory reset done");
    } else if (keys_both_held_at_boot(10000)) {
        s_reset_once = 0x5A52ACE1;
        ESP_LOGW(TAG, "both keys held 10 s at power-up: factory reset");
        nvs_flash_erase();
        esp_restart();
    }
    ESP_ERROR_CHECK(leds_init());
    net_start();                                     /* settings, Wi-Fi, settings page, home server */
    netwatch_init();
    ESP_ERROR_CHECK(audio_init(net_audio_rate()));   /* clocks must run before the Bluetooth chip streams */
    if (slim_init(net_audio_rate()) != ESP_OK) ESP_LOGE(TAG, "music server player not started");
    if (spin_init(net_audio_rate()) != ESP_OK) ESP_LOGE(TAG, "Sendspin player not started");
    net_airplay_start();
    if (radioplay_init(net_audio_rate()) != ESP_OK) ESP_LOGE(TAG, "radio player not started");
    if (dlna_init(net_audio_rate()) != ESP_OK) ESP_LOGE(TAG, "DLNA player not started");
    level_init();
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
