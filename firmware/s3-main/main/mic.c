/*
 * Microphones: two IM69D130 sharing one PDM line (left mic SELECT=GND, right mic SELECT=MIC_PWR).
 * Bring-up only measures levels; the voice pipeline arrives in stage 4.
 */
#include <math.h>
#include <stdlib.h>
#include "zamp.h"
#include "board.h"
#include "driver/i2s_pdm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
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

esp_err_t mic_measure(uint32_t ms, float *l_db, float *r_db)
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
