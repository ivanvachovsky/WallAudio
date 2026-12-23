/* Supply voltage, input current and amplifier temperature (ADC1, calibrated). */
#include <math.h>
#include "zamp.h"
#include "board.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "power";
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static SemaphoreHandle_t s_mux;          /* one reader at a time: the driver refuses a second one */
static power_reading_t s_last;           /* last good reading */

#define CH_PVDD ADC_CHANNEL_0   /* GPIO1 */
#define CH_IMON ADC_CHANNEL_1   /* GPIO2 */
#define CH_NTC  ADC_CHANNEL_3   /* GPIO4 */

esp_err_t power_init(void)
{
    s_mux = xSemaphoreCreateMutex();
    adc_oneshot_unit_init_cfg_t ucfg = { .unit_id = ADC_UNIT_1 };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&ucfg, &s_adc), TAG, "adc unit");
    adc_oneshot_chan_cfg_t ccfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, CH_PVDD, &ccfg), TAG, "pvdd");
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, CH_IMON, &ccfg), TAG, "imon");
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, CH_NTC, &ccfg), TAG, "ntc");
    adc_cali_curve_fitting_config_t cc = { .unit_id = ADC_UNIT_1, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
    if (adc_cali_create_scheme_curve_fitting(&cc, &s_cali) != ESP_OK) {
        ESP_LOGW(TAG, "no ADC calibration in eFuse; readings are approximate");
        s_cali = NULL;
    }
    return ESP_OK;
}

/* Average of up to 16 samples, in volts; a refused sample is skipped, never counted as 0 V.
   Negative: no sample at all. */
static float read_v(adc_channel_t ch)
{
    int sum_mv = 0, n = 0;
    for (int i = 0; i < 16; i++) {
        int raw = 0, mv = 0;
        if (adc_oneshot_read(s_adc, ch, &raw) != ESP_OK) continue;
        if (s_cali) adc_cali_raw_to_voltage(s_cali, raw, &mv);
        else mv = raw * 3100 / 4095;
        sum_mv += mv; n++;
    }
    return n ? sum_mv / (float)n / 1000.0f : -1.0f;
}

static void read_all(power_reading_t *o)
{
    *o = s_last;
    float pv = read_v(CH_PVDD), im = read_v(CH_IMON);
    if (pv >= 0) o->pvdd_v = pv * PVDD_DIVIDER;
    if (im >= 0) o->current_a = im / IMON_V_PER_A;
    o->power_w = o->pvdd_v * o->current_a;
    /* NTC to GND, 10k pull-up to the front board's quiet 3.3 V */
    float v = read_v(CH_NTC);
    if (v < 0) return;
    if (v < 0.05f || v > 3.20f) { o->amp_temp_c = NAN; return; }
    float r = 10000.0f * v / (3.3f - v);
    o->amp_temp_c = 1.0f / (1.0f / 298.15f + logf(r / 10000.0f) / 3380.0f) - 273.15f;
}

void power_read(power_reading_t *o)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    read_all(o);
    s_last = *o;
    xSemaphoreGive(s_mux);
}

bool power_supply_ok(const power_reading_t *r)
{
    return r->pvdd_v >= 22.0f && r->pvdd_v <= 51.5f;
}
