/*
 * Amplifier supervisor. The amp is enabled only when it was asked for AND the supply is in range;
 * any fault mutes at once. Order on: DAC unmute, 20 ms, release amp reset. Order off: the reverse.
 * Sleep: 5 minutes without sound put the amplifier in reset (it burns about 7 W just switching); it wakes as soon
 * as a source opens, which is before its first sound, or when sound appears.
 * Heat: at 70 C on the board next to the chip, or a chip fault above 55 C, it stays off until 50 C.
 * A fault retries after 5 s; 3 faults within 60 s lock the amp off until it is switched off and on again.
 */
#include "zamp.h"
#include "board.h"
#include "zcore.h"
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
static volatile uint32_t s_warnings;                 /* CLIP_OTW went low: clipping or heat */
#define HOT_C        70.0f
#define HOT_FAULT_C  55.0f
#define COOL_C       50.0f
#define SLEEP_US     (5LL * 60 * 1000000)
#define SOUND_DBFS   -75.0f
#define FULL_SCALE_V 70.6f                           /* peak volts across a speaker the DAC's full scale asks for */
/* clipping can pulse this pin at the PWM rate: one count, then deaf until the supervisor re-arms it (50 ms) */
static void warn_isr(void *arg) { s_warnings++; gpio_intr_disable(PIN_AMP_OTW); }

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
    bool asleep = true;                              /* starts asleep: no heat until something plays */
    int64_t last_sound = 0;
    float vavg = 0;
    bool was_open = false;
    bool hot = false; int hot_n = 0;
    int low = 0;                                     /* readings in a row with the supply out of range */
    for (;;) {
        power_reading_t p;
        power_read(&p);
        int64_t now = esp_timer_get_time();
        bool fault = gpio_get_level(PIN_AMP_FAULT) == 0;
        bool open = net_source_active();
        if (open != was_open) { was_open = open; if (open) last_sound = now; }
        if (audio_src_peak_dbfs() > SOUND_DBFS) last_sound = now;
        asleep = !last_sound || now - last_sound > SLEEP_US;
        amp_state_t st = s_state;
        low = power_supply_ok(&p) ? 0 : low + 1;
        if (was_on) gpio_intr_enable(PIN_AMP_OTW); else gpio_intr_disable(PIN_AMP_OTW);

        /* the sensor reads NAN when it is not connected: every comparison is false then */
        hot_n = p.amp_temp_c >= HOT_C ? hot_n + 1 : 0;
        if (!hot && (hot_n >= 3 || (was_on && fault && p.amp_temp_c >= HOT_FAULT_C))) {
            hot = true;
            ESP_LOGE(TAG, "too hot (%.0f C%s): amplifier off until %.0f C", p.amp_temp_c, fault ? ", and the chip shut down" : "", COOL_C);
            zc_notify();
        } else if (hot && !(p.amp_temp_c > COOL_C)) { hot = false; ESP_LOGW(TAG, "cool again (%.0f C)", p.amp_temp_c); zc_notify(); }

        if (hot && (s_wish || voice_needs_amp())) {
            st = AMP_HOT;
        } else if (!s_wish && !voice_needs_amp()) {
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
            st = asleep ? AMP_ASLEEP : AMP_ON;
        }
        /* what the supply can deliver, less the drop in the output stage and a little margin */
        if (p.pvdd_v > 20.0f) { vavg = vavg < 20.0f ? p.pvdd_v : vavg + 0.05f * (p.pvdd_v - vavg); audio_set_ceiling(vavg * 0.93f / FULL_SCALE_V); }

        bool on = (st == AMP_ON);
        if (on != was_on) {
            outputs(on);
            ESP_LOGI(TAG, "%s (%.1f V)", on ? "amplifier on" : st == AMP_ASLEEP ? "amplifier asleep: no sound for 5 minutes" : "amplifier off", p.pvdd_v);
            was_on = on;
        }
        if (st == AMP_OFF && s_state == AMP_FAULT_LOCKED) s_fault_t[0] = s_fault_t[1] = s_fault_t[2] = 0;
        s_state = st;
        vTaskDelay(pdMS_TO_TICKS(asleep ? 20 : 50));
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
    gpio_install_isr_service(0);                      /* already there is fine */
    gpio_set_intr_type(PIN_AMP_OTW, GPIO_INTR_NEGEDGE);
    gpio_isr_handler_add(PIN_AMP_OTW, warn_isr, NULL);
    xTaskCreatePinnedToCore(supervisor, "amp", 4096, NULL, 8, NULL, 0);
    return ESP_OK;
}

void amp_request(bool on) { s_wish = on; }
bool amp_requested(void) { return s_wish; }
amp_state_t amp_state(void) { return s_state; }
uint32_t amp_warning_count(void) { return s_warnings; }
uint32_t amp_fault_count(void) { return s_faults; }
bool amp_otw_active(void) { return gpio_get_level(PIN_AMP_OTW) == 0; }

const char *amp_state_name(amp_state_t s)
{
    switch (s) {
    case AMP_OFF: return "off";
    case AMP_ON: return "on";
    case AMP_FAULT_RETRY: return "fault, retrying in 5 s";
    case AMP_FAULT_LOCKED: return "fault x3, locked off (switch amp off and on)";
    case AMP_ASLEEP: return "asleep (no sound)";
    case AMP_HOT: return "too hot, cooling down";
    case AMP_NO_SUPPLY: return "waiting for supply 22-51.5 V";
    }
    return "?";
}
