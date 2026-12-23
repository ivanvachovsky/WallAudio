/*
 * Microphones: two IM69D130 sharing one PDM line (left mic SELECT=GND, right mic SELECT=MIC_PWR).
 * Bring-up only measures levels; the voice pipeline arrives in stage 4.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "zamp.h"
#include "board.h"
#include "micdsp.h"
#include "driver/i2s_pdm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_check.h"
#include "esp_heap_caps.h"

static const char *TAG = "mic";
static bool s_on;
static i2s_chan_handle_t s_rx;

esp_err_t mic_power(bool on)
{
    gpio_config_t out = { .pin_bit_mask = 1ULL << PIN_MIC_PWR, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&out);
    gpio_set_level(PIN_MIC_PWR, on);
    s_on = on;
    return ESP_OK;
}

bool mic_is_on(void) { return s_on; }

static esp_err_t mic_open(void)
{
    if (s_rx) return ESP_OK;
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    ESP_RETURN_ON_ERROR(i2s_new_channel(&cc, NULL, &s_rx), TAG, "chan");
    i2s_pdm_rx_config_t pc = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = { .clk = PIN_PDM_CLK, .din = PIN_PDM_DATA },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_pdm_rx_mode(s_rx, &pc), TAG, "pdm");
    return i2s_channel_enable(s_rx);
}

static esp_err_t record(int16_t *lr, size_t frames, float *l_db, float *r_db)
{
    if (!s_on) return ESP_ERR_INVALID_STATE;                       /* never switches them on by itself */
    ESP_RETURN_ON_ERROR(mic_open(), TAG, "open");
    const size_t blk = 160;                                       /* 10 ms */
    int16_t *b = heap_caps_malloc(blk * 2 * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    if (!b) return ESP_ERR_NO_MEM;
    size_t done = 0; int skip = 30;                                /* 0.3 s: filters settle */
    esp_err_t e = ESP_OK;
    double s[2] = { 0, 0 }, m[2] = { 0, 0 };
    while (done < frames) {
        size_t got = 0;
        if (i2s_channel_read(s_rx, b, blk * 2 * sizeof(int16_t), &got, pdMS_TO_TICKS(200)) != ESP_OK || !got) { e = ESP_FAIL; break; }
        if (!s_on) { e = ESP_ERR_INVALID_STATE; break; }           /* switched off at the box: stop */
        if (skip) { skip--; continue; }
        size_t n = got / 4; if (n > frames - done) n = frames - done;
        memcpy(lr + done * 2, b, n * 4);
        for (size_t i = 0; i < n * 2; i++) { m[i & 1] += b[i]; s[i & 1] += (double)b[i] * b[i]; }
        done += n;
    }
    free(b);
    if (e != ESP_OK) return e;
    for (int k = 0; k < 2; k++) {
        double v = s[k] / done - (m[k] / done) * (m[k] / done);
        *(k ? r_db : l_db) = v > 0 ? 10.0f * log10f(v / (32768.0 * 32768.0)) : -120.0f;
    }
    return ESP_OK;
}

static esp_err_t measure(uint32_t ms, float *l_db, float *r_db)
{
    if (!s_on) { mic_power(true); vTaskDelay(pdMS_TO_TICKS(60)); }   /* mic start-up time */
    ESP_RETURN_ON_ERROR(mic_open(), TAG, "open");
    const size_t frames = 160;                                    /* 10 ms */
    int16_t *b = heap_caps_malloc(frames * 2 * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    double sl = 0, sr = 0, ml = 0, mr = 0;
    size_t total = 0;
    for (uint32_t t = 0; t < ms + 100; t += 10) {
        size_t got = 0;
        i2s_channel_read(s_rx, b, frames * 2 * sizeof(int16_t), &got, pdMS_TO_TICKS(100));
        size_t n = got / 4;
        if (t < 100) continue;                                     /* settle the PDM filter */
        for (size_t i = 0; i < n; i++) { ml += b[2 * i]; mr += b[2 * i + 1]; }
        for (size_t i = 0; i < n; i++) { sl += (double)b[2 * i] * b[2 * i]; sr += (double)b[2 * i + 1] * b[2 * i + 1]; }
        total += n;
    }
    free(b);
    if (!total) return ESP_FAIL;
    ml /= total; mr /= total;
    double vl = sl / total - ml * ml, vr = sr / total - mr * mr;   /* remove DC */
    *l_db = vl > 0 ? 10.0f * log10f(vl / (32768.0 * 32768.0)) : -120.0f;
    *r_db = vr > 0 ? 10.0f * log10f(vr / (32768.0 * 32768.0)) : -120.0f;
    return ESP_OK;
}

/* ---------- live signals ----------
 * One task reads the microphones whenever somebody listens, and feeds two rings:
 *   the sentence for the Hub: cleaned, automatic gain (micdsp.c)
 *   the wake-word detector:   plain sound with a fixed boost, as its models were trained on (tests/ww_host.cc) */
#define LIVE_N 32768                                     /* 2 s */
#define WAKE_N 16384                                     /* 1 s */
static int16_t *s_live, *s_wk;
static volatile uint32_t s_lh, s_lt, s_wh, s_wt, s_mark, s_lost;
static volatile bool s_want, s_wake, s_marked;
static volatile int s_hold;                              /* somebody records: keep off */
static volatile bool s_reading;
static TaskHandle_t s_live_task;

static void live_task(void *arg)
{
    static micdsp_t d;
    int16_t in[320], out[160];
    for (;;) {
        if (!((s_want || s_wake) && s_on && !s_hold)) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200)); continue; }
        s_reading = true;
        if (s_hold || mic_open() != ESP_OK) { s_reading = false; vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        size_t got;
        for (int i = 0; i < 40 && i2s_channel_read(s_rx, in, sizeof(in), &got, 0) == ESP_OK && got; i++) { }    /* old sound */
        micdsp_init(&d);
        while ((s_want || s_wake) && s_on && !s_hold) {
            if (i2s_channel_read(s_rx, in, sizeof(in), &got, pdMS_TO_TICKS(200)) != ESP_OK || got != sizeof(in)) continue;
            micdsp_run(&d, in, out, 160);
            if (!s_want || s_lh - s_lt <= LIVE_N - 160) {
                for (int i = 0; i < 160; i++) s_live[(s_lh + i) & (LIVE_N - 1)] = out[i];
                __atomic_thread_fence(__ATOMIC_RELEASE);
                s_lh += 160;
            }
            if (!s_wake) continue;
            if (s_wh - s_wt > WAKE_N - 160) { s_lost++; continue; }
            for (int i = 0; i < 160; i++) {
                int v = (in[2 * i] + in[2 * i + 1]) * 8;                       /* average x 16 = +24 dB */
                s_wk[(s_wh + i) & (WAKE_N - 1)] = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
            }
            __atomic_thread_fence(__ATOMIC_RELEASE);
            s_wh += 160;
        }
        s_reading = false;
    }
}

static bool live_ready(void)
{
    if (!s_live) s_live = heap_caps_malloc(LIVE_N * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!s_wk) s_wk = heap_caps_malloc(WAKE_N * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!s_live || !s_wk) return false;
    return s_live_task || xTaskCreatePinnedToCoreWithCaps(live_task, "miclive", 5120, NULL, 6, &s_live_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
}

/* the raw recorder and the live task must not read at the same time */
static void hold(bool on)
{
    if (on) { s_hold++; for (int i = 0; i < 50 && s_reading; i++) vTaskDelay(pdMS_TO_TICKS(10)); } else s_hold--;
}

void mic_mark(void) { s_mark = s_lh; s_marked = true; }

void mic_stream(bool on)
{
    if (on && !live_ready()) return;
    if (on) {
        const uint32_t h = s_lh;
        s_lt = s_marked && h - s_mark < LIVE_N / 2 ? s_mark : h;               /* after a wake word: from its end on */
    }
    s_marked = false;
    s_want = on;
    if (on) xTaskNotifyGive(s_live_task);
}

int mic_stream_read(int16_t *o, int max)
{
    int n = s_lh - s_lt;
    if (!s_want || !s_on || n < max) return 0;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    for (int i = 0; i < max; i++) o[i] = s_live[(s_lt + i) & (LIVE_N - 1)];
    s_lt += max;
    return max;
}

void mic_wake_feed(bool on)
{
    if (on == s_wake || (on && !live_ready())) return;
    if (on) s_wt = s_wh;
    s_wake = on;
    if (on) xTaskNotifyGive(s_live_task);
}
bool mic_wake_read(int16_t *o)
{
    if (s_wh - s_wt < 160) return false;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    for (int i = 0; i < 160; i++) o[i] = s_wk[(s_wt + i) & (WAKE_N - 1)];
    s_wt += 160;
    return true;
}
uint32_t mic_wake_lost(void) { return s_lost; }

esp_err_t mic_record(int16_t *lr, size_t frames, float *l_db, float *r_db) { hold(true); esp_err_t e = record(lr, frames, l_db, r_db); hold(false); return e; }
esp_err_t mic_measure(uint32_t ms, float *l_db, float *r_db) { hold(true); esp_err_t e = measure(ms, l_db, r_db); hold(false); return e; }
