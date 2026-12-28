/* VEML6030 light, SHT40 temperature/humidity (I2C). The presence radar is in radar.c. */
#include <string.h>
#include "zamp.h"
#include "board.h"
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "sensors";
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_veml, s_sht;
static sensors_t s_s;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* ---------- I2C ---------- */
static bool veml_start(void)
{
    uint8_t cfg[3] = { 0x00, 0x00, 0x00 };       /* ALS_CONF: gain x1, 100 ms, power on */
    return i2c_master_transmit(s_veml, cfg, 3, 50) == ESP_OK;
}

static bool veml_read(float *lux)
{
    uint8_t reg = 0x04, d[2];
    if (i2c_master_transmit_receive(s_veml, &reg, 1, d, 2, 50) != ESP_OK) return false;
    *lux = (uint16_t)(d[0] | d[1] << 8) * 0.0576f;   /* lx per count at gain x1, 100 ms */
    return true;
}

static uint8_t sht_crc(const uint8_t *d)
{
    uint8_t c = 0xFF;
    for (int i = 0; i < 2; i++) {
        c ^= d[i];
        for (int b = 0; b < 8; b++) c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x31) : (uint8_t)(c << 1);
    }
    return c;
}

static bool sht_read(float *t, float *rh)
{
    uint8_t cmd = 0xFD, d[6];
    if (i2c_master_transmit(s_sht, &cmd, 1, 50) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
    if (i2c_master_receive(s_sht, d, 6, 50) != ESP_OK) return false;
    if (sht_crc(d) != d[2] || sht_crc(d + 3) != d[5]) return false;
    *t = -45.0f + 175.0f * (uint16_t)(d[0] << 8 | d[1]) / 65535.0f;
    float h = -6.0f + 125.0f * (uint16_t)(d[3] << 8 | d[4]) / 65535.0f;
    *rh = h < 0 ? 0 : h > 100 ? 100 : h;
    return true;
}

static void i2c_task(void *arg)
{
    bool veml_on = veml_start();
    int tick = 0;
    for (;;) {
        float lux = 0, t = 0, rh = 0;
        bool lok = false, sok = false;
        if (!veml_on) veml_on = veml_start();
        if (veml_on) lok = veml_read(&lux);
        if (tick % 5 == 0) sok = sht_read(&t, &rh);
        portENTER_CRITICAL(&s_mux);
        s_s.lux_ok = lok; if (lok) s_s.lux = lux;
        if (tick % 5 == 0) { s_s.sht_ok = sok; if (sok) { s_s.temp_c = t; s_s.rh = rh; } }
        portEXIT_CRITICAL(&s_mux);
        tick++;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

esp_err_t sensors_init(void)
{
    i2c_master_bus_config_t bc = {
        .i2c_port = I2C_NUM_0, .sda_io_num = PIN_I2C_SDA, .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = false,           /* 4.7k on the board */
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bc, &s_bus), TAG, "i2c bus");
    i2c_device_config_t d1 = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = I2C_ADDR_VEML6030, .scl_speed_hz = 100000 };
    i2c_device_config_t d2 = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = I2C_ADDR_SHT40, .scl_speed_hz = 100000 };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_bus, &d1, &s_veml), TAG, "veml");
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_bus, &d2, &s_sht), TAG, "sht");
    xTaskCreatePinnedToCore(i2c_task, "i2c", 3072, NULL, 3, NULL, 0);

    return radar_start();
}

void sensors_get(sensors_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_s;
    portEXIT_CRITICAL(&s_mux);
    radar_fill(out);
}

void sensors_i2c_scan(void)
{
    printf("I2C scan:");
    int found = 0;
    for (uint8_t a = 0x08; a < 0x78; a++) {
        if (i2c_master_probe(s_bus, a, 20) == ESP_OK) { printf(" 0x%02X", a); found++; }
    }
    printf(found ? "\n" : " nothing found\n");
    printf("expected: 0x10 VEML6030, 0x44 SHT40\n");
}
