/*
 * Squeezebox player (SlimProto): lets Music Assistant, and any other Squeezebox-compatible server,
 * play to the box, group it with other rooms and keep them in sync.
 *
 *   control:  TCP to the server, port 3483 (found by UDP broadcast, else the home server's address)
 *   audio:    the server tells us which HTTP stream to fetch; we ask for uncompressed PCM, so no
 *             decoder is needed. Samples go into a 1.4 s ring in PSRAM; the audio task pulls them
 *             through the band-limited resampler to the DAC rate (44.1 -> 48 kHz and so on).
 *   timing:   jiffies = milliseconds since boot; play position, start-at, pause-for and skip-ahead
 *             are what the server uses to keep grouped rooms together.
 */
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "zamp.h"
#include "zcore.h"
#include "resampler.h"
#include "zlink.h"
#include "esp_log.h"
#include "esp_audio_simple_dec.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_attr.h"
#include "freertos/semphr.h"

static const char *TAG = "slim";

#define SLIM_PORT     3483
#define RING_FRAMES   (1u << 17)           /* 131072 frames: 2.7 s at 48 kHz */
#define MAX_REQ       1024

/* ---------------- shared state ---------------- */
typedef enum { OUT_STOPPED, OUT_BUFFERING, OUT_WAIT_START, OUT_START_AT, OUT_RUNNING, OUT_PAUSED } out_state_t;
typedef enum { SS_IDLE, SS_CONNECTING, SS_STREAMING, SS_DONE, SS_FAILED } stream_state_t;

static rs_ringf_t s_ring;
static volatile uint32_t s_out_rate = 48000;

static struct {
    /* written by the control task, read by the others */
    volatile out_state_t out;
    volatile uint32_t start_at;            /* jiffies */
    volatile uint32_t pause_frames;        /* silence to insert (sync) */
    volatile uint32_t skip_frames;         /* input frames to drop (sync) */
    volatile uint32_t threshold_frames;    /* start when this much is buffered */
    volatile bool autostart;
    volatile bool loaded_sent;
    /* the track being played and the one queued behind it in the ring */
    volatile uint32_t cur_rate;
    volatile uint32_t next_start;          /* ring index where the next track begins */
    volatile uint32_t next_rate;
    volatile bool next_pending;
    volatile uint64_t played;              /* input frames of the current track played */
    volatile int64_t track_start_us;
    /* events for the control task */
    volatile bool ev_track_started, ev_underrun_end, ev_underrun_mid, ev_loaded;
} s_o;

static struct {
    volatile stream_state_t st;
    uint32_t ip; uint16_t port;            /* network order */
    char req[MAX_REQ]; size_t req_len;
    volatile bool wait_cont, cont;
    volatile bool resp_ready; char resp[MAX_REQ]; size_t resp_len;
    volatile bool done_event, fail_event;
    /* format: codec 'p' PCM or 'f' FLAC; for FLAC the decoder reports the PCM layout */
    volatile char codec;
    volatile bool fmt_known;
    uint32_t rate; uint8_t bytes, ch; bool big;
    volatile uint64_t bytes_rx;
    volatile bool stop;
    volatile uint32_t gen;                  /* bumps on every new stream request */
} s_s;

static int s_ctl = -1;
static volatile int s_stream_fd = -1;

static void stream_abort(void)
{
    s_s.stop = true;
    int fd = s_stream_fd;
    if (fd >= 0) shutdown(fd, SHUT_RDWR);                    /* wakes a recv() that is waiting */
}
static SemaphoreHandle_t s_tx;
static TaskHandle_t s_stream_task, s_ctl_task;
static volatile bool s_connected;
static uint32_t s_server_ip;

static uint32_t jiffies(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

/* ---------------- audio side (called from the audio task, every 5 ms) ---------------- */
/* the 1 MB ring is taken from PSRAM on first use only (Squeezebox is a fallback; memory is shared with every source) */
static bool ring_ready(void)
{
    if (s_ring.buf) return true;
    float (*b)[2] = heap_caps_malloc(RING_FRAMES * sizeof(float) * 2, MALLOC_CAP_SPIRAM);
    uint32_t frames = RING_FRAMES;
    if (!b) { b = heap_caps_malloc(RING_FRAMES / 4 * sizeof(float) * 2, MALLOC_CAP_SPIRAM); frames = RING_FRAMES / 4; }
    if (!b) { ESP_LOGE(TAG, "no memory for the music buffer"); return false; }
    s_ring.mask = frames - 1;
    s_ring.head = 0; s_ring.base = RS_HIST;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    s_ring.buf = b;
    return true;
}

static size_t render(float *lr, size_t frames)
{
    out_state_t st = s_o.out;
    if (st == OUT_STOPPED || st == OUT_PAUSED || !s_ring.buf) return 0;
    uint32_t fill = (uint32_t)rs_fillf(&s_ring);
    if (st == OUT_BUFFERING) {
        bool ready = fill >= s_o.threshold_frames || s_s.st == SS_DONE;
        if (!ready) return 0;
        if (s_o.autostart) s_o.out = st = OUT_RUNNING;
        else { if (!s_o.loaded_sent) { s_o.loaded_sent = true; s_o.ev_loaded = true; } s_o.out = OUT_WAIT_START; return 0; }
    }
    if (st == OUT_WAIT_START) return 0;
    if (st == OUT_START_AT) {
        if ((int32_t)(jiffies() - s_o.start_at) < 0) return 0;
        s_o.out = st = OUT_RUNNING;
    }
    /* sync adjustments asked by the server */
    if (s_o.pause_frames) {
        uint32_t k = s_o.pause_frames < frames ? s_o.pause_frames : (uint32_t)frames;
        s_o.pause_frames -= k;
        return 0;                                   /* silence this block */
    }
    while (s_o.skip_frames && rs_fillf(&s_ring) > RS_HIST + 1) {
        uint32_t k = s_o.skip_frames;
        uint32_t avail = rs_fillf(&s_ring) - RS_HIST - 1;
        if (k > avail) k = avail;
        s_ring.base += k; s_o.skip_frames -= k; s_o.played += k;
        if (!k) break;
    }
    /* track boundary: the next track's samples start at next_start */
    uint32_t rate = s_o.cur_rate ? s_o.cur_rate : 44100;
    uint64_t step = (uint64_t)((double)rate / s_out_rate * 4294967296.0);
    uint32_t before = s_ring.base;
    size_t got;
    if (s_o.next_pending && (int32_t)(s_o.next_start - s_ring.base) <= 0) {
        s_o.cur_rate = s_o.next_rate; s_o.next_pending = false;
        s_o.played = 0; s_o.track_start_us = esp_timer_get_time(); s_o.ev_track_started = true;
        rate = s_o.cur_rate;
        step = (uint64_t)((double)rate / s_out_rate * 4294967296.0);
    }
    got = rs_processf(&s_ring, step, lr, frames);
    if (s_o.played == 0 && got && s_o.track_start_us == 0) { s_o.track_start_us = esp_timer_get_time(); s_o.ev_track_started = true; }
    s_o.played += (uint32_t)(s_ring.base - before);
    if (got < frames) {
        if (s_s.st == SS_DONE || s_s.st == SS_FAILED || s_s.st == SS_IDLE) {
            if (!s_o.next_pending) { s_o.out = OUT_STOPPED; s_o.ev_underrun_end = true; }
        } else {
            s_o.ev_underrun_mid = true;             /* network too slow: keep going when data returns */
        }
    }
    return got;
}

/* ---------------- control connection: sending ---------------- */
static void put_be16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static void put_be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t get_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static bool send_all(int fd, const void *d, size_t n)
{
    const uint8_t *p = d;
    while (n) {
        int k = send(fd, p, n, 0);
        if (k <= 0) return false;
        p += k; n -= k;
    }
    return true;
}

static void send_msg(const char op[4], const void *body, size_t n, const void *extra, size_t en)
{
    if (s_ctl < 0) return;
    uint8_t h[8];
    memcpy(h, op, 4);
    put_be32(h + 4, n + en);
    xSemaphoreTake(s_tx, portMAX_DELAY);
    bool ok = send_all(s_ctl, h, 8) && (!n || send_all(s_ctl, body, n)) && (!en || send_all(s_ctl, extra, en));
    xSemaphoreGive(s_tx);
    if (!ok) ESP_LOGW(TAG, "send %.4s failed", op);
}

static void send_stat(const char ev[4], uint32_t server_ts)
{
    uint8_t p[53] = {0};
    memcpy(p, ev, 4);
    /* num_crlf, mas_initialized, mas_mode: 0 */
    uint32_t fill = (uint32_t)rs_fillf(&s_ring);
    put_be32(p + 7, (s_ring.mask + 1) * 8);                   /* stream buffer size, bytes */
    put_be32(p + 11, fill * 8);                               /* stream buffer fullness */
    put_be32(p + 15, (uint32_t)(s_s.bytes_rx >> 32));
    put_be32(p + 19, (uint32_t)s_s.bytes_rx);
    put_be16(p + 23, 0xFFFF);                                 /* signal strength: wired-like */
    put_be32(p + 25, jiffies());
    put_be32(p + 29, (s_ring.mask + 1) * 8);                  /* output buffer size */
    put_be32(p + 33, fill * 8);                               /* output buffer fullness */
    uint32_t rate = s_o.cur_rate ? s_o.cur_rate : 44100;
    uint32_t ms = (uint32_t)(s_o.played * 1000 / rate);
    put_be32(p + 37, ms / 1000);                              /* elapsed seconds */
    /* voltage: 0 */
    put_be32(p + 43, ms);                                     /* elapsed milliseconds */
    memcpy(p + 47, &server_ts, 4);                            /* echo in the server's own byte order */
    /* error code: 0 */
    send_msg("STAT", p, sizeof(p), NULL, 0);
}

static void send_helo(bool reconnect)
{
    uint8_t p[36] = {0};
    p[0] = 12;                                                /* device id: SqueezePlay-class player */
    p[1] = 0;
    esp_read_mac(p + 2, ESP_MAC_WIFI_STA);
    /* uuid: from the MAC so it stays the same across restarts */
    for (int i = 0; i < 16; i++) p[8 + i] = p[2 + (i % 6)] ^ (uint8_t)(0x5A + i);
    put_be16(p + 24, reconnect ? 0x4000 : 0);
    /* bytes received: 0 ; language "en" */
    p[34] = 'e'; p[35] = 'n';
    char cap[256];
    snprintf(cap, sizeof(cap),
             "Model=squeezelite,ModelName=Zumungo Streamer-Amp,Firmware=%s,AccuratePlayPoints=1,HasDigitalOut=1,"
             "MaxSampleRate=%lu,flc,pcm,wav",
             esp_app_get_description()->version, (unsigned long)(s_out_rate >= 96000 ? 96000 : 48000));
    send_msg("HELO", p, sizeof(p), cap, strlen(cap));
}

static void send_name(void)
{
    char name[48];
    zc_full_name(name, sizeof(name));
    uint8_t b[49];
    b[0] = 0;
    size_t n = strlen(name);
    memcpy(b + 1, name, n);
    b[1 + n] = 0;
    send_msg("SETD", b, n + 2, NULL, 0);
}

/* ---------------- PCM format ---------------- */
static const uint32_t k_rates[] = { 11025, 22050, 32000, 44100, 48000, 8000, 12000, 16000, 24000, 96000, 88200,
                                    176400, 192000, 352800, 384000 };

static void set_pcm(uint8_t size_c, uint8_t rate_c, uint8_t ch_c, uint8_t end_c)
{
    if (size_c == '?' || rate_c == '?') { s_s.fmt_known = false; return; }
    int ri = rate_c - '0';
    s_s.bytes = size_c - '0' + 1;
    s_s.rate = (ri >= 0 && ri < (int)(sizeof(k_rates) / sizeof(k_rates[0]))) ? k_rates[ri] : 44100;
    s_s.ch = ch_c - '0';
    s_s.big = end_c == '0';
    if (s_s.ch < 1 || s_s.ch > 2) s_s.ch = 2;
    if (s_s.bytes < 1 || s_s.bytes > 4) s_s.bytes = 2;
    s_s.fmt_known = true;
}

static void set_codec(uint8_t codec, uint8_t size_c, uint8_t rate_c, uint8_t ch_c, uint8_t end_c)
{
    s_s.codec = codec == 'f' ? 'f' : 'p';
    if (codec == 'f') { s_s.fmt_known = false; return; }            /* the FLAC stream says what it is */
    if (codec != 'p' && codec != '?') ESP_LOGW(TAG, "server sent format '%c', which this box does not play", codec);
    set_pcm(size_c, rate_c, ch_c, end_c);
}

/* ---------------- the audio stream (its own task) ---------------- */
static void flush_all(void)
{
    s_o.out = OUT_STOPPED;
    stream_abort();
    vTaskDelay(pdMS_TO_TICKS(20));                            /* let the audio task leave render() */
    s_ring.base = s_ring.head + RS_HIST; s_ring.frac = 0;
    s_o.next_pending = false;
    s_o.played = 0; s_o.track_start_us = 0;
    s_o.pause_frames = s_o.skip_frames = 0;
}

/* parse a WAV header if the body starts with one; returns bytes to skip, 0 if none, -1 if incomplete */
static int wav_header(const uint8_t *b, size_t n)
{
    if (n < 12 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) return 0;
    size_t i = 12;
    while (i + 8 <= n) {
        uint32_t len = b[i + 4] | b[i + 5] << 8 | b[i + 6] << 16 | (uint32_t)b[i + 7] << 24;
        if (!memcmp(b + i, "fmt ", 4) && i + 8 + 16 <= n) {
            s_s.ch = b[i + 10];
            s_s.rate = b[i + 12] | b[i + 13] << 8 | b[i + 14] << 16 | (uint32_t)b[i + 15] << 24;
            s_s.bytes = (b[i + 22] | b[i + 23] << 8) / 8;
            s_s.big = false;
            s_s.fmt_known = true;
        }
        if (!memcmp(b + i, "data", 4)) return (int)(i + 8);
        i += 8 + len + (len & 1);
    }
    return -1;
}

static bool ring_push(const uint8_t *d, size_t n, uint32_t gen)
{
    const size_t fb = (size_t)s_s.bytes * s_s.ch;
    size_t frames = n / fb;
    const float scale = 1.0f / 2147483648.0f;
    for (size_t f = 0; f < frames; ) {
        uint32_t used = s_ring.head - (s_ring.base - RS_HIST);
        uint32_t space = (s_ring.mask + 1) - 64 - used;
        if ((int32_t)space <= 0) {                            /* full: wait for the audio task (TCP pushes back) */
            if (s_s.stop || s_s.gen != gen) return false;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        size_t k = frames - f < space ? frames - f : space;
        uint32_t h = s_ring.head;
        for (size_t i = 0; i < k; i++, f++) {
            const uint8_t *p = d + f * fb;
            float v[2] = { 0, 0 };
            for (int c = 0; c < s_s.ch; c++, p += s_s.bytes) {
                int32_t s = 0;
                switch (s_s.bytes) {
                case 1: s = (int32_t)((uint32_t)(p[0] ^ 0x80) << 24); break;          /* 8-bit wav is unsigned */
                case 2: s = s_s.big ? (int32_t)((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16) : (int32_t)((uint32_t)p[1] << 24 | (uint32_t)p[0] << 16); break;
                case 3: s = s_s.big ? (int32_t)((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8)
                                    : (int32_t)((uint32_t)p[2] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 8); break;
                default: s = s_s.big ? (int32_t)((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3])
                                     : (int32_t)((uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]); break;
                }
                v[c] = s * scale;
            }
            if (s_s.ch == 1) v[1] = v[0];
            float *dst = s_ring.buf[(h + i) & s_ring.mask];
            dst[0] = v[0]; dst[1] = v[1];
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        s_ring.head = h + k;
    }
    return true;
}

/* where this track's samples begin, and at which rate they play */
static void track_begins(const char *what)
{
    out_state_t o = s_o.out;
    bool playing = (o == OUT_RUNNING || o == OUT_PAUSED || o == OUT_START_AT || o == OUT_WAIT_START) &&
                   rs_fillf(&s_ring) > RS_HIST;
    if (!playing) {
        s_o.cur_rate = s_s.rate; s_o.next_pending = false;
    } else {
        /* queued behind a playing track (gapless). A different rate starts when the ring reaches it. */
        s_o.next_start = s_ring.head; s_o.next_rate = s_s.rate; s_o.next_pending = true;
    }
    ESP_LOGI(TAG, "stream: %s %lu Hz, %u bit, %u ch", what, (unsigned long)s_s.rate, s_s.bytes * 8, s_s.ch);
}

/* FLAC: decode what arrived and push the PCM into the ring. Output is little-endian,
   16-bit or packed 24-bit (checked in the ESP32 emulator with real FLAC files). */
static uint8_t *s_dec_out;
static uint32_t s_dec_cap;
static bool flac_feed(esp_audio_simple_dec_handle_t dec, uint8_t *d, size_t n, bool eos, uint32_t gen, bool *first)
{
    if (!s_dec_out) {                                         /* the decoder needs a real buffer to start with */
        s_dec_cap = 32768;
        s_dec_out = heap_caps_malloc(s_dec_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_dec_out) { s_dec_cap = 0; ESP_LOGE(TAG, "no memory for decoded audio"); return false; }
    }
    esp_audio_simple_dec_raw_t raw = { .buffer = d, .len = (uint32_t)n, .eos = eos };
    for (int guard = 0; guard < 64; guard++) {
        esp_audio_simple_dec_out_t out = { .buffer = s_dec_out, .len = s_dec_cap };
        esp_audio_err_t e = esp_audio_simple_dec_process(dec, &raw, &out);
        if (e == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            uint8_t *nb = heap_caps_realloc(s_dec_out, out.needed_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!nb) { ESP_LOGE(TAG, "no memory for decoded audio"); return false; }
            s_dec_out = nb; s_dec_cap = out.needed_size;
            continue;
        }
        if (e != ESP_AUDIO_ERR_OK && !raw.consumed && !out.decoded_size) {
            if (*first) { ESP_LOGW(TAG, "FLAC stream could not be decoded (%d)", e); return false; }
            return true;                                      /* damaged frame mid-stream: wait for more */
        }
        if (out.decoded_size) {
            if (*first) {
                esp_audio_simple_dec_info_t info;
                if (esp_audio_simple_dec_get_info(dec, &info) != ESP_AUDIO_ERR_OK || !info.sample_rate ||
                    (info.bits_per_sample != 16 && info.bits_per_sample != 24 && info.bits_per_sample != 32) ||
                    info.channel < 1 || info.channel > 2) {
                    ESP_LOGW(TAG, "FLAC stream has a layout this box does not play");
                    return false;
                }
                s_s.rate = info.sample_rate; s_s.bytes = info.bits_per_sample / 8; s_s.ch = info.channel;
                s_s.big = false; s_s.fmt_known = true;
                *first = false;
                track_begins("FLAC");
            }
            size_t fb = (size_t)s_s.bytes * s_s.ch;
            if (!ring_push(s_dec_out, out.decoded_size / fb * fb, gen)) return false;
        }
        if (!raw.consumed && !out.decoded_size) break;
        raw.buffer += raw.consumed; raw.len -= raw.consumed; raw.consumed = 0;
        if (!raw.len && !eos) break;
        if (!raw.len && eos && !out.decoded_size) break;
    }
    return true;
}

static void stream_task(void *arg)
{
    static EXT_RAM_BSS_ATTR uint8_t buf[8192];
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint32_t gen = s_s.gen;
        s_s.stop = false;
        s_s.bytes_rx = 0;
        if (!ring_ready()) { s_s.st = SS_FAILED; s_s.fail_event = true; continue; }
        int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = s_s.port, .sin_addr.s_addr = s_s.ip };
        struct timeval tv = { .tv_sec = 10 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        int rcvbuf = 64 * 1024;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        s_stream_fd = fd;
        if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) || !send_all(fd, s_s.req, s_s.req_len)) {
            ESP_LOGW(TAG, "could not open the music stream");
            s_stream_fd = -1;
            if (fd >= 0) close(fd);
            s_s.st = SS_FAILED; s_s.fail_event = true;
            continue;
        }
        /* response headers */
        size_t hn = 0; bool hdr_done = false;
        while (!hdr_done && hn < sizeof(s_s.resp) - 1) {
            int k = recv(fd, s_s.resp + hn, 1, 0);
            if (k <= 0) break;
            hn++;
            if (hn >= 4 && !memcmp(s_s.resp + hn - 4, "\r\n\r\n", 4)) hdr_done = true;
        }
        if (!hdr_done || s_s.gen != gen) {
            s_stream_fd = -1;
            close(fd);
            if (s_s.gen == gen) { s_s.st = SS_FAILED; s_s.fail_event = true; }
            continue;
        }
        s_s.resp_len = hn; s_s.resp_ready = true;
        {
            s_s.resp[hn] = 0;
            char *eol = strstr(s_s.resp, "\r\n");
            ESP_LOGI(TAG, "stream reply: %.*s%s", eol ? (int)(eol - s_s.resp) : 40, s_s.resp,
                     strcasestr(s_s.resp, "chunked") ? " (chunked: not supported)" : "");
        }
        if (s_ctl_task) xTaskNotifyGive(s_ctl_task);
        /* wait for "cont" (and "codc") from the server before reading the body */
        for (int i = 0; s_s.wait_cont && !s_s.cont && i < 1000 && s_s.gen == gen && !s_s.stop; i++) vTaskDelay(pdMS_TO_TICKS(10));
        int64_t t0 = esp_timer_get_time();
        bool first = true;
        size_t carry_n = 0;
        bool ok = true;
        const bool flac = s_s.codec == 'f';
        esp_audio_simple_dec_handle_t dec = NULL;
        if (flac) {
            esp_audio_simple_dec_cfg_t cfg = { .dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC };
            if (esp_audio_simple_dec_open(&cfg, &dec) != ESP_AUDIO_ERR_OK) { ESP_LOGE(TAG, "FLAC decoder did not open"); dec = NULL; ok = false; }
        }
        while (ok && s_s.gen == gen && !s_s.stop) {
            int k = recv(fd, buf + carry_n, sizeof(buf) - carry_n, 0);
            if (k < 0) { ok = false; break; }
            if (k == 0) {
                if (flac) ok = flac_feed(dec, buf, 0, true, gen, &first);   /* flush the last frame */
                break;
            }
            s_s.bytes_rx += k;
            if (flac) {
                if (!flac_feed(dec, buf, (size_t)k, false, gen, &first)) { ok = false; break; }
                continue;
            }
            size_t n = carry_n + k;
            size_t off = 0;
            if (first) {
                int w = wav_header(buf, n);
                if (w < 0 && n < sizeof(buf) - 256) { carry_n = n; continue; }   /* need more of the header */
                if (w > 0) off = w;
                first = false;
                if (!s_s.fmt_known) { ESP_LOGW(TAG, "stream format unknown"); ok = false; break; }
                track_begins(w > 0 ? "PCM (wav)" : "PCM");
            }
            size_t fb = (size_t)s_s.bytes * s_s.ch;
            size_t usable = (n - off) / fb * fb;
            if (!ring_push(buf + off, usable, gen)) { ok = false; break; }
            carry_n = n - off - usable;
            memmove(buf, buf + off + usable, carry_n);
        }
        if (dec) esp_audio_simple_dec_close(dec);
        s_stream_fd = -1;
        close(fd);
        if (s_s.gen != gen) continue;
        if (!s_s.stop) {
            ESP_LOGI(TAG, "stream %s after %.1f s, %llu kB", ok ? "complete" : "ended early",
                     (esp_timer_get_time() - t0) / 1e6, (unsigned long long)(s_s.bytes_rx / 1024));
            s_s.st = SS_DONE; s_s.done_event = true;
            if (s_ctl_task) xTaskNotifyGive(s_ctl_task);
        } else {
            s_s.st = SS_IDLE;
        }
    }
}

/* ---------------- control: handling the server's commands ---------------- */
static void on_strm(const uint8_t *p, size_t n)
{
    if (n < 24) return;
    char cmd = p[0];
    uint32_t replay_gain = get_be32(p + 14);                  /* reused as interval / jiffies by some commands */
    switch (cmd) {
    case 't': {                                               /* heartbeat: echo the server's timestamp */
        uint32_t ts; memcpy(&ts, p + 14, 4);
        send_stat("STMt", ts);
        break;
    }
    case 'q':                                                 /* stop */
        s_s.gen++; flush_all(); s_s.st = SS_IDLE;
        send_stat("STMf", 0);
        break;
    case 'f':                                                 /* flush */
        s_s.gen++; flush_all(); s_s.st = SS_IDLE;
        send_stat("STMf", 0);
        break;
    case 'p':                                                 /* pause now, or pause for N ms (sync) */
        if (replay_gain) s_o.pause_frames = (uint32_t)((uint64_t)replay_gain * s_out_rate / 1000);
        else { s_o.out = OUT_PAUSED; send_stat("STMp", 0); }
        break;
    case 'a':                                                 /* skip ahead N ms (sync) */
        s_o.skip_frames = (uint32_t)((uint64_t)replay_gain * (s_o.cur_rate ? s_o.cur_rate : 44100) / 1000);
        break;
    case 'u':                                                 /* unpause, now or at a given jiffies */
        if (replay_gain) { s_o.start_at = replay_gain; s_o.out = OUT_START_AT; }
        else s_o.out = OUT_RUNNING;
        send_stat("STMr", 0);
        break;
    case 's': {                                               /* start a stream */
        uint8_t autostart = p[1] - '0';
        set_codec(p[2], p[3], p[4], p[5], p[6]);
        uint8_t threshold_kb = p[7];
        uint8_t out_threshold = p[12];                        /* tenths of a second */
        uint16_t port; memcpy(&port, p + 18, 2);
        uint32_t ip; memcpy(&ip, p + 20, 4);
        s_s.gen++;
        stream_abort();                                       /* ends any stream still being read */
        vTaskDelay(pdMS_TO_TICKS(20));
        s_s.ip = ip ? ip : s_server_ip;
        s_s.port = port ? port : htons(9000);
        s_s.req_len = n - 24 < MAX_REQ ? n - 24 : MAX_REQ;
        memcpy(s_s.req, p + 24, s_s.req_len);
        s_s.wait_cont = autostart >= 2;
        s_s.cont = false;
        s_s.resp_ready = s_s.done_event = s_s.fail_event = false;
        s_s.st = SS_CONNECTING;
        bool queued = s_o.out == OUT_RUNNING || s_o.out == OUT_PAUSED || s_o.out == OUT_START_AT;
        if (!queued) {
            uint32_t rate = s_s.fmt_known ? s_s.rate : 44100;
            uint32_t th = out_threshold ? out_threshold * rate / 10 : rate / 2;
            uint32_t th_kb = threshold_kb * 1024u / 4;       /* ~frames for 16-bit stereo */
            if (th_kb > th) th = th_kb;
            if (th > (s_ring.mask + 1) / 2) th = (s_ring.mask + 1) / 2;
            s_o.threshold_frames = th;
            s_o.autostart = (autostart & 1) != 0;
            s_o.loaded_sent = false;
            s_o.played = 0; s_o.track_start_us = 0;
            s_o.out = OUT_BUFFERING;
        }
        send_stat("STMf", 0);
        xTaskNotifyGive(s_stream_task);
        send_stat("STMc", 0);
        ESP_LOGI(TAG, "play request (%s, autostart %u)", queued ? "queued" : "now", autostart);
        break;
    }
    default:
        break;
    }
}

/* MA's SqueezePlay volume curve, inverted: the box shows the same 0-100 as Music Assistant */
static int gain_to_pct(uint32_t g)
{
    if (!g) return 0;
    float db = 20.0f * log10f(g / 65536.0f);
    float v = db >= -37.0f ? 100.0f + db * 75.0f / 37.0f : (db + 74.0f) * 25.0f / 37.0f;
    int pct = (int)lroundf(v);
    return pct < 0 ? 0 : pct > 100 ? 100 : pct;
}

static void on_frame(const char *op, const uint8_t *p, size_t n)
{
    if (!memcmp(op, "strm", 4)) on_strm(p, n);
    else if (!memcmp(op, "audg", 4) && n >= 18) {
        uint8_t adjust = p[8];
        uint32_t gl = get_be32(p + 10);
        if (adjust) {
            int pct = gain_to_pct(gl);
            if (pct != audio_get_volume()) { audio_set_volume(pct); net_volume_changed(); }
        }
    } else if (!memcmp(op, "setd", 4) && n >= 1) {
        if (p[0] == 0) send_name();                           /* name request (the box keeps its own name) */
    } else if (!memcmp(op, "cont", 4)) {
        s_s.cont = true;
    } else if (!memcmp(op, "codc", 4) && n >= 5) {
        set_codec(p[0], p[1], p[2], p[3], p[4]);
    } else if (!memcmp(op, "aude", 4)) {
        /* power: the server stops the stream itself */
    }
}

/* ---------------- control connection ---------------- */
static uint32_t discover(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return 0;
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
    struct timeval tv = { .tv_sec = 2 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in d = { .sin_family = AF_INET, .sin_port = htons(SLIM_PORT), .sin_addr.s_addr = htonl(INADDR_BROADCAST) };
    uint32_t ip = 0;
    for (int i = 0; i < 3 && !ip; i++) {
        sendto(fd, "e", 1, 0, (struct sockaddr *)&d, sizeof(d));
        uint8_t b[256]; struct sockaddr_in from; socklen_t fl = sizeof(from);
        int k = recvfrom(fd, b, sizeof(b), 0, (struct sockaddr *)&from, &fl);
        if (k > 0 && (b[0] == 'E' || b[0] == 'D')) ip = from.sin_addr.s_addr;
    }
    close(fd);
    return ip;
}

static uint32_t home_server_ip(void)
{
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) return 0;
    zc_settings_get(c);
    char host[96] = "";
    const char *h = strstr(c->mqtt_uri, "://");
    strlcpy(host, h ? h + 3 : c->mqtt_uri, sizeof(host));
    free(c);
    char *colon = strchr(host, ':'); if (colon) *colon = 0;
    char *slash = strchr(host, '/'); if (slash) *slash = 0;
    if (!host[0]) return 0;
    struct addrinfo *res = NULL, hints = { .ai_family = AF_INET };
    if (getaddrinfo(host, NULL, &hints, &res) || !res) return 0;
    uint32_t ip = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);
    return ip;
}

static void ctl_task(void *arg)
{
    bool reconnect = false;
    for (;;) {
        while (zc_wifi_state() != ZC_WIFI_CONNECTED) vTaskDelay(pdMS_TO_TICKS(1000));
        /* Sendspin first: Music Assistant finds the box over mDNS and connects within seconds.
           Squeezebox is the fallback for servers without Sendspin. */
        for (int i = 0; i < 30 && !spin_connected(); i++) vTaskDelay(pdMS_TO_TICKS(1000));
        if (spin_connected()) { while (spin_connected()) vTaskDelay(pdMS_TO_TICKS(2000)); continue; }
        uint32_t ip = discover();
        if (!ip) ip = home_server_ip();
        if (!ip) { vTaskDelay(pdMS_TO_TICKS(10000)); continue; }
        s_server_ip = ip;
        int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(SLIM_PORT), .sin_addr.s_addr = ip };
        struct timeval tv = { .tv_sec = 5 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int nd = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
        if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a))) {
            if (fd >= 0) close(fd);
            vTaskDelay(pdMS_TO_TICKS(10000));
            continue;
        }
        char ips[16]; inet_ntoa_r(a.sin_addr, ips, sizeof(ips));
        ESP_LOGI(TAG, "connected to the music server %s", ips);
        s_ctl = fd;
        s_connected = true;
        send_helo(reconnect);
        reconnect = true;
        zc_notify();

        uint8_t hdr[2]; static EXT_RAM_BSS_ATTR uint8_t body[4096];
        int64_t last_rx = esp_timer_get_time(), last_t = 0;
        for (;;) {
            fd_set rf; FD_ZERO(&rf); FD_SET(fd, &rf);
            struct timeval to = { .tv_sec = 0, .tv_usec = 100000 };
            int r = select(fd + 1, &rf, NULL, NULL, &to);
            if (r < 0) break;
            if (r > 0) {
                if (recv(fd, hdr, 2, MSG_WAITALL) != 2) break;
                size_t len = hdr[0] << 8 | hdr[1];
                if (len < 4 || len > sizeof(body)) break;
                if (recv(fd, body, len, MSG_WAITALL) != (int)len) break;
                last_rx = esp_timer_get_time();
                on_frame((const char *)body, body + 4, len - 4);
            }
            int64_t now = esp_timer_get_time();
            if (now - last_rx > 35000000) { ESP_LOGW(TAG, "music server silent: reconnecting"); break; }
            if (spin_connected()) { ESP_LOGI(TAG, "music server uses Sendspin now: leaving Squeezebox"); break; }
            /* events from the stream and the audio side */
            if (s_s.resp_ready) { s_s.resp_ready = false; send_msg("RESP", s_s.resp, s_s.resp_len, NULL, 0); }
            if (s_o.ev_track_started) {
                s_o.ev_track_started = false;
                send_stat("STMs", 0);
                zc_radio_stop();                              /* the most recently started source wins */
                dlna_yield(true);
                bt_status_t b; btlink_get(&b);
                if (b.streaming) btlink_cmd(ZL_CMD_PAUSE);
                zc_notify();
            }
            if (s_o.ev_loaded) { s_o.ev_loaded = false; send_stat("STMl", 0); }
            if (s_s.done_event) { s_s.done_event = false; send_stat("STMd", 0); }
            if (s_s.fail_event) { s_s.fail_event = false; send_stat("STMn", 0); }
            if (s_o.ev_underrun_end) { s_o.ev_underrun_end = false; send_stat("STMu", 0); zc_notify(); }
            if (s_o.ev_underrun_mid) { s_o.ev_underrun_mid = false; if (s_o.out == OUT_RUNNING) send_stat("STMo", 0); }
            if (s_o.out == OUT_RUNNING && now - last_t > 1000000) { last_t = now; send_stat("STMt", 0); }
        }
        xSemaphoreTake(s_tx, portMAX_DELAY);
        s_ctl = -1;
        xSemaphoreGive(s_tx);
        close(fd);
        s_connected = false;
        s_s.gen++; flush_all(); s_s.st = SS_IDLE;
        zc_notify();
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

/* ---------------- public ---------------- */
bool slim_playing(void) { return s_o.out == OUT_RUNNING || s_o.out == OUT_START_AT || s_o.out == OUT_BUFFERING; }
bool slim_connected(void) { return s_connected; }

/* the wall keys and the box's own sources: pause the server's music locally and tell it */
void slim_pause(void)
{
    if (s_o.out == OUT_RUNNING) { s_o.out = OUT_PAUSED; send_stat("STMp", 0); }
}

esp_err_t slim_init(uint32_t out_rate)
{
    s_out_rate = out_rate;
    s_ring.mask = RING_FRAMES - 1;                  /* the buffer itself comes with the first stream */
    s_ring.head = 0; s_ring.base = RS_HIST;
    s_tx = xSemaphoreCreateMutex();
    rs_init();
    audio_add_source(render);
    /* stacks in PSRAM (neither task writes flash): internal RAM is kept for Wi-Fi, TLS and DMA */
    xTaskCreatePinnedToCoreWithCaps(stream_task, "slim_rx", 6144, NULL, 8, &s_stream_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    xTaskCreatePinnedToCoreWithCaps(ctl_task, "slim", 6144, NULL, 7, &s_ctl_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return ESP_OK;
}
