/*
 * zcore — the network side of the Streamer-Amp, shared by the box firmware (ESP32-S3) and the
 * Wi-Fi test build (any ESP32): settings, Wi-Fi setup and roaming, mDNS, the settings web page,
 * firmware upload, MQTT with Home Assistant discovery, and internet radio streaming.
 * The hardware is reached only through the zc_platform_t hooks, so the same code runs on a box
 * or on a bare dev board with simulated values.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ZC_EQ_BANDS   10          /* 31, 62, 125, 250, 500, 1k, 2k, 4k, 8k, 16k Hz */
#define ZC_PRESETS    6           /* internet radio presets per room */
#define ZC_EQ_CUSTOM  6           /* preset index meaning "custom" */

typedef enum { ZC_LIGHT_NORMAL = 0, ZC_LIGHT_PULSE_BAR, ZC_LIGHT_PULSE_CENTRE, ZC_LIGHT_PULSE_GLOW, ZC_LIGHT_EQ } zc_light_t;

typedef struct {
    char     room[32];            /* "Kitchen" -> shown as "Zumungo Kitchen" */
    char     wifi_ssid[33];
    char     wifi_pass[65];
    uint8_t  eq_preset;           /* 0 Flat, 1 Warm, 2 Clear, 3 Vocal, 4 Dynamic, 5 FSLV, 6 custom */
    int8_t   eq[ZC_EQ_BANDS];     /* dB, -12..+12 */
    uint8_t  volume;              /* last volume, % */
    uint8_t  max_volume;          /* speaker protection ceiling, % */
    uint8_t  light_style;         /* zc_light_t */
    uint8_t  led_max;             /* light brightness ceiling, % */
    bool     presence_flash;      /* radar setup aid */
    uint16_t presence_clear_s;    /* room "empty" after this many seconds */
    uint32_t audio_rate;          /* 48000 or 96000 */
    struct { char name[32]; char url[192]; } radio[ZC_PRESETS];
    char     mqtt_uri[96];        /* mqtt://192.168.1.10:1883 ; empty = no home server */
    char     mqtt_user[33];
    char     mqtt_pass[65];
    /* Added in settings version 2. New fields only ever go at the end: older saved settings load
       as a prefix and the new fields take their defaults. */
    int8_t   balance;             /* -100 left only .. 0 centre .. +100 right only */
} zc_settings_t;

/* The Custom curve is kept apart (own NVS key), so choosing another preset does not lose it. */
void zc_eq_custom_get(int8_t out[ZC_EQ_BANDS]);
uint8_t zc_eq_preset(void);
/* next (+1) or previous (-1) sound preset, round and round; Custom takes part once it has been made */
void zc_eq_step(int dir);

extern const char *const zc_eq_names[ZC_EQ_CUSTOM + 1];
extern const int8_t zc_eq_presets[ZC_EQ_CUSTOM][ZC_EQ_BANDS];
extern const uint16_t zc_eq_freqs[ZC_EQ_BANDS];

/* Playback buttons. Each source does what it can; the platform reports which ones work right now. */
typedef enum {
    ZC_TR_PLAY_PAUSE = 0, ZC_TR_PLAY, ZC_TR_PAUSE, ZC_TR_STOP, ZC_TR_NEXT, ZC_TR_PREV,
    ZC_TR_SHUFFLE,                 /* arg 0 off, 1 on */
    ZC_TR_REPEAT,                  /* arg 0 off, 1 one, 2 all */
    ZC_TR_SEEK,                    /* arg: position in ms */
} zc_transport_t;
#define ZC_CAP(t) (1u << (t))

/* What the box is doing, filled in by the platform for the web page and Home Assistant. */
typedef struct {
    int   volume;                 /* % */
    bool  muted, room_on;
    const char *source;           /* "idle", "bluetooth", "radio", "spotify", "airplay", "server" */
    char  title[96], artist[64], album[64];
    char  art[200];               /* cover picture address, when the source gives one */
    bool  has_power;  float supply_v, current_a, amp_temp_c; const char *amp_state;
    bool  has_sensors; float lux, temp_c, rh; bool presence;
    bool  bt_connected, bt_pairing; char bt_peer[48];
    char  bt_chip_fw[33], bt_stored_fw[33];
    uint32_t skips, skips_ms;                         /* times the music lost its place since the start, and by how much in all */
    uint32_t bt_underruns, bt_overruns; int32_t bt_ppm; uint16_t bt_fill_pct; float bt_in_db;
    uint32_t bt_raw[8];                         /* first 4 frames of the last block from the chip (test) */
    uint32_t bt_bytes_rx, bt_frames_bad;      /* link health */   /* Bluetooth chip: running and stored firmware; empty = no such chip */
    bool  mic_on;
    /* playback: the source the buttons act on (the one playing, or the last one if paused) */
    const char *ctl_source;       /* "radio", "Music Assistant", "bluetooth", or "" */
    bool  playing;
    uint16_t caps;                /* ZC_CAP(ZC_TR_...) bits that work now */
    bool  shuffle; uint8_t repeat;
    uint32_t pos_ms, dur_ms;      /* 0 = unknown */
    uint32_t seek_max_ms;
} zc_state_t;

typedef enum { ZC_CODEC_UNKNOWN = 0, ZC_CODEC_MP3, ZC_CODEC_AAC } zc_codec_t;

typedef struct {
    void (*get_state)(zc_state_t *s);
    void (*set_volume)(int pct);
    void (*set_mute)(bool mute);
    void (*set_room_on)(bool on);
    void (*apply_settings)(const zc_settings_t *s);      /* name, EQ, ceiling, lights, rate */
    void (*bt_pair)(void);
    /* Radio audio: compressed bytes as they arrive; may block for flow control. */
    void (*radio_start)(zc_codec_t codec, uint32_t kbps);
    void (*radio_audio)(const uint8_t *data, size_t len);
    void (*radio_stop)(void);
    /* Optional: loudness of what the speakers get right now, dB below full scale (about -120 for
       silence); return a value above 0 when the box cannot measure it. Polled ~8 times a second. */
    float (*get_level)(void);
    /* Optional: per-channel level for the page's L/R meters, dB below full scale:
       lv[0] RMS left, lv[1] RMS right, lv[2] peak left, lv[3] peak right. */
    void (*get_levels)(float lv[4]);
    /* Optional: a companion-chip firmware package (e.g. the Bluetooth chip's) was just stored in
       the "btfw" partition through /api/update; the platform installs it if needed. */
    void (*companion_fw_stored)(void);
    void (*test_tone)(float hz, float dbfs);              /* hz 0 = off; mixed in before the EQ */
    void (*transport)(zc_transport_t cmd, int32_t arg);
    size_t (*get_cover)(uint8_t *out, size_t cap, char *ctype, size_t ctn);   /* cover sent by the source itself (AirPlay) */
} zc_platform_t;

typedef enum { ZC_WIFI_SETUP = 0, ZC_WIFI_CONNECTING, ZC_WIFI_CONNECTED } zc_wifi_t;

/* Starts everything. Call once, after NVS is initialised. */
esp_err_t zc_start(const zc_platform_t *platform, const char *product);

/* Settings: a copy out, and a full write back (saved to flash and applied). */
void      zc_settings_get(zc_settings_t *out);
esp_err_t zc_settings_set(const zc_settings_t *in);
void      zc_full_name(char *out, size_t n);           /* "Zumungo Kitchen" */
void      zc_hostname(char *out, size_t n);            /* "zumungo-kitchen" (.local) */

/* Writing the flash stops the whole chip for about 0.1 s, and the music with it. So nothing is saved while music
   plays: true = a real pause, 5 s without sound (the gap between two songs is not one: it cost the first 0.1 s of the
   next song). zc_recent asks ten times a second, which keeps track of it. */
bool      zc_quiet(void);
/* Saves what waited for a quiet moment; called often by one task, and once more before a restart. */
void      zc_flush(bool now);
void      zc_recent_flush(bool now);

/* Something on the box changed: Home Assistant and the page are updated shortly. */
void      zc_notify(void);

zc_wifi_t zc_wifi_state(void);
int       zc_wifi_rssi(void);
void      zc_wifi_ip(char *out, size_t n);

/* Wi-Fi setup from the web installer (Improv over the USB serial port) */
void      zc_improv_init(void (*write_fn)(const uint8_t *d, size_t n));
void      zc_improv_feed(uint8_t b, void (*passthrough)(uint8_t));
esp_err_t zc_wifi_try(const char *ssid, const char *pass, int timeout_ms);

/* Internet radio */
esp_err_t zc_radio_play_preset(int idx);               /* 0..5 */
esp_err_t zc_radio_play_url(const char *url);
void      zc_radio_stop(void);
typedef struct {
    bool playing; int preset; char station[64];
    char title[96];               /* the whole ICY line, e.g. "Rick James - Give It To Me, Baby" */
    char song[96], artist[64];    /* split from it when it has the usual "Artist - Song" form */
    char album[64], art[200];     /* looked up in Apple's music catalogue; empty if no confident match */
    char url[192];
    zc_codec_t codec; uint32_t kbps_nominal; float kbps_measured; uint32_t reconnects;
    char error[64];
} zc_radio_status_t;
void      zc_radio_status(zc_radio_status_t *out);
int       zc_radio_last_preset(void);                  /* the station last played, -1 if none */
esp_err_t zc_radio_step(int dir);                      /* next (+1) or previous (-1) saved station */

/* Recent plays, kept on the box */
#define ZC_RECENT 20
typedef struct {
    uint32_t t;                   /* unix time, 0 if the clock was not set yet */
    char  source[16];             /* "radio", "Music Assistant", "bluetooth" */
    int8_t preset;                /* radio: the saved station, -1 otherwise */
    char  title[64], sub[64];     /* radio: station and last song; others: song and artist */
    char  art[160];
} zc_recent_t;
size_t    zc_recent_get(zc_recent_t *out, size_t max);    /* newest first */

/* internal (between zcore files) */
void zc_wifi_start(void);
void zc_web_start(void);
void zc_log_raw(const char *s);                 /* crash handler only */
#include "esp_http_server.h"
esp_err_t zc_web_add(const char *uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t *r));
void zc_mqtt_start(void);
void zc_mqtt_restart(void);
void zc_mqtt_reannounce(void);
void zc_radio_init(void);
void zc_recent_init(void);
const zc_platform_t *zc_platform(void);
const char *zc_product(void);
void zc_device_id(char *out, size_t n);                /* "zumungo_a1b2c3" */
void zc_wifi_apply_name(void);
size_t zc_log_read(size_t *at, char *out, size_t cap);   /* log text from position *at on, at most 1 kB; 0 = the end */
size_t zc_log_size(void);                            /* everything written since the start, bytes */
size_t zc_log_prev_copy(char *out, size_t cap);      /* the last lines before the previous restart */
const char *zc_reset_reason(void);                  /* why the box last started: "crash", "power on", ... */
bool zc_wifi_ap_on(void);

#ifdef __cplusplus
}
#endif
