/* 28 x WS2812B-2020 on one RMT channel (GRB order, 800 kHz). */
#include <string.h>
#include "zamp.h"
#include "board.h"
#include "driver/rmt_tx.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_check.h"

static const char *TAG = "leds";
#define RES_HZ 10000000
static rmt_channel_handle_t s_chan;
static rmt_encoder_handle_t s_enc;
static uint8_t s_rgb[LED_COUNT][3];
static uint8_t s_grb[LED_COUNT * 3];
static volatile int s_bright = 250;           /* 1/1000 of full: the lights sit behind tinted plastic */
static SemaphoreHandle_t s_lock;

static const rmt_symbol_word_t B0 = { .level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9 };
static const rmt_symbol_word_t B1 = { .level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3 };
static const rmt_symbol_word_t RST = { .level0 = 0, .duration0 = 1500, .level1 = 0, .duration1 = 1500 }; /* 300 us */

static size_t enc_cb(const void *data, size_t size, size_t written, size_t free_syms,
                     rmt_symbol_word_t *sym, bool *done, void *arg)
{
    if (free_syms < 8) return 0;
    size_t pos = written / 8;
    const uint8_t *d = data;
    if (pos < size) {
        for (int i = 0; i < 8; i++) sym[i] = (d[pos] & (0x80 >> i)) ? B1 : B0;
        return 8;
    }
    sym[0] = RST;
    *done = true;
    return 1;
}

esp_err_t leds_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    rmt_tx_channel_config_t cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT, .gpio_num = PIN_LED_DATA,
        /* The whole chain (28 lights x 24 bits + the pause) is prepared before the first bit goes out. In small pieces the
           next one had to be ready within about 60 us; when Wi-Fi or the sound kept the processor busy just then, the
           lights after that point got wrong data for one picture and flashed: the last in the chain, the key and status
           lights, most of all (Ivan saw it, Dec 26). */
        .mem_block_symbols = 1024, .resolution_hz = RES_HZ, .trans_queue_depth = 2, .flags.with_dma = true,
    };
    if (rmt_new_tx_channel(&cfg, &s_chan) != ESP_OK) {       /* no memory for it: the old way, with all the channel memory there is */
        ESP_LOGW(TAG, "no DMA for the lights");
        cfg.mem_block_symbols = 192; cfg.flags.with_dma = false;
        ESP_RETURN_ON_ERROR(rmt_new_tx_channel(&cfg, &s_chan), TAG, "rmt");
    }
    rmt_simple_encoder_config_t ec = { .callback = enc_cb };
    ESP_RETURN_ON_ERROR(rmt_new_simple_encoder(&ec, &s_enc), TAG, "enc");
    ESP_RETURN_ON_ERROR(rmt_enable(s_chan), TAG, "en");
    gpio_config_t st = { .pin_bit_mask = 1ULL << PIN_LED_STAT, .mode = GPIO_MODE_OUTPUT };
    gpio_set_level(PIN_LED_STAT, 0);
    gpio_config(&st);
    leds_fill(0, 0, 0);
    leds_show();
    return ESP_OK;
}

void leds_set(int i, uint8_t r, uint8_t g, uint8_t b)
{
    if (i < 0 || i >= LED_COUNT) return;
    s_rgb[i][0] = r; s_rgb[i][1] = g; s_rgb[i][2] = b;
}

void leds_fill(uint8_t r, uint8_t g, uint8_t b)
{
    for (int i = 0; i < LED_COUNT; i++) leds_set(i, r, g, b);
}

void leds_set_brightness(float pct) { s_bright = pct <= 0 ? 0 : pct > 100 ? 1000 : (int)(pct * 10 + 0.5f); }

/* Even colour at low brightness: with a 15 % cap a channel has only a few steps, so a mixed colour would change
   hue while fading. Neighbouring lights round at different points instead; the eye sees the average. */
static bool s_even;
void leds_even(bool on) { s_even = on; }
static uint8_t scale(int v, int i)
{
    static const int thr[4] = { 120, 620, 370, 870 };
    return (uint8_t)((v * s_bright + (s_even && v ? thr[i & 3] : 0)) / 1000);
}

void leds_show(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < LED_COUNT; i++) {
        s_grb[3 * i + 0] = scale(s_rgb[i][1], i);
        s_grb[3 * i + 1] = scale(s_rgb[i][0], i);
        s_grb[3 * i + 2] = scale(s_rgb[i][2], i);
    }
    rmt_transmit_config_t tc = { .loop_count = 0 };
    rmt_transmit(s_chan, s_enc, s_grb, sizeof(s_grb), &tc);
    rmt_tx_wait_all_done(s_chan, pdMS_TO_TICKS(50));
    xSemaphoreGive(s_lock);
}

void leds_bar(int pct, uint8_t r, uint8_t g, uint8_t b)
{
    /* grows from the left (VOL- side) to the right; the line is wired right to left */
    int lit = (pct * LED_LINE_N + 50) / 100;
    for (int k = 0; k < LED_LINE_N; k++) {
        int idx = LED_LINE0 + (LED_LINE_N - 1 - k);
        if (k < lit) leds_set(idx, r, g, b); else leds_set(idx, 0, 0, 0);
    }
}

void leds_test(void)
{
    static const uint8_t col[4][3] = { {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255} };
    for (int c = 0; c < 4; c++) {
        for (int i = 0; i < LED_COUNT; i++) {
            leds_fill(0, 0, 0);
            leds_set(i, col[c][0], col[c][1], col[c][2]);
            leds_show();
            gpio_set_level(PIN_LED_STAT, i & 1);
            vTaskDelay(pdMS_TO_TICKS(60));
        }
    }
    leds_fill(0, 0, 0);
    leds_show();
    gpio_set_level(PIN_LED_STAT, 0);
}
