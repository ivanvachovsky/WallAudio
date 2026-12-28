/* Module interfaces of the S3 bring-up firmware (stage 1). */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FW_VERSION "0.1.0-bringup"

/* power.c — supply, input current, amplifier temperature */
typedef struct {
    float pvdd_v;        /* box input after the fuse */
    float current_a;     /* input current */
    float power_w;
    float amp_temp_c;    /* NTC next to the TPA3255; NAN if open/shorted */
} power_reading_t;
esp_err_t power_init(void);
void      power_read(power_reading_t *out);
bool      power_supply_ok(const power_reading_t *r);      /* 22 .. 51.5 V */

/* amp.c — TPA3255 + PCM5102A mute/enable, fault supervision */
typedef enum { AMP_OFF = 0, AMP_ON, AMP_FAULT_RETRY, AMP_FAULT_LOCKED, AMP_NO_SUPPLY, AMP_ASLEEP, AMP_HOT } amp_state_t;
esp_err_t   amp_init(void);
void        amp_request(bool on);        /* user wish; supervisor decides when it is safe */
bool        amp_requested(void);          /* the room is switched on (one truth for keys, web page, MQTT) */
amp_state_t amp_state(void);
const char *amp_state_name(amp_state_t s);
uint32_t    amp_fault_count(void);
uint32_t    amp_warning_count(void);     /* times the chip signalled clipping or heat (CLIP_OTW) */
bool        amp_otw_active(void);

/* audio.c — I2S1 full duplex: DAC out, Bluetooth in; tone generator; volume */
esp_err_t audio_init(uint32_t rate);
uint32_t  audio_rate(void);
void      audio_set_volume(int pct);     /* 0..100, smooth ramp, capped by the room maximum */
void      audio_set_max_volume(int pct); /* speaker-protection ceiling */
int       audio_get_volume(void);
void      audio_set_mute(bool mute);
int       audio_get_balance(void);
void      audio_set_balance(int bal);  /* -100 left only .. 0 centre .. +100 right only */
bool      audio_get_mute(void);
void      audio_tone(float hz, float dbfs);   /* hz <= 0 stops the tone */
typedef size_t (*audio_src_fn)(float *lr, size_t frames);  /* fills up to frames stereo float frames, returns how many */
void      audio_add_source(audio_src_fn fn);  /* up to 8 network sources, mixed */
void      audio_bt_enable(bool on);      /* route Bluetooth input to the output */
float     audio_out_peak_dbfs(void);     /* peak of the last 100 ms sent to the DAC */
void      audio_src_levels(float lv[4]);  /* before volume, dBFS: RMS L, RMS R, peak L, peak R */
void      audio_level_source(bool known, float lufs);   /* another source or station; its loudness if we have heard it before */
void      audio_level_mode(bool automatic, float trim_db);
void      audio_level_get(float *gain_db, float *lufs, float *heard_s);
bool      audio_level_locked(void);      /* the station has been judged: the level stands still until another is chosen */
void      level_init(void);              /* level.c — input level, automatic or by hand, remembered per station */
float     audio_src_peak_dbfs(void);     /* same, before the volume control: "is anything playing" */
float     audio_bt_in_peak_dbfs(void);
void      audio_bt_raw(uint32_t out[8]);
void      audio_set_ceiling(float full_scale);   /* highest output that does not clip the amplifier, 0..1 */
typedef struct { float ceiling_db, now_db, max_db; uint32_t limited_ms; } audio_limit_t;
void      audio_limit_get(audio_limit_t *out);   /* max and time since the last call */
void      audio_capture(int32_t *lr, size_t frames);   /* copies what goes to the DAC; NULL stops */
bool      audio_capturing(void);
float     audio_volume_gain(int percent);           /* the volume curve */
void      audio_set_voice(audio_src_fn fn);       /* the assistant's answer: over the music, not turned down with it */
void      audio_duck(float gain);                 /* turns the music down (1 = normal), smoothly */
void      audio_solo(size_t (*fn)(float *lr, size_t frames));   /* only this source is heard; NULL ends it */
void      audio_set_eq(const int8_t db[10]);   /* dB per band, 31 Hz .. 16 kHz */

/* leds.c — 28 WS2812B */
esp_err_t leds_init(void);
void      leds_set(int idx, uint8_t r, uint8_t g, uint8_t b);
void      leds_fill(uint8_t r, uint8_t g, uint8_t b);
void      leds_show(void);
void        leds_even(bool on);          /* keep a mixed colour true at low brightness */
void      leds_set_brightness(float pct);     /* 0..100 */
void      ui_set_brightness(uint8_t pct);     /* the owner's setting: brightness in a normally lit room in the evening */
bool      keys_stuck(void);                   /* a key has been down since power-up */
void      leds_bar(int pct, uint8_t r, uint8_t g, uint8_t b);   /* light line as a level bar */
void      leds_test(void);                    /* walks every LED R, G, B, white */

/* keys.c — VOL+ / VOL- */
typedef enum { KEY_UP_TAP, KEY_DN_TAP, KEY_UP_HOLD, KEY_DN_HOLD, KEY_BOTH_TAP, KEY_BOTH_HOLD, KEY_UP_REPEAT, KEY_DN_REPEAT } key_event_t;
typedef void (*key_cb_t)(key_event_t ev);
esp_err_t keys_init(key_cb_t cb);
void      keys_set_repeat(bool on);        /* a held key repeats every 2 s instead of its hold function */
bool      keys_both_held_at_boot(uint32_t ms);

/* sensors.c — VEML6030, SHT40, LD2410B */
typedef struct {
    bool  lux_ok;   float lux;
    bool  sht_ok;   float temp_c, rh;
    bool  radar_ok;             /* frames arriving */
    bool  presence;             /* from the radar frame */
    uint8_t target;             /* 0 none, 1 moving, 2 still, 3 both */
    uint16_t move_cm, still_cm, detect_cm;
    bool  radar_pin;            /* RADAR_OUT level */
    uint32_t radar_frames, radar_bad;
} sensors_t;
esp_err_t sensors_init(void);
void      sensors_get(sensors_t *out);
void      sensors_i2c_scan(void);

/* radar.c — presence sensor: settings on the page, and the coverage test */
esp_err_t radar_start(void);
void      radar_fill(sensors_t *out);
int       radar_beep(void);                       /* 1 somebody came, 2 the room became empty, 0 nothing new or the test is off */

/* mic.c — PDM microphones, level meter */
esp_err_t mic_power(bool on);
bool      mic_is_on(void);
esp_err_t mic_record(int16_t *lr, size_t frames, float *l_dbfs, float *r_dbfs);   /* 16 kHz stereo */
void      mic_stream(bool on);                    /* live voice signal: 16 kHz mono, cleaned (micdsp.c) */
void      mic_mark(void);                          /* the next stream starts here (within 1 s) */
void      mic_wake_feed(bool on);                  /* plain sound for the wake-word detector */
bool      mic_wake_read(int16_t *mono160);
uint32_t  mic_wake_lost(void);
int       mic_stream_read(int16_t *mono, int max);   /* does not wait */
esp_err_t mic_measure(uint32_t ms, float *l_dbfs, float *r_dbfs);

/* btlink.c — Bluetooth ESP32: link, state, flashing */
typedef struct {
    bool     alive;             /* HELLO seen in the last 15 s */
    char     version[33];
    uint8_t  state;             /* zl_state_t */
    char     peer[64];
    bool     streaming;
    uint32_t src_rate;
    uint8_t  phone_vol;
    char     title[64], artist[64];
    uint32_t dur_ms, pos_ms;      /* from the phone, 0 = unknown; pos_ms was true at pos_at_us */
    int64_t  pos_at_us;
    uint32_t frames_bad;
    uint32_t bytes_rx;        /* everything received from the chip since start */
    uint32_t underruns, overruns; int32_t ppm; uint16_t fill_pct;
} bt_status_t;
typedef void (*bt_event_cb_t)(void);
esp_err_t   btlink_init(const char *name, uint32_t rate, bt_event_cb_t on_change);
void        btlink_get(bt_status_t *out);
void        btlink_pair(uint16_t seconds);
void        btlink_cmd(uint8_t cmd);
void        btlink_set_volume(uint8_t v127);
esp_err_t   btlink_flash(void);            /* install the stored package on the Bluetooth chip */
const char *btlink_embedded_version(void);  /* version of the stored package, "none" if there is none */
void        btlink_package_stored(void);  /* a new package was stored: check the chip again */
void        btlink_reset(void);
void        btlink_set_name(const char *name);   /* "Zumungo Kitchen" */

/* net.c — Wi-Fi, settings page, home server, radio (zcore) */
void        net_start(void);
uint32_t    net_audio_rate(void);
void        net_volume_changed(void);
bool        net_source_active(void);     /* a source is open (its sound may still be on the way) */

/* diag.c — sound tests from the page */
void        diag_init(void);
void        net_save_mic(void);          /* remembers whether the microphones are on */
bool        net_mic_saved(void);

/* voice.c: talking to the home server's assistant */
esp_err_t   voice_init(void);
bool        voice_active(void);
void        voice_stop(void);
void        voice_chime_test(void);
void        voice_wake(const char *phrase, bool chime);   /* the wake word was heard */
bool        voice_needs_amp(void);       /* an answer must be heard, even with the room off */
esp_err_t   wake_init(void);             /* wake.c */
int         voice_light(void);           /* 0 nothing, 1 listening, 2 thinking, 3 speaking, 4 failed */

size_t      diag_mic_copy(int16_t *mono, size_t max, float gain);
bool        diag_busy(void);             /* recording or playing */
bool        diag_playing(void);          /* a microphone recording is on the speakers */
void        ui_set_eq(const int8_t db[10]);     /* curve for the Equalizer light style */
void      net_save_light_style(uint8_t style);
int         net_play_pause(void);                /* 1 = plays now, 0 = paused, -1 = nothing to play */
void        net_eq_step(int dir);                /* next / previous sound preset, saved in the background */
void        ui_set_light_style(uint8_t style);   /* zc_light_t: what the light line does with music */
void        ui_set_playing(bool playing, bool can_go_on);     /* purple keys while paused */
void        ui_show_mics(uint32_t ms);
void        netwatch_init(void);                          /* the recorder for the music gaps, netwatch.c */
void        netwatch_tick(bool music_expected);   /* microphone colour on the light line */

/* radioplay.c — decodes internet radio (MP3, AAC, HE-AAC) and plays it */
esp_err_t   radioplay_init(uint32_t out_rate);
void        radioplay_start(int codec);         /* zc_codec_t */
void        radioplay_feed(const uint8_t *d, size_t n);
void        radioplay_stop(void);
float       radioplay_level_dbfs(void);

/* slim.c — Squeezebox player for Music Assistant */
/* Sendspin player (Music Assistant's own protocol, spin.cpp) */
esp_err_t   spin_init(uint32_t out_rate);
bool        spin_playing(void);
bool        spin_connected(void);
void        spin_skips(uint32_t *n, uint32_t *ms);      /* since the start */
#define SPIN_OWN_RADIO 0
#define SPIN_OWN_BT    1
#define SPIN_OWN_AIRPLAY 2
#define SPIN_OWN_SPOTIFY 3
#define SPIN_OWN_DLNA 4
void        spin_own_source(int which, bool on);  /* the box plays its own source: Sendspin steps aside */
typedef struct {
    bool connected, group_playing, shuffle;
    uint8_t repeat;                     /* 0 off, 1 one, 2 all */
    uint16_t caps;                      /* ZC_CAP(ZC_TR_...) the server allows */
    uint32_t pos_ms, dur_ms, seek_max_ms;
} spin_ctl_t;
void        net_airplay_start(void);              /* AirPlay receiver, after the audio path runs */
void        spin_command(int zc_transport, int32_t arg);    /* sent to the music server */
void        spin_get_ctl(spin_ctl_t *out);
void        spin_now_playing(char *title, size_t tn, char *artist, size_t an, char *album, size_t aln, char *art, size_t artn);
void        net_set_volume(int pct);    /* from the music server: like the keys, saved and reported */
void        net_set_mute(bool mute);

/* dlna.c — UPnP/DLNA: network speaker for apps, and the box page's music-library browser */
typedef struct {
    bool loaded, playing, has_next, has_prev;
    uint32_t pos_ms, dur_ms;
    char title[96], artist[64], album[64], art[200];
} dlna_status_t;
esp_err_t   dlna_init(uint32_t out_rate);
bool        dlna_playing(void);
bool        dlna_has_media(void);
void        dlna_yield(bool y);                   /* another source took the speaker: pause */
void        dlna_command(int zc_transport, int32_t arg);
void        dlna_get(dlna_status_t *out);
void        net_dlna_playing(bool on);            /* net.c: DLNA started (newest wins) or ended */

esp_err_t   slim_init(uint32_t out_rate);
bool        slim_playing(void);
bool        slim_connected(void);
void        slim_pause(void);         /* remember the volume a few seconds after the last change */

#ifdef __cplusplus
}
#endif
