/*
 * Joins the box to the network side (zcore): Wi-Fi, settings page, Home Assistant, internet radio.
 * This file is the bridge: it gives zcore the box's real readings and carries its commands to the
 * amplifier, audio path, Bluetooth chip and lights.
 */
#include <string.h>
#include "zamp.h"
#include "zcore.h"
#include "zlink.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "net";
static uint32_t s_rate_at_boot;
static bool s_room_on = true;
static bool s_radio_on;
static esp_timer_handle_t s_save_vol, s_restart;

static void get_state(zc_state_t *s)
{
    power_reading_t p; power_read(&p);
    sensors_t se; sensors_get(&se);
    bt_status_t b; btlink_get(&b);
    s->volume = audio_get_volume();
    s->muted = audio_get_mute();
    s->room_on = amp_state() != AMP_OFF;
    bool spin = !s_radio_on && spin_playing();
    s->source = s_radio_on ? "radio" : (spin || slim_playing()) ? "Music Assistant" : b.streaming ? "bluetooth" : "idle";
    if (spin) spin_now_playing(s->title, sizeof(s->title), s->artist, sizeof(s->artist), s->album, sizeof(s->album), s->art, sizeof(s->art));
    else if (!s_radio_on && b.streaming) { strlcpy(s->title, b.title, sizeof(s->title)); strlcpy(s->artist, b.artist, sizeof(s->artist)); }
    s->has_power = true;
    s->supply_v = p.pvdd_v; s->current_a = p.current_a; s->amp_temp_c = p.amp_temp_c;
    s->amp_state = amp_state_name(amp_state());
    s->has_sensors = se.lux_ok || se.sht_ok || se.radar_ok;
    s->lux = se.lux; s->temp_c = se.temp_c; s->rh = se.rh; s->presence = se.presence;
    s->bt_connected = b.state == ZL_ST_CONNECTED || b.state == ZL_ST_STREAMING;
    s->bt_pairing = b.state == ZL_ST_PAIRING;
    strlcpy(s->bt_peer, b.peer, sizeof(s->bt_peer));
    strlcpy(s->bt_chip_fw, b.alive ? b.version : "not answering", sizeof(s->bt_chip_fw));
    strlcpy(s->bt_stored_fw, btlink_embedded_version(), sizeof(s->bt_stored_fw));
    s->bt_bytes_rx = b.bytes_rx; s->bt_frames_bad = b.frames_bad;
    s->bt_underruns = b.underruns; s->bt_overruns = b.overruns; s->bt_ppm = b.ppm; s->bt_fill_pct = b.fill_pct;
    s->bt_in_db = audio_bt_in_peak_dbfs();
    audio_bt_raw(s->bt_raw);
    s->mic_on = mic_is_on();
}

static void save_volume(void *arg)
{
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) return;
    zc_settings_get(c);
    if (c->volume != audio_get_volume()) { c->volume = audio_get_volume(); zc_settings_set(c); }
    free(c);
}

void net_volume_changed(void)
{
    esp_timer_stop(s_save_vol);
    esp_timer_start_once(s_save_vol, 5LL * 1000000);    /* flash is written once the knob stops */
    zc_notify();
}

static void set_volume(int v)
{
    audio_set_mute(false);
    audio_set_volume(v);
    btlink_set_volume((uint8_t)((audio_get_volume() * 127 + 50) / 100));
    net_volume_changed();
}
static void set_mute(bool m) { audio_set_mute(m); zc_notify(); }
void net_set_volume(int pct)
{
    audio_set_volume(pct);
    btlink_set_volume((uint8_t)((audio_get_volume() * 127 + 50) / 100));
    net_volume_changed();
}
void net_set_mute(bool m) { set_mute(m); }
static void set_room_on(bool on)
{
    s_room_on = on;
    amp_request(on);
    if (!on) { btlink_cmd(ZL_CMD_PAUSE); zc_radio_stop(); }
    zc_notify();
}
static void bt_pair(void) { btlink_pair(120); }

static void do_restart(void *arg) { esp_restart(); }

static void apply_settings(const zc_settings_t *c)
{
    char name[48];
    snprintf(name, sizeof(name), "Zumungo %s", c->room);
    btlink_set_name(name);
    audio_set_max_volume(c->max_volume);
    audio_set_balance(c->balance);
    leds_set_brightness(c->led_max);
    /* EQ bands are stored now; the EQ filter itself arrives with the audio pipeline step */
    if (s_rate_at_boot && c->audio_rate != s_rate_at_boot) {
        ESP_LOGW(TAG, "audio format changed to %lu Hz: restarting", (unsigned long)c->audio_rate);
        esp_timer_start_once(s_restart, 2LL * 1000000);
    }
}

static void radio_start(zc_codec_t codec, uint32_t kbps)
{
    s_radio_on = true;
    slim_pause();                                      /* the most recently started source wins */
    spin_own_source(SPIN_OWN_RADIO, true);
    bt_status_t b; btlink_get(&b);
    if (b.streaming) btlink_cmd(ZL_CMD_PAUSE);
    radioplay_start(codec);
    zc_notify();
}
static void radio_audio(const uint8_t *d, size_t n) { radioplay_feed(d, n); }
static void radio_stop(void) { radioplay_stop(); s_radio_on = false; spin_own_source(SPIN_OWN_RADIO, false); zc_notify(); }

static float get_level(void) { return audio_src_peak_dbfs(); }
static void get_levels(float lv[4]) { audio_src_levels(lv); }

static const zc_platform_t s_pf = {
    .get_state = get_state, .set_volume = set_volume, .set_mute = set_mute, .set_room_on = set_room_on,
    .apply_settings = apply_settings, .bt_pair = bt_pair,
    .radio_start = radio_start, .radio_audio = radio_audio, .radio_stop = radio_stop,
    .get_level = get_level,
    .get_levels = get_levels,
    .companion_fw_stored = btlink_package_stored,
};

uint32_t net_audio_rate(void) { return s_rate_at_boot ? s_rate_at_boot : 48000; }

void net_start(void)
{
    esp_timer_create_args_t a = { .callback = save_volume, .name = "savevol" };
    esp_timer_create(&a, &s_save_vol);
    esp_timer_create_args_t r = { .callback = do_restart, .name = "restart" };
    esp_timer_create(&r, &s_restart);
    zc_start(&s_pf, "Streamer-Amp Rev C");
    zc_settings_t *c = malloc(sizeof(*c));
    if (c) {
        zc_settings_get(c);
        s_rate_at_boot = c->audio_rate;
        audio_set_volume(c->volume);                    /* volume survives a power cut */
        free(c);
    }
}
