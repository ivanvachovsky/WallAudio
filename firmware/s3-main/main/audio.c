/*
 * Audio core for bring-up. I2S1 runs full duplex as clock master: TX -> PCM5102A, RX <- Bluetooth ESP32
 * (an I2S slave on the same BCK/WS, so its samples arrive already at our rate). The clocks run all the
 * time, even when nothing plays, because the Bluetooth chip depends on them.
 * Frame: Philips I2S, stereo, 32-bit slots (24-bit DAC data MSB-aligned). Block: 5 ms.
 */
#include <math.h>
#include <string.h>
#include "zamp.h"
#include "board.h"
#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "eq.h"
#include "level_core.h"
#include "esp_timer.h"

static const char *TAG = "audio";
static i2s_chan_handle_t s_tx, s_rx;
static uint32_t s_rate;
static volatile int s_vol_pct = 25;
static volatile bool s_mute;
static volatile int s_balance;              /* -100 left only .. +100 right only */
static volatile bool s_bt_on;
static uint32_t s_bt_raw[8];
static volatile float s_tone_hz, s_tone_amp;
static volatile float s_out_peak, s_bt_peak, s_src_peak;
static volatile float s_src_lv[4];          /* before volume: mean-square L, R, peak L, R (linear) */
/* EQ: designed outside the audio task (it takes a few ms), handed over at the next block */
static eq_design_t s_eq, s_eq_next;
static volatile bool s_eq_pending;
static int8_t s_eq_db[EQ_BANDS];
static portMUX_TYPE s_eq_mux = portMUX_INITIALIZER_UNLOCKED;
/* limiter: the amplifier clips above s_ceiling (from the supply voltage); see limit_block() */
static volatile float s_ceiling = 0.60f;
static volatile float s_lim_now = 1.0f, s_lim_min = 1.0f;
static volatile uint32_t s_lim_ms;
static int32_t *volatile s_cap;             /* diagnostics: copy of what goes to the DAC */
static volatile size_t s_cap_n, s_cap_at;
static size_t (*volatile s_solo)(float *, size_t);
static volatile audio_src_fn s_voice;
static volatile float s_duck = 1.0f;
#define MAX_SRC 8
static volatile audio_src_fn s_src[MAX_SRC];
void audio_add_source(audio_src_fn fn) { for (int i = 0; i < MAX_SRC; i++) if (!s_src[i]) { s_src[i] = fn; return; } }

/* input level (level.c): the preamplifier's trim, before EQ, needles and volume */
static lvc_t s_lvc, s_lvc_new;
static volatile bool s_lvc_pending, s_lv_auto = true;
static volatile float s_lv_trim_db, s_lv_now_db, s_lv_loud = -99, s_lv_heard;
static volatile bool s_lv_locked;
bool audio_level_locked(void) { return s_lv_locked; }
void audio_level_source(bool known, float lufs) { s_lvc_pending = false; __sync_synchronize(); s_lvc_new.t = known; s_lvc_new.e = lufs; __sync_synchronize(); s_lvc_pending = true; }
void audio_level_mode(bool automatic, float trim_db) { s_lv_trim_db = trim_db; s_lv_auto = automatic; }
void audio_level_get(float *gain_db, float *lufs, float *heard_s) { *gain_db = s_lv_now_db; *lufs = s_lv_loud; *heard_s = s_lv_heard; }

#define BLOCK_MS 5

static float vol_to_gain(int pct, bool mute)
{
    if (mute || pct <= 0) return 0.0f;
    if (pct > 100) pct = 100;
    float db = 60.0f * (pct / 100.0f - 1.0f);     /* 100 % = 0 dB, 50 % = -30 dB, 1 % ~ -59 dB */
    return powf(10.0f, db / 20.0f);
}

/* Peak limiter with one block (5 ms) of look-ahead. The block going out now was held back; its gain moves in a
   straight line to a value that is safe for it and for the next one, so nothing ever passes the ceiling and
   there is no hard clipping. Let go slowly (about 0.2 s) so it does not pump. */
static void limit_block(const float *next, const float *cur, float *g, float *need_cur, size_t frames, int32_t *tx)
{
    float pk = 0;
    for (size_t i = 0; i < frames * 2; i++) { float a = fabsf(next[i]); if (a > pk) pk = a; }
    const float c = s_ceiling;
    float need_next = pk > c ? c / pk : 1.0f;
    float g1 = *g + (1.0f - *g) * 0.025f;
    if (g1 > *need_cur) g1 = *need_cur;
    if (g1 > need_next) g1 = need_next;
    const float st = (g1 - *g) / frames;
    float gg = *g;
    for (size_t i = 0; i < frames; i++) {
        gg += st;
        for (int k = 0; k < 2; k++) {
            float v = cur[2 * i + k] * gg;
            if (v > 0.999f) v = 0.999f; else if (v < -0.999f) v = -0.999f;
            tx[2 * i + k] = (int32_t)(v * 2147483648.0f);
        }
    }
    if (g1 < 0.98f) s_lim_ms += BLOCK_MS;
    if (g1 < s_lim_min) s_lim_min = g1;
    s_lim_now = g1;
    *g = g1; *need_cur = need_next;
}

static void audio_task(void *arg)
{
    const size_t frames = s_rate * BLOCK_MS / 1000;
    int32_t *rx = heap_caps_malloc(frames * 2 * sizeof(int32_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    int32_t *tx = heap_caps_malloc(frames * 2 * sizeof(int32_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    float *net = heap_caps_malloc(frames * 2 * sizeof(float), MALLOC_CAP_INTERNAL);
    float *tmp = heap_caps_malloc(frames * 2 * sizeof(float), MALLOC_CAP_INTERNAL);
    float *mix = heap_caps_malloc(frames * 2 * sizeof(float), MALLOC_CAP_INTERNAL);
    float *held = heap_caps_calloc(frames * 2, sizeof(float), MALLOC_CAP_INTERNAL);
    float lim_g = 1.0f, lim_need = 1.0f;
    static eq_state_t eqs[EQ_BANDS];
    float gain = 0.0f, phase = 0.0f, out_pk = 0, bt_pk = 0, src_pk = 0;
    int pk_blocks = 0;
    float lv_sq[2] = { 0, 0 }, lv_pk[2] = { 0, 0 };
    float bal_l = 1.0f, bal_r = 1.0f, duck = 1.0f, pre = 1.0f;
    for (;;) {
        size_t got = 0;
        if (i2s_channel_read(s_rx, rx, frames * 2 * sizeof(int32_t), &got, pdMS_TO_TICKS(100)) != ESP_OK) {
            memset(rx, 0, frames * 2 * sizeof(int32_t));
        }
        if (s_eq_pending) {                                /* new EQ curve: swap the filters, keep their state */
            taskENTER_CRITICAL(&s_eq_mux);
            bool was_bypass = s_eq.bypass;
            s_eq = s_eq_next;
            s_eq_pending = false;
            taskEXIT_CRITICAL(&s_eq_mux);
            if (was_bypass) memset(eqs, 0, sizeof(eqs));
        }
        float target = vol_to_gain(s_vol_pct, s_mute);
        /* an EQ boost must never clip: near full volume, hold the volume down by the curve's peak */
        if (target * s_eq.peak > 1.0f) target = 1.0f / s_eq.peak;
        /* balance: the far side is turned down, the near side stays at full level */
        const int b = s_balance;
        const float bl_t = b > 0 ? 1.0f - b / 100.0f : 1.0f;
        const float br_t = b < 0 ? 1.0f + b / 100.0f : 1.0f;
        const float bl_step = (bl_t - bal_l) / frames, br_step = (br_t - bal_r) / frames;   /* ramped like the volume */
        const float step = (target - gain) / frames;      /* linear ramp across the block: no zipper noise */
        const float tone_amp = s_tone_amp, dphi = 2.0f * (float)M_PI * s_tone_hz / s_rate;
        size_t (*solo)(float *, size_t) = s_solo;      /* the others keep running, unheard */
        const bool bt = s_bt_on && !solo;
        if (bt) memcpy(s_bt_raw, rx, sizeof(s_bt_raw));
        /* network sources (music server, internet radio), already resampled to our rate */
        size_t net_n = 0;
        for (int k = 0; k < MAX_SRC; k++) {
            audio_src_fn f = s_src[k];
            if (!f) continue;
            size_t n = f(tmp, frames);
            if (!n || solo) continue;
            if (!net_n) { memcpy(net, tmp, n * 2 * sizeof(float)); net_n = n; }
            else { for (size_t i = 0; i < n * 2; i++) net[i] += tmp[i]; if (n > net_n) { for (size_t i = net_n * 2; i < n * 2; i++) net[i] = tmp[i]; net_n = n; } }
        }
        if (solo) net_n = solo(net, frames);
        audio_src_fn vf = s_voice;
        const size_t vn = vf ? vf(tmp, frames) : 0;
        /* down in about 0.1 s, back up in about 0.6 s */
        const float dg = s_duck, duck_to = duck + (dg - duck) * (dg < duck ? 0.12f : 0.02f), dk_step = (duck_to - duck) / frames;
        if (s_lvc_pending) { s_lvc_pending = false; lvc_start(&s_lvc, s_lvc_new.t > 0, s_lvc_new.e); s_lv_heard = 0; }
        for (size_t i = 0; i < frames; i++) {
            float l = 0, r = 0;
            if (bt) {
                l = rx[2 * i] / 2147483648.0f;
                r = rx[2 * i + 1] / 2147483648.0f;
                float a = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r);
                if (a > bt_pk) bt_pk = a;
            }
            if (i < net_n) { l += net[2 * i]; r += net[2 * i + 1]; }
            mix[2 * i] = l; mix[2 * i + 1] = r;
        }
        if (!solo && lvc_feed(&s_lvc, mix, frames)) { s_lv_loud = lvc_loudness(&s_lvc); s_lv_heard = s_lvc.t; s_lv_locked = s_lvc.locked; }
        const float lv_db = solo ? 0 : s_lv_auto ? s_lvc.gain_db : s_lv_trim_db;
        if (fabsf(lv_db - s_lv_now_db) > 0.001f) s_lv_now_db += fabsf(lv_db - s_lv_now_db) < 0.1f ? lv_db - s_lv_now_db : lv_db > s_lv_now_db ? 0.1f : -0.1f;   /* a jump takes 0.3 s */
        const float pre_to = s_lv_now_db == 0 ? 1.0f : powf(10.0f, s_lv_now_db / 20.0f), pre_step = (pre_to - pre) / frames;
        for (size_t i = 0; i < frames; i++) {
            pre += pre_step;
            duck += dk_step;
            float l = mix[2 * i] * pre * duck, r = mix[2 * i + 1] * pre * duck;
            if (i < vn) { l += tmp[2 * i]; r += tmp[2 * i + 1]; }
            if (tone_amp > 0) {
                float s = tone_amp * sinf(phase);
                phase += dphi;
                if (phase > 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;
                l += s; r += s;
            }
            mix[2 * i] = l; mix[2 * i + 1] = r;
        }
        pre = pre_to;
        eq_process(&s_eq, eqs, mix, frames);
        for (size_t i = 0; i < frames; i++) {
            float l = mix[2 * i], r = mix[2 * i + 1];
            { float al = fabsf(l), ar = fabsf(r);                                       /* before volume */
              float a = al > ar ? al : ar; if (a > src_pk) src_pk = a;
              if (al > lv_pk[0]) { lv_pk[0] = al; }
              if (ar > lv_pk[1]) { lv_pk[1] = ar; }
              lv_sq[0] += l * l; lv_sq[1] += r * r; }
            gain += step; bal_l += bl_step; bal_r += br_step;
            l *= gain * bal_l; r *= gain * bal_r;
            float a = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r);
            if (a > out_pk) out_pk = a;
            mix[2 * i] = l; mix[2 * i + 1] = r;
        }
        limit_block(mix, held, &lim_g, &lim_need, frames, tx);
        { float *t = held; held = mix; mix = t; }
        { int32_t *cap = s_cap; size_t at = s_cap_at;
          if (cap && at < s_cap_n) {
              size_t n = s_cap_n - at < frames ? s_cap_n - at : frames;
              memcpy(cap + 2 * at, tx, n * 2 * sizeof(int32_t));
              s_cap_at = at + n;
          } }
        gain = target; bal_l = bl_t; bal_r = br_t;
        duck = fabsf(dg - duck_to) < 1e-4f ? dg : duck_to;
        size_t wr;
        i2s_channel_write(s_tx, tx, frames * 2 * sizeof(int32_t), &wr, pdMS_TO_TICKS(100));
        if (++pk_blocks >= 100 / BLOCK_MS) {
            s_out_peak = out_pk; s_bt_peak = bt_pk; s_src_peak = src_pk;
            float nfr = (float)(frames * pk_blocks);
            s_src_lv[0] = lv_sq[0] / nfr; s_src_lv[1] = lv_sq[1] / nfr;
            s_src_lv[2] = lv_pk[0]; s_src_lv[3] = lv_pk[1];
            lv_sq[0] = lv_sq[1] = lv_pk[0] = lv_pk[1] = 0;
            out_pk = bt_pk = src_pk = 0; pk_blocks = 0;
        }
    }
}

esp_err_t audio_init(uint32_t rate)
{
    s_rate = rate;
    lvc_init(&s_lvc, (float)rate);
    eq_design(&s_eq, s_eq_db, (float)rate);         /* bands remembered from the settings, if any */
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    cc.dma_desc_num = 6;
    cc.dma_frame_num = rate * BLOCK_MS / 1000;
    cc.auto_clear_after_cb = true;                  /* underrun = silence, never a repeated buffer */
    ESP_RETURN_ON_ERROR(i2s_new_channel(&cc, &s_tx, &s_rx), TAG, "channel");
    i2s_std_config_t sc = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,                 /* PCM5102A makes its own clock from BCK */
            .bclk = PIN_I2S_BCK,
            .ws = PIN_I2S_WS,
            .dout = PIN_I2S_DOUT,
            .din = PIN_I2S_DIN_BT,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &sc), TAG, "tx std");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx, &sc), TAG, "rx std");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "tx en");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx), TAG, "rx en");
    xTaskCreatePinnedToCore(audio_task, "audio", 4096, NULL, 22, NULL, 1);
    ESP_LOGI(TAG, "I2S1 running at %lu Hz, 32-bit stereo", (unsigned long)rate);
    return ESP_OK;
}

uint32_t audio_rate(void) { return s_rate; }
static volatile int s_max_pct = 100;
void audio_set_max_volume(int pct) { s_max_pct = pct < 10 ? 10 : pct > 100 ? 100 : pct; if (s_vol_pct > s_max_pct) s_vol_pct = s_max_pct; }
void audio_set_volume(int pct) { s_vol_pct = pct < 0 ? 0 : pct > s_max_pct ? s_max_pct : pct; }
int  audio_get_volume(void) { return s_vol_pct; }
void audio_set_mute(bool m) { s_mute = m; }
int  audio_get_balance(void) { return s_balance; }
void audio_set_balance(int b) { s_balance = b < -100 ? -100 : b > 100 ? 100 : b; }
bool audio_get_mute(void) { return s_mute; }
void audio_bt_enable(bool on) { s_bt_on = on; }

/* Takes effect at the next 5 ms block. Before audio_init the bands are only remembered. */
void audio_set_eq(const int8_t db[EQ_BANDS])
{
    static bool designed;
    if (designed && !memcmp(s_eq_db, db, EQ_BANDS)) return;   /* settings saved for another reason */
    memcpy(s_eq_db, db, EQ_BANDS);
    if (!s_rate) return;
    designed = true;
    eq_design_t d;
    int64_t t0 = esp_timer_get_time();
    eq_design(&d, db, (float)s_rate);
    int64_t us = esp_timer_get_time() - t0;
    taskENTER_CRITICAL(&s_eq_mux);
    s_eq_next = d;
    s_eq_pending = true;
    taskEXIT_CRITICAL(&s_eq_mux);
    ESP_LOGI(TAG, "EQ %s, peak %+.1f dB (designed in %lld ms)", d.bypass ? "flat" : "on", 20.0f * log10f(d.peak), us / 1000);
}
void audio_set_ceiling(float c) { s_ceiling = c < 0.1f ? 0.1f : c > 0.98f ? 0.98f : c; }
void audio_limit_get(audio_limit_t *o)
{
    o->ceiling_db = 20.0f * log10f(s_ceiling);
    o->now_db = 20.0f * log10f(s_lim_now);
    o->max_db = 20.0f * log10f(s_lim_min); s_lim_min = 1.0f;
    o->limited_ms = s_lim_ms; s_lim_ms = 0;
}
void audio_capture(int32_t *lr, size_t frames)
{
    s_cap = NULL;
    vTaskDelay(pdMS_TO_TICKS(15));                 /* the audio task is past its copy */
    s_cap_at = 0; s_cap_n = frames;
    s_cap = lr;
}
float audio_volume_gain(int pct) { return vol_to_gain(pct, false); }
void audio_set_voice(audio_src_fn fn) { s_voice = fn; }
void audio_duck(float g) { s_duck = g; }
void audio_solo(size_t (*fn)(float *, size_t)) { s_solo = fn; }
bool audio_capturing(void) { return s_cap && s_cap_at < s_cap_n; }
void audio_bt_raw(uint32_t out[8]) { memcpy(out, s_bt_raw, sizeof(s_bt_raw)); }

void audio_tone(float hz, float dbfs)
{
    if (hz <= 0) { s_tone_amp = 0; return; }
    s_tone_hz = hz;
    s_tone_amp = powf(10.0f, dbfs / 20.0f);
}

static float to_db(float a) { return a > 1e-6f ? 20.0f * log10f(a) : -120.0f; }
float audio_out_peak_dbfs(void) { return to_db(s_out_peak); }
float audio_bt_in_peak_dbfs(void) { return to_db(s_bt_peak); }
float audio_src_peak_dbfs(void) { return to_db(s_src_peak); }
void audio_src_levels(float lv[4])
{
    lv[0] = s_src_lv[0] > 1e-12f ? 10.0f * log10f(s_src_lv[0]) : -120.0f;
    lv[1] = s_src_lv[1] > 1e-12f ? 10.0f * log10f(s_src_lv[1]) : -120.0f;
    lv[2] = to_db(s_src_lv[2]);
    lv[3] = to_db(s_src_lv[3]);
}
