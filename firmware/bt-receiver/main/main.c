/*
 * Zumungo Streamer-Amp — Bluetooth receiver firmware for the ESP32-WROOM-32UE on the back board.
 *
 *  Phone --A2DP/SBC--> this chip --I2S (slave, S3 clocks it)--> ESP32-S3 --> DAC/amp
 *  AVRCP: play/pause/next/previous, absolute volume (phone slider <-> box volume), title/artist.
 *  Talks to the S3 with zlink on UART0 (GPIO1 TX, GPIO3 RX); it has no console of its own:
 *  log lines travel to the S3 as ZL_LOG frames.
 *  Discoverable only while the S3 opens a pairing window; up to 8 phones remembered.
 */
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "driver/uart.h"
#include "driver/i2s_std.h"
#include "freertos/semphr.h"
#include "zlink.h"
#include "resampler.h"

static const char *TAG = "bt";

/* ---------- pins (back board) ---------- */
#define PIN_I2S_BCK   GPIO_NUM_26    /* input: S3 bit clock */
#define PIN_I2S_WS    GPIO_NUM_25    /* input: S3 word select */
#define PIN_I2S_DOUT  GPIO_NUM_22    /* output: audio to S3 */
#if CONFIG_ZAMP_BT_LINK_RX2TX2
#define LINK_UART     UART_NUM_2      /* dev-board wiring test: RX0/TX0 belong to its USB chip */
#define PIN_LINK_TX   GPIO_NUM_17
#define PIN_LINK_RX   GPIO_NUM_16
#else
#define LINK_UART     UART_NUM_0
#define PIN_LINK_TX   GPIO_NUM_1
#define PIN_LINK_RX   GPIO_NUM_3
#endif

#define MAX_PHONES    8
#define RING_MAX      8192           /* 170 ms at 48 kHz; halved if memory is short */
#define TARGET_MS     100            /* jitter buffer target */
#define BLOCK_MS      5
#define OUT_GAIN      0.7071f        /* -3 dB headroom for inter-sample peaks */

/* ---------- state ---------- */
static char s_name[64] = "Zumungo Streamer";
static volatile uint32_t s_out_rate = 48000, s_new_rate;
static volatile uint32_t s_in_rate = 44100;
static volatile uint8_t s_in_ch = 2;
static volatile bool s_streaming;        /* phone says audio started */
static volatile bool s_reset_buf = true;
static zl_state_t s_state = ZL_ST_IDLE;
static bool s_connected, s_asleep;
static esp_bd_addr_t s_peer;
static int64_t s_pair_until;             /* esp_timer us; 0 = not pairing */
static esp_bd_addr_t s_next;             /* a new phone has paired: it takes over from s_peer */
static int64_t s_next_at;                /* when to call it (esp_timer us); 0 = nobody waiting */
static uint8_t s_vol = 64;               /* AVRCP 0..127 */
static bool s_vol_ntf;                   /* phone registered for volume notifications */
static esp_avrc_rn_evt_cap_mask_t s_peer_caps;
static uint8_t s_tl;

static uint32_t s_ring_frames;
static rs_ring_t s_ring;
static int s_target_ms = TARGET_MS;
static uint32_t s_underruns, s_overruns;
static int32_t s_ppm;
static uint16_t s_fill_pct;

static uint8_t tl(void) { s_tl = (s_tl + 1) & 0x0F; return s_tl; }

/* ================= link to the S3 ================= */
#if CONFIG_ZAMP_BT_DEVKIT
static void devkit_show(uint8_t type, const uint8_t *p, size_t n);
#endif
static void send(uint8_t type, const void *p, size_t n)
{
#if CONFIG_ZAMP_BT_DEVKIT
    devkit_show(type, p, n);
    return;
#endif
    uint8_t w[ZLINK_MAX_WIRE];
    size_t len = zlink_encode(type, p, n, w, sizeof(w));
    if (len) uart_write_bytes(LINK_UART, w, len);
}

__attribute__((unused)) static int log_to_link(const char *fmt, va_list ap)
{
#if CONFIG_ZAMP_BT_LINK_RX2TX2
    { va_list ap2; va_copy(ap2, ap); vprintf(fmt, ap2); va_end(ap2); }   /* dev board: also on its USB port */
#endif
    char line[ZLINK_MAX_PAYLOAD + 1];
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    if (n <= 0) return n;
    if (n > ZLINK_MAX_PAYLOAD) n = ZLINK_MAX_PAYLOAD;
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
    send(ZL_LOG, line, n);
    return n;
}

static void send_state(void)
{
    zl_state_t st = s_asleep ? ZL_ST_ASLEEP : s_pair_until ? ZL_ST_PAIRING :
                    (s_connected && s_streaming) ? ZL_ST_STREAMING : s_connected ? ZL_ST_CONNECTED : ZL_ST_IDLE;
    s_state = st;
    uint8_t b = st;
    send(ZL_STATE, &b, 1);
}

static void send_audio(void)
{
    uint8_t p[5] = { s_streaming };
    uint32_t r = s_in_rate;
    memcpy(p + 1, &r, 4);
    send(ZL_AUDIO, p, 5);
}

/* ================= remembered phones (most recent first) ================= */
static void phones_touch(const esp_bd_addr_t bda)
{
    esp_bd_addr_t list[MAX_PHONES + 1];
    size_t sz = sizeof(list) - sizeof(esp_bd_addr_t);
    int n = 0;
    nvs_handle_t h;
    if (nvs_open("zbt", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_get_blob(h, "mru", list + 1, &sz) == ESP_OK) n = sz / sizeof(esp_bd_addr_t);
    memcpy(list[0], bda, sizeof(esp_bd_addr_t));
    int m = 1;
    for (int i = 1; i <= n; i++) if (memcmp(list[i], bda, sizeof(esp_bd_addr_t))) memcpy(list[m++], list[i], sizeof(esp_bd_addr_t));
    while (m > MAX_PHONES) {                     /* forget the least recently used */
        esp_bt_gap_remove_bond_device(list[--m]);
        ESP_LOGI(TAG, "forgot oldest phone (more than %d)", MAX_PHONES);
    }
    nvs_set_blob(h, "mru", list, m * sizeof(esp_bd_addr_t));
    nvs_commit(h);
    nvs_close(h);
}

static void phones_forget_all(void)
{
    int n = esp_bt_gap_get_bond_device_num();
    if (n > 0) {
        esp_bd_addr_t *l = calloc(n, sizeof(esp_bd_addr_t));
        if (l && esp_bt_gap_get_bond_device_list(&n, l) == ESP_OK)
            for (int i = 0; i < n; i++) esp_bt_gap_remove_bond_device(l[i]);
        free(l);
    }
    nvs_handle_t h;
    if (nvs_open("zbt", NVS_READWRITE, &h) == ESP_OK) { nvs_erase_key(h, "mru"); nvs_commit(h); nvs_close(h); }
    ESP_LOGI(TAG, "all phones forgotten");
}

/* ================= visibility ================= */
static void apply_scan_mode(void)
{
    if (s_asleep) esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
    else if (s_pair_until) esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
    else if (s_connected) esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
    else esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);   /* known phones can come back */
    send_state();
}

/* ================= GAP: pairing ================= */
static void gap_cb(esp_bt_gap_cb_event_t ev, esp_bt_gap_cb_param_t *p)
{
    switch (ev) {
    case ESP_BT_GAP_CFM_REQ_EVT:                   /* phone shows a number and asks to pair */
        esp_bt_gap_ssp_confirm_reply(p->cfm_req.bda, s_pair_until != 0);
        if (!s_pair_until) ESP_LOGW(TAG, "pairing refused: window closed");
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {                 /* very old devices without SSP */
        esp_bt_pin_code_t pin = { '0', '0', '0', '0' };
        esp_bt_gap_pin_reply(p->pin_req.bda, s_pair_until != 0, 4, pin);
        break;
    }
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (p->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "paired with %s", (char *)p->auth_cmpl.device_name);
            phones_touch(p->auth_cmpl.bda);
            if (s_connected && memcmp(p->auth_cmpl.bda, s_peer, sizeof(s_peer))) {
                if (s_pair_until) {                 /* a new phone finished pairing: now, and only now, the old one goes */
                    memcpy(s_next, p->auth_cmpl.bda, sizeof(s_next));
                    s_next_at = esp_timer_get_time() + 5000000;      /* fallback; normally right after the disconnect */
                    ESP_LOGI(TAG, "new phone takes over");
                    esp_a2d_sink_disconnect(s_peer);
                }
            } else send(ZL_PEER, p->auth_cmpl.device_name, strlen((char *)p->auth_cmpl.device_name));
        } else {
            ESP_LOGW(TAG, "pairing failed (%d)", p->auth_cmpl.stat);
        }
        break;
    case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
        if (p->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS)
            send(ZL_PEER, p->read_rmt_name.rmt_name, strlen((char *)p->read_rmt_name.rmt_name));
        break;
    default: break;
    }
}

/* ================= AVRCP ================= */
static void ct_register(uint8_t event)
{
    if (esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_TEST, &s_peer_caps, event))
        esp_avrc_ct_send_register_notification_cmd(tl(), event, 0);
}

static void ct_cb(esp_avrc_ct_cb_event_t ev, esp_avrc_ct_cb_param_t *p)
{
    switch (ev) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        if (p->conn_stat.connected) esp_avrc_ct_send_get_rn_capabilities_cmd(tl());
        else s_peer_caps.bits = 0;
        break;
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT:
        s_peer_caps.bits = p->get_rn_caps_rsp.evt_set.bits;
        ct_register(ESP_AVRC_RN_TRACK_CHANGE);
        if (esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_TEST, &s_peer_caps, ESP_AVRC_RN_PLAY_POS_CHANGED))
            esp_avrc_ct_send_register_notification_cmd(tl(), ESP_AVRC_RN_PLAY_POS_CHANGED, 1);   /* every second */
        esp_avrc_ct_send_metadata_cmd(tl(), ESP_AVRC_MD_ATTR_TITLE | ESP_AVRC_MD_ATTR_ARTIST | ESP_AVRC_MD_ATTR_ALBUM | ESP_AVRC_MD_ATTR_PLAYING_TIME);
        break;
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
        if (p->change_ntf.event_id == ESP_AVRC_RN_TRACK_CHANGE) {
            esp_avrc_ct_send_metadata_cmd(tl(), ESP_AVRC_MD_ATTR_TITLE | ESP_AVRC_MD_ATTR_ARTIST | ESP_AVRC_MD_ATTR_ALBUM | ESP_AVRC_MD_ATTR_PLAYING_TIME);
            ct_register(ESP_AVRC_RN_TRACK_CHANGE);
        } else if (p->change_ntf.event_id == ESP_AVRC_RN_PLAY_POS_CHANGED) {
            uint8_t b[5] = { ZL_META_POS };
            uint32_t ms = p->change_ntf.event_parameter.play_pos;
            memcpy(b + 1, &ms, 4);
            send(ZL_META, b, 5);
            esp_avrc_ct_send_register_notification_cmd(tl(), ESP_AVRC_RN_PLAY_POS_CHANGED, 1);
        }
        break;
    case ESP_AVRC_CT_METADATA_RSP_EVT: {
        uint8_t kind = p->meta_rsp.attr_id == ESP_AVRC_MD_ATTR_TITLE ? ZL_META_TITLE :
                       p->meta_rsp.attr_id == ESP_AVRC_MD_ATTR_ARTIST ? ZL_META_ARTIST :
                       p->meta_rsp.attr_id == ESP_AVRC_MD_ATTR_ALBUM ? ZL_META_ALBUM :
                       p->meta_rsp.attr_id == ESP_AVRC_MD_ATTR_PLAYING_TIME ? ZL_META_DURATION : 0;
        if (!kind || p->meta_rsp.attr_length < 0) break;
        uint8_t b[ZLINK_MAX_PAYLOAD];
        size_t n = p->meta_rsp.attr_length;
        if (n > sizeof(b) - 1) n = sizeof(b) - 1;
        /* don't cut a UTF-8 character in half */
        while (n && n < (size_t)p->meta_rsp.attr_length && (p->meta_rsp.attr_text[n] & 0xC0) == 0x80) n--;
        b[0] = kind;
        memcpy(b + 1, p->meta_rsp.attr_text, n);
        send(ZL_META, b, n + 1);
        break;
    }
    default: break;
    }
}

static void tg_cb(esp_avrc_tg_cb_event_t ev, esp_avrc_tg_cb_param_t *p)
{
    switch (ev) {
    case ESP_AVRC_TG_CONNECTION_STATE_EVT:
        s_vol_ntf = false;
        break;
    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT:   /* phone slider moved */
        s_vol = p->set_abs_vol.volume & 0x7F;
        send(ZL_VOL, &s_vol, 1);
        break;
    case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
        if (p->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            s_vol_ntf = true;
            esp_avrc_rn_param_t rn = { .volume = s_vol };
            esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_INTERIM, &rn);
        }
        break;
    default: break;
    }
}

static void set_volume_from_box(uint8_t v)
{
    s_vol = v & 0x7F;
    if (s_vol_ntf) {                       /* tell the phone so its slider follows the wall keys */
        esp_avrc_rn_param_t rn = { .volume = s_vol };
        esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_CHANGED, &rn);
        s_vol_ntf = false;                 /* the phone re-registers after each change */
    }
}

static void passthrough(uint8_t key)
{
    esp_avrc_ct_send_passthrough_cmd(tl(), key, ESP_AVRC_PT_CMD_STATE_PRESSED);
    esp_avrc_ct_send_passthrough_cmd(tl(), key, ESP_AVRC_PT_CMD_STATE_RELEASED);
}

/* ================= A2DP ================= */
#if CONFIG_ZAMP_BT_DEVKIT
static volatile int32_t s_peak;
static volatile uint32_t s_frames_in;
#endif
static void a2d_data_cb(const uint8_t *data, uint32_t len)
{
    const int16_t *s = (const int16_t *)data;
#if CONFIG_ZAMP_BT_DEVKIT
    /* no S3 here: measure the decoded music so we can see it arrives, then drop it */
    int32_t pk = s_peak;
    for (uint32_t i = 0; i < len / 2; i++) { int32_t v = s[i] < 0 ? -s[i] : s[i]; if (v > pk) pk = v; }
    s_peak = pk;
    s_frames_in += s_in_ch == 1 ? len / 2 : len / 4;
    return;
#endif
    uint32_t frames = s_in_ch == 1 ? len / 2 : len / 4;
    uint32_t head = s_ring.head;
    uint32_t used = head - (s_ring.base - RS_HIST);           /* frames still needed by the reader */
    if (!s_ring_frames) return;
    if (used + frames > s_ring_frames) { s_overruns++; return; }
    for (uint32_t i = 0; i < frames; i++) {
        int16_t *d = s_ring.buf[(head + i) & s_ring.mask];
        if (s_in_ch == 1) { d[0] = d[1] = s[i]; }
        else { d[0] = s[2 * i]; d[1] = s[2 * i + 1]; }
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    s_ring.head = head + frames;
}

static void a2d_cb(esp_a2d_cb_event_t ev, esp_a2d_cb_param_t *p)
{
    switch (ev) {
    case ESP_A2D_PROF_STATE_EVT:
        if (p->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS) {
            esp_a2d_mcc_t mcc = { .type = ESP_A2D_MCT_SBC };
            mcc.cie.sbc_info.samp_freq = ESP_A2D_SBC_CIE_SF_44K | ESP_A2D_SBC_CIE_SF_48K;
            mcc.cie.sbc_info.ch_mode = ESP_A2D_SBC_CIE_CH_MODE_MONO | ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL |
                                       ESP_A2D_SBC_CIE_CH_MODE_STEREO | ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO;
            mcc.cie.sbc_info.block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_4 | ESP_A2D_SBC_CIE_BLOCK_LEN_8 |
                                         ESP_A2D_SBC_CIE_BLOCK_LEN_12 | ESP_A2D_SBC_CIE_BLOCK_LEN_16;
            mcc.cie.sbc_info.num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_4 | ESP_A2D_SBC_CIE_NUM_SUBBANDS_8;
            mcc.cie.sbc_info.alloc_mthd = ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR | ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS;
            mcc.cie.sbc_info.max_bitpool = 250;     /* allows high-bitpool "SBC XQ" phones */
            mcc.cie.sbc_info.min_bitpool = 2;
            esp_a2d_sink_register_stream_endpoint(0, &mcc);
        }
        break;
    case ESP_A2D_CONNECTION_STATE_EVT:
        if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            s_connected = true;
            memcpy(s_peer, p->conn_stat.remote_bda, sizeof(s_peer));
            phones_touch(s_peer);
            esp_bt_gap_read_remote_name(s_peer);
            s_pair_until = 0;                      /* a phone joined: close the window */
            s_next_at = 0;
            ESP_LOGI(TAG, "phone connected");
            apply_scan_mode();
        } else if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            s_connected = false; s_streaming = false; s_reset_buf = true;
            send(ZL_PEER, "", 0);
            send_audio();
            ESP_LOGI(TAG, "phone disconnected");
            if (s_next_at) s_next_at = esp_timer_get_time() + 700000;    /* give the new phone a moment to come by itself */
            apply_scan_mode();
        }
        break;
    case ESP_A2D_AUDIO_STATE_EVT:
        s_streaming = p->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED;
        if (!s_streaming) s_reset_buf = true;
        send_audio();
        send_state();
        break;
    case ESP_A2D_AUDIO_CFG_EVT:
        if (p->audio_cfg.mcc.type == ESP_A2D_MCT_SBC) {
            uint8_t sf = p->audio_cfg.mcc.cie.sbc_info.samp_freq;
            s_in_rate = (sf & ESP_A2D_SBC_CIE_SF_48K) ? 48000 : (sf & ESP_A2D_SBC_CIE_SF_44K) ? 44100 :
                        (sf & ESP_A2D_SBC_CIE_SF_32K) ? 32000 : 16000;
            s_in_ch = (p->audio_cfg.mcc.cie.sbc_info.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) ? 1 : 2;
            s_reset_buf = true;
            ESP_LOGI(TAG, "SBC %lu Hz, %u ch", (unsigned long)s_in_rate, s_in_ch);
            send_audio();
        }
        break;
    default: break;
    }
}

/* ================= I2S output (S3 is the clock master) ================= */
static i2s_chan_handle_t s_tx;
static volatile uint32_t s_dma_frames;
static bool s_clock_wild;
static volatile uint32_t s_rs_us;           /* resampler time for the last 5 ms block */                   /* clock far above the expected rate: noise */      /* frames the S3's clock actually shifted out */

static SemaphoreHandle_t s_sent;            /* one count per DMA buffer the S3's clock has sent */

static bool IRAM_ATTR on_sent(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx)
{
    s_dma_frames += e->size / (2 * sizeof(int32_t));
    BaseType_t woke = pdFALSE;
    xSemaphoreGiveFromISR(s_sent, &woke);
    return woke == pdTRUE;
}

__attribute__((unused)) static void i2s_start(uint32_t rate)
{
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_SLAVE);
    cc.dma_desc_num = 4;
    cc.dma_frame_num = 240;
    cc.auto_clear_after_cb = true;          /* silence if we ever fall behind */
    ESP_ERROR_CHECK(i2s_new_channel(&cc, &s_tx, NULL));
    i2s_std_config_t sc = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = { .mclk = I2S_GPIO_UNUSED, .bclk = PIN_I2S_BCK, .ws = PIN_I2S_WS,
                      .dout = PIN_I2S_DOUT, .din = I2S_GPIO_UNUSED },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_tx, &sc));
    if (!s_sent) s_sent = xSemaphoreCreateCounting(8, 0);
    i2s_event_callbacks_t cb = { .on_sent = on_sent };
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(s_tx, &cb, NULL));
    ESP_ERROR_CHECK(i2s_channel_enable(s_tx));
}

static void i2s_set_rate(uint32_t rate)
{
    i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    i2s_channel_disable(s_tx);
    i2s_channel_reconfig_std_clock(s_tx, &clk);
    i2s_channel_enable(s_tx);
}

__attribute__((unused)) static void audio_task(void *arg)
{
    static int32_t out[2 * 96 * BLOCK_MS];
    bool playing = false;
    float fill_avg = 0, integ = 0;
    int64_t last_stats = 0;
    for (;;) {
        if (s_new_rate) { s_out_rate = s_new_rate; s_new_rate = 0; i2s_set_rate(s_out_rate); s_reset_buf = true; }
        uint32_t out_rate = s_out_rate, in_rate = s_in_rate;
        size_t n = out_rate * BLOCK_MS / 1000;
        int32_t target = in_rate * s_target_ms / 1000;

        if (s_reset_buf) {                    /* new stream, new format or a pause: start clean */
            s_reset_buf = false;
            s_ring.base = s_ring.head + RS_HIST; s_ring.frac = 0;
            playing = false; integ = 0;
        }
        int32_t fill = rs_fill(&s_ring);
        if (!playing && s_streaming && fill >= target) { playing = true; fill_avg = fill; }

        if (playing && fill > target * 3 / 2) {
            /* far too much buffered (the phone's start-up burst): skip the excess once, instead of
               dropping packets at the input over and over */
            s_ring.base += (uint32_t)(fill - target);
            fill_avg = target; integ = 0;
            fill = target;
        }
        if (playing) {
            /* PI loop: keep the buffer at its target by trimming the ratio by a few ppm */
            float dt = BLOCK_MS / 1000.0f;
            fill_avg += (fill - fill_avg) * (dt / 2.0f);                /* 2 s smoothing */
            float err = (fill_avg - target) / (float)target;
            integ += 50.0f * err * dt;
            if (integ > 800) integ = 800; else if (integ < -800) integ = -800;
            float ppm = 500.0f * err + integ;
            if (ppm > 1000) ppm = 1000; else if (ppm < -1000) ppm = -1000;
            s_ppm = (int32_t)ppm;
            double ratio = (double)in_rate / out_rate * (1.0 + ppm * 1e-6);
            uint64_t step = (uint64_t)(ratio * 4294967296.0);
            int64_t c0 = esp_timer_get_time();
            size_t got = rs_process(&s_ring, step, out, n, OUT_GAIN);
            s_rs_us = (uint32_t)(esp_timer_get_time() - c0);
            if (got < n) {                    /* ran dry: refill before playing again */
                if (s_streaming) s_underruns++;
                playing = false;
                s_ring.base = s_ring.head + RS_HIST; s_ring.frac = 0;
            }
        } else {
            memset(out, 0, n * 2 * sizeof(int32_t));
        }
        s_fill_pct = target ? (uint16_t)(fill * 100 / target) : 0;
        size_t wr = 0;
        int64_t w0 = esp_timer_get_time();
        if (i2s_channel_write(s_tx, out, n * 2 * sizeof(int32_t), &wr, pdMS_TO_TICKS(50)) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));     /* S3 not clocking yet */
        }
        /* The S3's bit clock paces this loop: once the DMA is full, each write waits for it. Only if
           the clock itself runs far too fast (noise on a loose wire) do we give way, so the link
           task never starves. Instant writes alone mean nothing: they are how we catch up. */
        {
            static uint32_t g0; static int64_t gt0;
            int64_t t = esp_timer_get_time();
            if (t - gt0 >= 100000) {
                uint32_t f = s_dma_frames;
                s_clock_wild = gt0 && (uint64_t)(f - g0) * 1000000 > (uint64_t)(t - gt0) * out_rate * 3 / 2;
                g0 = f; gt0 = t;
            }
            if (s_clock_wild) vTaskDelay(1);
        }
        /* Pace the loop by what the DMA has really sent: the write alone does not always wait on this
           chip, and a loop that never waits starves the link task. One take per 240-frame DMA buffer;
           when we are behind, the counts are already there and we catch up at once. */
        for (size_t k = n / 240 ? n / 240 : 1; k; k--) xSemaphoreTake(s_sent, pdMS_TO_TICKS(50));
        {
            static uint32_t f0; static int64_t t0, last_warn;
            int64_t t = esp_timer_get_time();
            if (!t0) { t0 = t; f0 = s_dma_frames; }
            if (t - t0 >= 2000000) {
                uint32_t f = s_dma_frames;
                uint32_t fps = (uint32_t)((uint64_t)(f - f0) * 1000000 / (uint64_t)(t - t0));
                if ((fps > out_rate + out_rate / 20 || fps < out_rate - out_rate / 20) && t - last_warn > 10000000) {
                    last_warn = t;
                    if (fps) ESP_LOGW(TAG, "clock from the S3 runs at %lu frames/s, expected %lu: check the BCK and WS wires",
                                      (unsigned long)fps, (unsigned long)out_rate);
                    else ESP_LOGW(TAG, "no clock from the S3: check the BCK and WS wires");
                } else if (t - last_warn > 30000000) {
                    last_warn = t;
                    ESP_LOGI(TAG, "clock from the S3: %lu frames/s (good); resampler %lu us per 5 ms block, %lu dropped, %lu ran dry",
                             (unsigned long)fps, (unsigned long)s_rs_us, (unsigned long)s_overruns, (unsigned long)s_underruns);
                }
                f0 = f; t0 = t;
            }
        }

        int64_t now = esp_timer_get_time();
        if (now - last_stats > 1000000) {
            last_stats = now;
            zl_stats_t z = { .underruns = s_underruns, .overruns = s_overruns, .ppm = s_ppm, .fill_pct = s_fill_pct };
            send(ZL_STATS, &z, sizeof(z));
        }
    }
}

/* ================= commands from the S3 ================= */
static void on_frame(uint8_t type, const uint8_t *p, size_t n, void *ctx)
{
    switch (type) {
    case ZL_HELLO_REQ: {
        char v[32] = {0};
        strncpy(v, esp_app_get_description()->version, sizeof(v));
        send(ZL_HELLO, v, sizeof(v));
        send_state();
        break;
    }
    case ZL_SET_NAME:
        if (n && n < sizeof(s_name) && (n != strlen(s_name) || memcmp(p, s_name, n))) {
            memcpy(s_name, p, n); s_name[n] = 0;
            esp_bt_gap_set_device_name(s_name);
            ESP_LOGI(TAG, "name \"%s\"", s_name);
        }
        break;
    case ZL_SET_RATE: {
        uint32_t r; if (n < 4) break;
        memcpy(&r, p, 4);
        if ((r == 48000 || r == 96000) && r != s_out_rate) s_new_rate = r;
        break;
    }
    case ZL_PAIR: {
        uint16_t sec; if (n < 2) break;
        memcpy(&sec, p, 2);
        s_pair_until = sec ? esp_timer_get_time() + (int64_t)sec * 1000000 : 0;
        /* a connected phone stays and keeps playing; it goes only when a new one has paired (gap_cb) */
        if (sec) ESP_LOGI(TAG, "pairing open %u s", sec); else ESP_LOGI(TAG, "pairing closed");
        apply_scan_mode();
        break;
    }
    case ZL_CMD:
        if (n < 1) break;
        switch (p[0]) {
        case ZL_CMD_PLAY: passthrough(ESP_AVRC_PT_CMD_PLAY); break;
        case ZL_CMD_PAUSE: passthrough(ESP_AVRC_PT_CMD_PAUSE); break;
        case ZL_CMD_NEXT: passthrough(ESP_AVRC_PT_CMD_FORWARD); break;
        case ZL_CMD_PREV: passthrough(ESP_AVRC_PT_CMD_BACKWARD); break;
        case ZL_CMD_DISCONNECT: if (s_connected) esp_a2d_sink_disconnect(s_peer); break;
        case ZL_CMD_FORGET_ALL: if (s_connected) esp_a2d_sink_disconnect(s_peer); phones_forget_all(); break;
        case ZL_CMD_SLEEP: s_asleep = true; if (s_connected) esp_a2d_sink_disconnect(s_peer); apply_scan_mode(); break;
        case ZL_CMD_WAKE: s_asleep = false; apply_scan_mode(); break;
        }
        break;
    case ZL_SET_VOL:
        if (n >= 1) set_volume_from_box(p[0]);
        break;
    default: break;
    }
}

#if CONFIG_ZAMP_BT_DEVKIT
#include <math.h>
#include <stdlib.h>
static void devkit_show(uint8_t type, const uint8_t *p, size_t n)
{
    static const char *st[] = { "idle (known phones can connect)", "PAIRING - visible to new phones", "phone connected",
                                "phone streaming", "asleep" };
    char t[ZLINK_MAX_PAYLOAD + 1];
    size_t k = n < sizeof(t) - 1 ? n : sizeof(t) - 1;
    switch (type) {
    case ZL_HELLO: printf(">> version %.32s\n", (const char *)p); break;
    case ZL_STATE: if (n && p[0] < 5) printf(">> state: %s\n", st[p[0]]); break;
    case ZL_PEER: memcpy(t, p, k); t[k] = 0; printf(">> phone: %s\n", k ? t : "(none)"); break;
    case ZL_AUDIO: { uint32_t r = 0; if (n >= 5) memcpy(&r, p + 1, 4);
                     printf(">> audio %s, %lu Hz\n", n && p[0] ? "STARTED" : "stopped", (unsigned long)r); break; }
    case ZL_VOL: if (n) printf(">> phone volume %d %%\n", (p[0] * 100 + 63) / 127); break;
    case ZL_META: if (n) { k = n - 1 < sizeof(t) - 1 ? n - 1 : sizeof(t) - 1; memcpy(t, p + 1, k); t[k] = 0;
                   printf(">> %s: %s\n", p[0] == ZL_META_TITLE ? "title" : p[0] == ZL_META_ARTIST ? "artist" : "album", t); } break;
    default: break;
    }
}

static void devkit_meter_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        if (!s_streaming) { s_peak = 0; s_frames_in = 0; continue; }
        int32_t pk = s_peak; uint32_t fr = s_frames_in; s_peak = 0; s_frames_in = 0;
        printf(">> music arriving: %lu frames/s, peak %.1f dBFS\n", (unsigned long)(fr / 2),
               pk ? 20 * log10f(pk / 32768.0f) : -99.0f);
    }
}

static void devkit_help(void)
{
    printf("\nZumungo Bluetooth test. Type a command and press Enter:\n"
           "  pair       make it visible to phones for 2 minutes\n"
           "  play | pause | next | prev\n"
           "  vol 0-100  set volume (your phone's slider should follow)\n"
           "  name TEXT  rename it, e.g. name Zumungo Kitchen\n"
           "  forget     forget all paired phones\n"
           "  sleep | wake\n"
           "  status\n\n");
}

static void devkit_cmd(char *l)
{
    uint8_t c;
    if (!strcmp(l, "pair")) { uint16_t s = 120; on_frame(ZL_PAIR, (uint8_t *)&s, 2, NULL); }
    else if (!strcmp(l, "play")) { c = ZL_CMD_PLAY; on_frame(ZL_CMD, &c, 1, NULL); }
    else if (!strcmp(l, "pause")) { c = ZL_CMD_PAUSE; on_frame(ZL_CMD, &c, 1, NULL); }
    else if (!strcmp(l, "next")) { c = ZL_CMD_NEXT; on_frame(ZL_CMD, &c, 1, NULL); }
    else if (!strcmp(l, "prev")) { c = ZL_CMD_PREV; on_frame(ZL_CMD, &c, 1, NULL); }
    else if (!strcmp(l, "forget")) { c = ZL_CMD_FORGET_ALL; on_frame(ZL_CMD, &c, 1, NULL); }
    else if (!strcmp(l, "sleep")) { c = ZL_CMD_SLEEP; on_frame(ZL_CMD, &c, 1, NULL); }
    else if (!strcmp(l, "wake")) { c = ZL_CMD_WAKE; on_frame(ZL_CMD, &c, 1, NULL); }
    else if (!strncmp(l, "vol ", 4)) { int v = atoi(l + 4); if (v < 0) v = 0; if (v > 100) v = 100;
                                       c = (v * 127 + 50) / 100; on_frame(ZL_SET_VOL, &c, 1, NULL);
                                       printf(">> volume %d %% sent to the phone\n", v); }
    else if (!strncmp(l, "name ", 5)) on_frame(ZL_SET_NAME, (uint8_t *)l + 5, strlen(l + 5), NULL);
    else if (!strcmp(l, "status")) {
        on_frame(ZL_HELLO_REQ, NULL, 0, NULL);
        printf(">> name \"%s\", %d phone(s) remembered, %lu bytes free\n", s_name, esp_bt_gap_get_bond_device_num(),
               (unsigned long)esp_get_free_heap_size());
    }
    else if (*l) devkit_help();
}

static void link_task(void *arg)
{
    char line[80]; size_t n = 0; uint8_t ch;
    vTaskDelay(pdMS_TO_TICKS(1500));
    devkit_help();
    for (;;) {
        if (uart_read_bytes(LINK_UART, &ch, 1, pdMS_TO_TICKS(100)) == 1) {
            if (ch == '\r' || ch == '\n') { line[n] = 0; if (n) { printf("%s\n", line); devkit_cmd(line); } n = 0; }
            else if (n < sizeof(line) - 1) line[n++] = ch;
        }
        if (s_pair_until && esp_timer_get_time() > s_pair_until) { s_pair_until = 0; ESP_LOGI(TAG, "pairing window closed"); apply_scan_mode(); }
    }
}
#else
static void link_task(void *arg)
{
    static zlink_rx_t rx;
    uint8_t buf[128];
    for (;;) {
        int n = uart_read_bytes(LINK_UART, buf, sizeof(buf), pdMS_TO_TICKS(100));
        if (n > 0) zlink_feed(&rx, buf, n, on_frame, NULL);
#if CONFIG_ZAMP_BT_LINK_RX2TX2
        {   /* wiring test: say every 5 s what arrives from the S3 */
            static uint32_t bytes; static int64_t t;
            if (n > 0) bytes += n;
            if (esp_timer_get_time() - t > 5000000) {
                t = esp_timer_get_time();
                ESP_LOGI(TAG, "link: %lu bytes from the S3 so far, %lu bad frames", (unsigned long)bytes, (unsigned long)rx.bad);
            }
        }
#endif
        if (s_next_at && esp_timer_get_time() > s_next_at) {         /* call the phone that has just paired */
            s_next_at = 0;
            if (!s_connected) { ESP_LOGI(TAG, "connecting to the new phone"); esp_a2d_sink_connect(s_next); }
        }
        if (s_pair_until && esp_timer_get_time() > s_pair_until) {   /* window over */
            s_pair_until = 0;
            ESP_LOGI(TAG, "pairing window closed");
            apply_scan_mode();
        }
    }
}
#endif

/* ================= start-up ================= */
void app_main(void)
{
#if CONFIG_ZAMP_BT_DEVKIT
    const int baud = 115200;                 /* plain text on the dev board's USB port */
#else
    const int baud = ZLINK_BAUD;
#endif
    uart_config_t uc = { .baud_rate = baud, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
                         .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT };
    ESP_ERROR_CHECK(uart_driver_install(LINK_UART, 1024, 4096, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(LINK_UART, &uc));
    ESP_ERROR_CHECK(uart_set_pin(LINK_UART, PIN_LINK_TX, PIN_LINK_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
#if !CONFIG_ZAMP_BT_DEVKIT
    esp_log_set_vprintf(log_to_link);
#endif
    ESP_LOGI(TAG, "Bluetooth receiver %s starting", esp_app_get_description()->version);

    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) { nvs_flash_erase(); nvs_flash_init(); }

    rs_init();
    xTaskCreatePinnedToCore(link_task, "link", 4096, NULL, 10, NULL, 1);

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));
    esp_bt_controller_config_t bc = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bc));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    esp_bluedroid_config_t bd = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    bd.ssp_en = true;
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bd));
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_IO;          /* phone shows a number + "Pair"; we confirm in the window */
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(iocap));
    esp_bt_pin_code_t pin = {0};
    esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_VARIABLE, 0, pin);
    esp_bt_gap_register_callback(gap_cb);
    esp_bt_gap_set_device_name(s_name);
    esp_bt_cod_t cod = { .major = ESP_BT_COD_MAJOR_DEV_AV, .minor = 0x05 /* loudspeaker */,
                         .service = ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_AUDIO };
    esp_bt_gap_set_cod(cod, ESP_BT_SET_COD_ALL);

    /* AVRCP before A2DP, as the stack requires */
    esp_avrc_ct_register_callback(ct_cb);
    ESP_ERROR_CHECK(esp_avrc_ct_init());
    esp_avrc_tg_register_callback(tg_cb);
    ESP_ERROR_CHECK(esp_avrc_tg_init());
    esp_avrc_rn_evt_cap_mask_t caps = {0};
    esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &caps, ESP_AVRC_RN_VOLUME_CHANGE);
    esp_avrc_tg_set_rn_evt_cap(&caps);

    esp_a2d_register_callback(a2d_cb);
    esp_a2d_sink_register_data_callback(a2d_data_cb);
    ESP_ERROR_CHECK(esp_a2d_sink_init());

    /* jitter buffer last, so the Bluetooth stack gets its memory first */
    for (uint32_t f = RING_MAX; f >= 2048 && !s_ring_frames; f /= 2) {
        s_ring.buf = heap_caps_malloc(f * 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (s_ring.buf) { s_ring.mask = f - 1; s_ring_frames = f; }
    }
    if (!s_ring_frames) { ESP_LOGE(TAG, "no memory for the audio buffer"); }
    else {
        if (s_ring_frames < RING_MAX) s_target_ms = (int)(s_ring_frames * 1000 / 48000 / 2);
        ESP_LOGI(TAG, "audio buffer %lu frames, target %d ms", (unsigned long)s_ring_frames, s_target_ms);
#if CONFIG_ZAMP_BT_DEVKIT
        xTaskCreatePinnedToCore(devkit_meter_task, "meter", 3072, NULL, 5, NULL, 1);
#else
        i2s_start(s_out_rate);
        xTaskCreatePinnedToCore(audio_task, "audio", 4096, NULL, 20, NULL, 1);
#endif
    }
    apply_scan_mode();
    ESP_LOGI(TAG, "ready, %lu bytes free, largest block %u", (unsigned long)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}
