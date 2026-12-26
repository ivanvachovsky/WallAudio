/*
 * Link to the Bluetooth ESP32 over UART2 (zlink frames), plus its firmware updater.
 * The Bluetooth chip's firmware is stored in the S3's own "btfw" flash partition as one package
 * (tools/make_bt_package.py: header + bootloader + partition table + app), not inside the S3's
 * program, so it costs no RAM and updates on its own. At start-up, and whenever a new package is
 * stored, we ask the chip for its version; if it differs we flash it through its ROM bootloader
 * (EN + IO0 driven by the S3) using Espressif's esp-serial-flasher.
 */
#include "esp_timer.h"
#include <stdlib.h>
#include <string.h>
#include "zamp.h"
#include "ap_zamp.h"
#include "zspot.h"
#include "board.h"
#include "zlink.h"
#include "zcore.h"
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_attr.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp32_port.h"
#include "esp_loader.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"

static const char *TAG = "btlink";

/* package header in the "btfw" partition */
typedef struct __attribute__((packed)) {
    char     magic[4];               /* "ZBTF" */
    uint32_t hdr_ver;                /* 1 */
    char     version[32];
    uint32_t boot_len, ptab_len, app_len;
    uint32_t crc32;                  /* of boot + ptab + app */
    uint8_t  reserved[8];
} btpkg_t;
_Static_assert(sizeof(btpkg_t) == 64, "package header");

static const esp_partition_t *s_part;
static btpkg_t s_pkg;
static volatile bool s_pkg_ok;
static TaskHandle_t s_upd_task;

static bt_status_t s_st;
static SemaphoreHandle_t s_lock;       /* protects s_st and UART writes */
static volatile bool s_uart_ready;     /* false while the flasher owns the UART */
static TaskHandle_t s_rx_task;
static int64_t s_last_hello;
static volatile bool s_ask_now;        /* ask for the version every second until it answers */
static volatile uint32_t s_rx_bytes;
static bt_event_cb_t s_cb;
static char s_name[48];
static uint32_t s_rate;

/* ---------- stored package ---------- */
/* Reads and checks the package; true if it is complete and intact. */
static bool pkg_load(void)
{
    s_pkg_ok = false;
    if (!s_part) s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "btfw");
    if (!s_part) { ESP_LOGW(TAG, "no btfw partition: install once from the web page to add it"); return false; }
    btpkg_t h;
    if (esp_partition_read(s_part, 0, &h, sizeof(h)) != ESP_OK || memcmp(h.magic, "ZBTF", 4) || h.hdr_ver != 1) {
        ESP_LOGW(TAG, "no Bluetooth firmware stored yet");
        return false;
    }
    size_t total = (size_t)h.boot_len + h.ptab_len + h.app_len;
    if (!h.boot_len || !h.ptab_len || !h.app_len || sizeof(h) + total > s_part->size) {
        ESP_LOGE(TAG, "stored Bluetooth firmware has a bad header");
        return false;
    }
    static EXT_RAM_BSS_ATTR uint8_t buf[1024];
    uint32_t crc = 0;
    for (size_t off = 0; off < total; ) {
        size_t k = total - off < sizeof(buf) ? total - off : sizeof(buf);
        if (esp_partition_read(s_part, sizeof(h) + off, buf, k) != ESP_OK) return false;
        crc = esp_rom_crc32_le(crc, buf, k);
        off += k;
    }
    if (crc != h.crc32) { ESP_LOGE(TAG, "stored Bluetooth firmware is damaged (checksum)"); return false; }
    h.version[31] = 0;
    s_pkg = h;
    s_pkg_ok = true;
    ESP_LOGI(TAG, "stored Bluetooth firmware %s, %u bytes", s_pkg.version, (unsigned)total);
    return true;
}

const char *btlink_embedded_version(void) { return s_pkg_ok ? s_pkg.version : "none"; }

/* ---------- link ---------- */
static void send(uint8_t type, const void *p, size_t n)
{
    if (!s_uart_ready) return;
    uint8_t w[ZLINK_MAX_WIRE];
    size_t len = zlink_encode(type, p, n, w, sizeof(w));
    if (!len) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uart_write_bytes(BT_UART, w, len);
    xSemaphoreGive(s_lock);
}

static void copy_str(char *dst, size_t cap, const uint8_t *p, size_t n)
{
    if (n >= cap) n = cap - 1;
    memcpy(dst, p, n); dst[n] = 0;
}

static void on_frame(uint8_t type, const uint8_t *p, size_t n, void *ctx)
{
    bool notify = true;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    switch (type) {
    case ZL_HELLO: copy_str(s_st.version, sizeof(s_st.version), p, n); s_last_hello = xTaskGetTickCount(); s_st.alive = true; notify = false; break;
    case ZL_STATE: if (n >= 1) s_st.state = p[0]; break;
    case ZL_PEER:  copy_str(s_st.peer, sizeof(s_st.peer), p, n); break;
    case ZL_AUDIO: if (n >= 5) { s_st.streaming = p[0]; memcpy(&s_st.src_rate, p + 1, 4); } break;
    case ZL_VOL:   if (n >= 1) s_st.phone_vol = p[0]; break;
    case ZL_META:
        if (n >= 1 && p[0] == ZL_META_TITLE) copy_str(s_st.title, sizeof(s_st.title), p + 1, n - 1);
        if (n >= 1 && p[0] == ZL_META_ARTIST) copy_str(s_st.artist, sizeof(s_st.artist), p + 1, n - 1);
        if (n >= 1 && p[0] == ZL_META_TITLE) { s_st.pos_ms = 0; s_st.pos_at_us = 0; }       /* a new track */
        if (n >= 2 && p[0] == ZL_META_DURATION) { char t[16]; copy_str(t, sizeof(t), p + 1, n - 1); s_st.dur_ms = (uint32_t)strtoul(t, NULL, 10); }
        if (n >= 5 && p[0] == ZL_META_POS) { memcpy(&s_st.pos_ms, p + 1, 4); s_st.pos_at_us = esp_timer_get_time(); notify = false; }
        break;
    case ZL_STATS:
        if (n >= sizeof(zl_stats_t)) {
            zl_stats_t z; memcpy(&z, p, sizeof(z));
            s_st.underruns = z.underruns; s_st.overruns = z.overruns; s_st.ppm = z.ppm; s_st.fill_pct = z.fill_pct;
        }
        notify = false;
        break;
    case ZL_LOG: {
        char line[ZLINK_MAX_PAYLOAD + 1];
        copy_str(line, sizeof(line), p, n);
        if (!(strstr(line, "(good)") && strstr(line, " 0 dropped, 0 ran dry"))) ESP_LOGI("bt-chip", "%s", line);     /* every 30 s, all well: not kept */
        notify = false;
        break;
    }
    default: notify = false; break;
    }
    xSemaphoreGive(s_lock);
    if (type == ZL_AUDIO) {
        bool on = n >= 1 && p[0];
        audio_bt_enable(on);
        spin_own_source(SPIN_OWN_BT, on);              /* the phone started: server music steps aside */
        if (on) { zc_radio_stop(); slim_pause(); ap_yield(true); zs_yield(true); dlna_yield(true); }   /* the most recently started source wins */
    }
    if (type == ZL_VOL && n >= 1) audio_set_volume(((p[0] & 0x7F) * 100 + 63) / 127);   /* phone slider */
    if (notify && s_cb) s_cb();
}

static void say_hello_config(void)
{
    send(ZL_HELLO_REQ, NULL, 0);
    char nm[48];
    xSemaphoreTake(s_lock, portMAX_DELAY); strlcpy(nm, s_name, sizeof(nm)); xSemaphoreGive(s_lock);
    send(ZL_SET_NAME, nm, strlen(nm));
    send(ZL_SET_RATE, &s_rate, 4);
}

static void rx_task(void *arg)
{
    static zlink_rx_t rx;
    uint8_t buf[256];
    TickType_t last_req = 0;
    for (;;) {
        if (!s_uart_ready) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        int n = uart_read_bytes(BT_UART, buf, sizeof(buf), pdMS_TO_TICKS(100));
        if (n > 0) {
            if (!s_rx_bytes) {                          /* first sign of life: show what it looks like */
                char hx[3 * 16 + 1] = ""; int k = n < 16 ? n : 16;
                for (int i = 0; i < k; i++) snprintf(hx + 3 * i, 4, "%02x ", buf[i]);
                ESP_LOGI(TAG, "first bytes from the Bluetooth chip: %s", hx);
            }
            s_rx_bytes += n;
            zlink_feed(&rx, buf, n, on_frame, NULL);
        }
        TickType_t now = xTaskGetTickCount();
        if (now - last_req > pdMS_TO_TICKS(s_ask_now && !s_last_hello ? 1000 : 5000)) {
            last_req = now;
            say_hello_config();
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_st.alive = s_last_hello && (now - s_last_hello) < pdMS_TO_TICKS(15000);
            s_st.frames_bad = rx.bad;
            s_st.bytes_rx = s_rx_bytes;
            xSemaphoreGive(s_lock);
        }
    }
}

/* The chip only gives its version when asked and needs about 1.5 s to start: ask every second,
   and call it silent only after ms without an answer. */
static bool wait_hello(uint32_t ms)
{
    s_ask_now = true;
    bt_status_t st = {0};
    for (uint32_t t = 0; t < ms; t += 100) {
        btlink_get(&st);
        if (st.alive) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    s_ask_now = false;
    return st.alive;
}

static esp_err_t uart_open(void)
{
    uart_config_t uc = { .baud_rate = ZLINK_BAUD, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
                         .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT };
    ESP_RETURN_ON_ERROR(uart_driver_install(BT_UART, 2048, 2048, 0, NULL, 0), TAG, "install");
    ESP_RETURN_ON_ERROR(uart_param_config(BT_UART, &uc), TAG, "cfg");
    ESP_RETURN_ON_ERROR(uart_set_pin(BT_UART, PIN_BT_TXD_S3, PIN_BT_RXD_S3, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE), TAG, "pins");
    s_uart_ready = true;
    return ESP_OK;
}

static void uart_close(void)
{
    s_uart_ready = false;
    vTaskDelay(pdMS_TO_TICKS(150));          /* let rx_task leave uart_read_bytes */
    uart_driver_delete(BT_UART);
}

void btlink_reset(void)
{
    gpio_set_level(PIN_BT_IO0, 1);
    gpio_set_level(PIN_BT_EN, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(PIN_BT_EN, 1);
}

/* ---------- flashing ---------- */
/* copies one image from the stored package (at pkg_off) to the chip's flash at addr */
static esp_loader_error_t write_region(esp_loader_t *ld, size_t pkg_off, size_t size, uint32_t addr)
{
    static EXT_RAM_BSS_ATTR uint8_t block[1024];
    esp_loader_flash_cfg_t fc = { .offset = addr, .image_size = size, .block_size = sizeof(block) };
    esp_loader_error_t e = esp_loader_flash_start(ld, &fc);
    if (e != ESP_LOADER_SUCCESS) return e;
    size_t done = 0;
    while (done < size) {
        size_t k = size - done < sizeof(block) ? size - done : sizeof(block);
        if (esp_partition_read(s_part, pkg_off + done, block, k) != ESP_OK) return ESP_LOADER_ERROR_FAIL;
        e = esp_loader_flash_write(ld, &fc, block, k);
        if (e != ESP_LOADER_SUCCESS) return e;
        done += k;
    }
    return esp_loader_flash_finish(ld, &fc);    /* MD5 check against what was sent */
}

esp_err_t btlink_flash(void)
{
    if (!s_pkg_ok) { ESP_LOGW(TAG, "no Bluetooth firmware stored: nothing to install"); return ESP_ERR_NOT_FOUND; }
    ESP_LOGW(TAG, "flashing Bluetooth chip with %s ...", btlink_embedded_version());
    uart_close();
    esp_loader_t ld;
    esp32_port_t port = {
        .port.ops = &esp32_uart_ops,
        .baud_rate = 115200,
        .uart_port = BT_UART,
        .uart_rx_pin = PIN_BT_RXD_S3,
        .uart_tx_pin = PIN_BT_TXD_S3,
        .reset_pin = PIN_BT_EN,
        .boot_pin = PIN_BT_IO0,
    };
    esp_err_t res = ESP_FAIL;
    if (esp_loader_init_serial(&ld, &port.port) == ESP_LOADER_SUCCESS) {
        esp_loader_connect_args_t ca = ESP_LOADER_CONNECT_DEFAULT();
        esp_loader_error_t e = esp_loader_connect(&ld, &ca);
        if (e == ESP_LOADER_SUCCESS) {
            esp_loader_change_transmission_rate(&ld, 460800);
            size_t o = sizeof(btpkg_t);
            e = write_region(&ld, o, s_pkg.boot_len, 0x1000);
            o += s_pkg.boot_len;
            if (e == ESP_LOADER_SUCCESS) e = write_region(&ld, o, s_pkg.ptab_len, 0x8000);
            o += s_pkg.ptab_len;
            if (e == ESP_LOADER_SUCCESS) e = write_region(&ld, o, s_pkg.app_len, 0x10000);
            if (e == ESP_LOADER_SUCCESS) { res = ESP_OK; ESP_LOGW(TAG, "Bluetooth chip flashed and verified"); }
            else ESP_LOGE(TAG, "Bluetooth chip flash failed (error %d)", e);
            esp_loader_reset_target(&ld);
        } else {
            ESP_LOGE(TAG, "Bluetooth chip bootloader not answering (error %d)", e);
        }
        esp_loader_deinit(&ld);
    }
    /* the port may leave the pins as plain outputs: restore our control levels */
    gpio_set_direction(PIN_BT_IO0, GPIO_MODE_OUTPUT);
    gpio_set_direction(PIN_BT_EN, GPIO_MODE_OUTPUT);
    btlink_reset();
    uart_open();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_last_hello = 0; s_st.alive = false; s_st.version[0] = 0;
    xSemaphoreGive(s_lock);
    return res;
}

/* Checks the chip's version after boot, and again whenever a new package is stored
   (btlink_package_stored), and updates the chip if it differs. */
static void updater_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(3000));                 /* give it time to boot and answer */
    for (;;) {
    if (!pkg_load()) goto wait;
    for (int attempt = 0; attempt < 3; attempt++) {
        bt_status_t st;
        wait_hello(10000);
        btlink_get(&st);
        if (st.alive && strcmp(st.version, btlink_embedded_version()) == 0) {
            ESP_LOGI(TAG, "Bluetooth chip runs %s (current)", st.version);
            break;
        }
        ESP_LOGW(TAG, "Bluetooth chip %s (embedded %s): updating", st.alive ? st.version : "not answering",
                 btlink_embedded_version());
        btlink_flash();
        if (attempt == 2) {                          /* the last try: say how it ended */
            bool ok = wait_hello(10000);
            btlink_get(&st);
            if (ok) ESP_LOGI(TAG, "Bluetooth chip runs %s", st.version);
            else ESP_LOGE(TAG, "Bluetooth chip still not answering after 3 tries");
        }
    }
wait:
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);         /* a new package was stored */
    vTaskDelay(pdMS_TO_TICKS(500));
    }
}

void btlink_package_stored(void)
{
    if (s_upd_task) xTaskNotifyGive(s_upd_task);
}

esp_err_t btlink_init(const char *name, uint32_t rate, bt_event_cb_t cb)
{
    s_cb = cb;
    s_rate = rate;
    if (!s_name[0]) strlcpy(s_name, name, sizeof(s_name));   /* net.c may already have set the room name */
    s_lock = xSemaphoreCreateMutex();
    gpio_config_t out = { .pin_bit_mask = (1ULL << PIN_BT_EN) | (1ULL << PIN_BT_IO0), .mode = GPIO_MODE_OUTPUT };
    gpio_set_level(PIN_BT_IO0, 1);
    gpio_set_level(PIN_BT_EN, 1);
    gpio_config(&out);
    btlink_reset();
    ESP_RETURN_ON_ERROR(uart_open(), TAG, "uart");
    xTaskCreatePinnedToCore(rx_task, "btlink", 4096, NULL, 7, &s_rx_task, 0);
    xTaskCreatePinnedToCoreWithCaps(updater_task, "btupd", 6144, NULL, 5, &s_upd_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);   /* PSRAM stack: reads flash only */
    return ESP_OK;
}

void btlink_get(bt_status_t *o)
{
    if (!s_lock) { memset(o, 0, sizeof(*o)); return; }      /* asked before the link is up */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *o = s_st;
    xSemaphoreGive(s_lock);
}

void btlink_set_name(const char *name)
{
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_name, name, sizeof(s_name));
    if (s_lock) xSemaphoreGive(s_lock);
    send(ZL_SET_NAME, name, strlen(name));
}

void btlink_pair(uint16_t seconds) { send(ZL_PAIR, &seconds, 2); }
void btlink_cmd(uint8_t c) { send(ZL_CMD, &c, 1); }
void btlink_set_volume(uint8_t v) { send(ZL_SET_VOL, &v, 1); }
