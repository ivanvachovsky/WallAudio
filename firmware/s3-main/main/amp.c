/*
 * Amplifier supervisor. The amp is enabled only when it was asked for AND the supply is in range;
 * any fault mutes at once. Order on: DAC unmute, 20 ms, release amp reset. Order off: the reverse.
 * A fault retries after 5 s; 3 faults within 60 s lock the amp off until it is switched off and on again.
 */
#include "zamp.h"
#include "board.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "amp";
static volatile bool s_wish;
static volatile amp_state_t s_state = AMP_OFF;
static volatile uint32_t s_faults;
static int64_t s_fault_t[3];
static int64_t s_retry_at;

static void outputs(bool on)
{
    if (on) {
        gpio_set_level(PIN_DAC_XSMT, 1);
        vTaskDelay(pdMS_TO_TICKS(20));
        gpio_set_level(PIN_AMP_RESET, 1);
    } else {
        gpio_set_level(PIN_AMP_RESET, 0);
        gpio_set_level(PIN_DAC_XSMT, 0);
    }
}

static void supervisor(void *arg)
{
    bool was_on = false;
    int low = 0;                                     /* readings in a row with the supply out of range */
    for (;;) {
        power_reading_t p;
        power_read(&p);
        int64_t now = esp_timer_get_time();
        bool fault = gpio_get_level(PIN_AMP_FAULT) == 0;
        amp_state_t st = s_state;
        low = power_supply_ok(&p) ? 0 : low + 1;

        if (!s_wish) {
            st = AMP_OFF;
        } else if (st == AMP_FAULT_LOCKED) {
            /* stays locked until switched off, even through a supply dip */
        } else if (low && (!was_on || low >= 2 || p.pvdd_v > 53.0f)) {   /* playing: one odd reading does not cut the music */
            st = AMP_NO_SUPPLY;
        } else if (was_on && fault) {
            s_faults++;
            s_fault_t[0] = s_fault_t[1]; s_fault_t[1] = s_fault_t[2]; s_fault_t[2] = now;
            bool three = s_fault_t[0] && (now - s_fault_t[0]) < 60 * 1000000LL;
            st = three ? AMP_FAULT_LOCKED : AMP_FAULT_RETRY;
            s_retry_at = now + 5 * 1000000LL;
            ESP_LOGE(TAG, "amplifier fault #%lu at %.1f V, %.2f A -> %s", (unsigned long)s_faults,
                     p.pvdd_v, p.current_a, amp_state_name(st));
        } else if (st == AMP_FAULT_RETRY && now < s_retry_at) {
            /* waiting */
        } else {
            st = AMP_ON;
        }

        bool on = (st == AMP_ON);
        if (on != was_on) {
            outputs(on);
            ESP_LOGI(TAG, "%s (%.1f V)", on ? "amplifier on" : "amplifier off", p.pvdd_v);
            was_on = on;
        }
        if (st == AMP_OFF && s_state == AMP_FAULT_LOCKED) s_fault_t[0] = s_fault_t[1] = s_fault_t[2] = 0;
        s_state = st;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

esp_err_t amp_init(void)
{
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << PIN_AMP_RESET) | (1ULL << PIN_DAC_XSMT),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_set_level(PIN_AMP_RESET, 0);
    gpio_set_level(PIN_DAC_XSMT, 0);
    gpio_config(&out);
    gpio_config_t in = {
        .pin_bit_mask = (1ULL << PIN_AMP_FAULT) | (1ULL << PIN_AMP_OTW),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,   /* board has 100k pull-ups; internal ones only help */
    };
    gpio_config(&in);
    xTaskCreatePinnedToCore(supervisor, "amp", 3072, NULL, 8, NULL, 0);
    return ESP_OK;
}

void amp_request(bool on) { s_wish = on; }
bool amp_requested(void) { return s_wish; }
amp_state_t amp_state(void) { return s_state; }
uint32_t amp_fault_count(void) { return s_faults; }
bool amp_otw_active(void) { return gpio_get_level(PIN_AMP_OTW) == 0; }

const char *amp_state_name(amp_state_t s)
{
    switch (s) {
    case AMP_OFF: return "off";
    case AMP_ON: return "on";
    case AMP_FAULT_RETRY: return "fault, retrying in 5 s";
    case AMP_FAULT_LOCKED: return "fault x3, locked off (switch amp off and on)";
    case AMP_NO_SUPPLY: return "waiting for supply 22-51.5 V";
    }
    return "?";
}
