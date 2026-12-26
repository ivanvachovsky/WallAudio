/*
 * VOL+ / VOL- keys. Polled every 10 ms, 30 ms debounce.
 *   tap (released before 2 s)           -> KEY_UP_TAP / KEY_DN_TAP
 *   held 2 s                            -> KEY_UP_HOLD / KEY_DN_HOLD (once)
 *   both pressed within 150 ms, tap     -> KEY_BOTH_TAP (pause / play)
 *   both held 2 s                       -> KEY_BOTH_HOLD (room off)
 * While keys_set_repeat(true): one key held -> KEY_UP_REPEAT / KEY_DN_REPEAT after 2 s and every 2 s after
 * that, instead of its hold function (the Equalizer light style steps through the sound presets).
 */
#include "zamp.h"
#include "board.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define POLL_MS 10
#define DEBOUNCE 3
#define HOLD_MS 2000
#define BOTH_WINDOW_MS 150

static key_cb_t s_cb;
static volatile bool s_repeat, s_stuck;
bool keys_stuck(void) { return s_stuck; }
void keys_set_repeat(bool on) { s_repeat = on; }

static void keys_task(void *arg)
{
    int cnt[2] = {0}, stable[2] = {0};
    int down_ms = 0;
    bool rep = false;                                /* this press repeats; decided when it reaches 2 s */
    bool both = false, fired = false, used[2] = {false, false};
    bool seen_up[2] = {false, false};                /* a key that is down from power-up on is stuck: ignored until released */
    for (;;) {
        int raw[2] = { gpio_get_level(PIN_BTN_UP) == 0, gpio_get_level(PIN_BTN_DN) == 0 };
        for (int k = 0; k < 2; k++) {
            if (!raw[k]) seen_up[k] = true; else if (!seen_up[k]) raw[k] = 0;
            if (raw[k] != stable[k]) { if (++cnt[k] >= DEBOUNCE) { stable[k] = raw[k]; cnt[k] = 0; } }
            else cnt[k] = 0;
        }
        bool any = stable[0] || stable[1];
        if (any) {
            if (down_ms == 0) used[0] = used[1] = false;
            down_ms += POLL_MS;
            if (stable[0]) used[0] = true;
            if (stable[1]) used[1] = true;
            if (used[0] && used[1] && down_ms <= BOTH_WINDOW_MS + POLL_MS * DEBOUNCE) both = true;
            if (!fired && down_ms >= HOLD_MS) {
                fired = true;
                rep = s_repeat && !both && used[0] != used[1];
                if (rep) s_cb(used[0] ? KEY_UP_REPEAT : KEY_DN_REPEAT); else
                if (both) s_cb(KEY_BOTH_HOLD);
                else if (used[0] && !used[1]) s_cb(KEY_UP_HOLD);
                else if (used[1] && !used[0]) s_cb(KEY_DN_HOLD);
            } else if (rep && used[0] != used[1] && down_ms % HOLD_MS == 0) {
                s_cb(used[0] ? KEY_UP_REPEAT : KEY_DN_REPEAT);
            }
        } else if (down_ms > 0) {
            if (!fired) {
                if (both) s_cb(KEY_BOTH_TAP);
                else if (used[0] && !used[1]) s_cb(KEY_UP_TAP);
                else if (used[1] && !used[0]) s_cb(KEY_DN_TAP);
                /* both keys pressed far apart: ignored */
            }
            down_ms = 0; both = false; fired = false; rep = false;
        }
        s_stuck = !seen_up[0] || !seen_up[1];
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

static void keys_gpio(void)
{
    gpio_config_t in = {
        .pin_bit_mask = (1ULL << PIN_BTN_UP) | (1ULL << PIN_BTN_DN),
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&in);
}

esp_err_t keys_init(key_cb_t cb)
{
    s_cb = cb;
    keys_gpio();
    xTaskCreatePinnedToCore(keys_task, "keys", 3072, NULL, 6, NULL, 0);
    return ESP_OK;
}

bool keys_both_held_at_boot(uint32_t ms)
{
    keys_gpio();
    for (uint32_t t = 0; t < ms; t += 50) {
        if (gpio_get_level(PIN_BTN_UP) || gpio_get_level(PIN_BTN_DN)) return false;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return true;
}
