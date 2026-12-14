/* Supply voltage, input current and amplifier temperature (ADC1, calibrated). */
#include <math.h>
#include "zamp.h"
#include "board.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_log.h"
#include "esp_check.h"

static const char *TAG = "power";
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;

#define CH_PVDD ADC_CHANNEL_0   /* GPIO1 */
#define CH_IMON ADC_CHANNEL_1   /* GPIO2 */
#define CH_NTC  ADC_CHANNEL_3   /* GPIO4 */

esp_err_t power_init(void)
{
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

/* Average of 16 samples, in volts. */
static float read_v(adc_channel_t ch)
{
    int sum_mv = 0;
    for (int i = 0; i < 16; i++) {
        int raw = 0, mv = 0;
        adc_oneshot_read(s_adc, ch, &raw);
        if (s_cali) adc_cali_raw_to_voltage(s_cali, raw, &mv);
        else mv = raw * 3100 / 4095;
        sum_mv += mv;
    }
    return sum_mv / 16.0f / 1000.0f;
}

void power_read(power_reading_t *o)
{
    o->pvdd_v = read_v(CH_PVDD) * PVDD_DIVIDER;
    o->current_a = read_v(CH_IMON) / IMON_V_PER_A;
    o->power_w = o->pvdd_v * o->current_a;
    /* NTC to GND, 10k pull-up to the front board's quiet 3.3 V */
    float v = read_v(CH_NTC);
    if (v < 0.05f || v > 3.20f) { o->amp_temp_c = NAN; return; }
    float r = 10000.0f * v / (3.3f - v);
    o->amp_temp_c = 1.0f / (1.0f / 298.15f + logf(r / 10000.0f) / 3380.0f) - 273.15f;
}

bool power_supply_ok(const power_reading_t *r)
{
    return r->pvdd_v >= 22.0f && r->pvdd_v <= 51.5f;
}
