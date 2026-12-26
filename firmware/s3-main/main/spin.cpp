/*
 * Sendspin player: Music Assistant's own protocol for synchronized multi-room audio.
 *
 * The box runs a Sendspin client (sendspin-cpp) as a WebSocket server on port 8928 and announces it
 * over mDNS (_sendspin._tcp, path /sendspin); Music Assistant finds it and connects. The library
 * decodes FLAC/Opus/PCM and times every sample against the server clock. This file is the sink:
 * decoded PCM goes into a small float ring, the audio task pulls it through the resampler to the
 * DAC rate, and reports back how many frames were played and when they will be heard, which is
 * what keeps all rooms in step.
 *
 * Library release 0.8.0 speaks the Sendspin protocol of Music Assistant 2.10; 1.0.0-rc1 servers
 * (Music Assistant 2.11) need a newer library.
 */
#include <string.h>
#include <atomic>
#include <string>
#include "sendspin/client.h"
#include "sendspin/player_role.h"
#include "sendspin/controller_role.h"
#include "sendspin/metadata_role.h"

extern "C" {
#include "zamp.h"
#include "ap_zamp.h"
#include "zspot.h"
#include "zcore.h"
#include "zlink.h"
#include "resampler.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "mdns.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
}

using namespace sendspin;

static const char *TAG = "spin";

/* Sink ring: kept short (about 85 ms) so the library's timing corrections reach the speaker quickly. */
#define RING_FRAMES 4096
/* From the moment the audio task takes a block until it is heard: 6 DMA blocks of 5 ms queued
   ahead of it, the block itself, the limiter's one block of look-ahead, and half the resampler's filter. Same on every box, so rooms stay
   in step with each other; the user's per-room delay in Music Assistant covers speaker distance. */
#define OUT_LATENCY_US (40000)

static rs_ringf_t s_ring;
static uint32_t s_out_rate = 48000;
static std::atomic<bool> s_active{false};        /* a stream is open and this box plays it */
static std::atomic<uint8_t> s_own{0};            /* the box plays its own source: bit 0 radio, bit 1 Bluetooth */
#define s_yield_now() (s_own.load() != 0)
static std::atomic<bool> s_flush{false};          /* drop what is in the ring (audio task does it) */
static std::atomic<uint32_t> s_rate{44100};
static std::atomic<uint8_t> s_bytes{2}, s_ch{2};
static std::atomic<bool> s_connected{false};

static SendspinClient *s_client;
static PlayerRole *s_player;
static ControllerRole *s_ctrl;
static SemaphoreHandle_t s_md_lock;
static char s_title[96], s_artist[64], s_album[64], s_art[200];
/* controller side, copied out of the library on its own task every 200 ms (under s_md_lock) */
static spin_ctl_t s_ctl;
static QueueHandle_t s_cmd_q;                     /* spin_cmd_t from the page, keys, Home Assistant */
typedef struct { int cmd; int32_t arg; } spin_cmd_t;

/* ---------------- audio task side ---------------- */
static std::atomic<uint32_t> s_stat_used{0}, s_stat_dry{0}, s_skips{0}, s_skips_ms{0};
extern "C" void sendspin_lost_sync(int64_t us) { s_skips++; s_skips_ms += (uint32_t)((us < 0 ? -us : us) / 1000); }
extern "C" void spin_skips(uint32_t *n, uint32_t *ms) { *n = s_skips.load(); *ms = s_skips_ms.load(); }
static inline bool rs_filli_ok(void) { return rs_fillf(&s_ring) > RS_HIST; }
static size_t render(float *lr, size_t frames)
{
    if (s_flush.exchange(false)) {
        s_ring.base = s_ring.head; s_ring.frac = 0;
    }
    if (!s_active.load() || s_yield_now()) return 0;
    uint64_t step = (uint64_t)((double)s_rate.load() / s_out_rate * 4294967296.0);
    uint32_t before = s_ring.base;
    size_t got = rs_filli_ok() ? rs_processf(&s_ring, step, lr, frames) : 0;
    uint32_t used = s_ring.base - before;
    s_stat_used += used;
    if (got < frames) s_stat_dry++;
    /* Report every block, even an empty one: the library predicts when the next sample will be
       heard from the latest report, so a block of silence must move that prediction on too. */
    if (s_player)
        s_player->notify_audio_played(used, esp_timer_get_time() + OUT_LATENCY_US);
    return got;
}

/* ---------------- library threads ---------------- */
namespace {   /* file-private: the class names here (Player...) also exist in other libraries */
struct Player : PlayerRoleListener {
    size_t on_audio_write(uint8_t *data, size_t length, uint32_t timeout_ms) override
    {
        const size_t fb = (size_t)s_bytes.load() * s_ch.load();
        if (!fb) return length;
        if (s_yield_now()) {                        /* another source has the speaker: let time pass */
            vTaskDelay(pdMS_TO_TICKS(length / fb * 1000 / (s_rate.load() ? s_rate.load() : 44100) + 1));
            return length / fb * fb;
        }
        const int bytes = s_bytes.load(), ch = s_ch.load();
        const float scale = 1.0f / 2147483648.0f;
        size_t frames = length / fb, f = 0;
        int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
        while (f < frames) {
            uint32_t used = s_ring.head - (s_ring.base - RS_HIST);
            int32_t space = (int32_t)(s_ring.mask + 1) - 64 - (int32_t)used;
            if (space <= 0) {
                if (esp_timer_get_time() >= deadline) break;
                vTaskDelay(pdMS_TO_TICKS(3));
                continue;
            }
            size_t k = frames - f < (size_t)space ? frames - f : (size_t)space;
            uint32_t h = s_ring.head;
            for (size_t i = 0; i < k; i++, f++) {
                const uint8_t *p = data + f * fb;
                float v[2] = { 0, 0 };
                for (int c = 0; c < ch && c < 2; c++, p += bytes) {
                    int32_t s;
                    if (bytes == 2) s = (int32_t)((uint32_t)p[1] << 24 | (uint32_t)p[0] << 16);
                    else if (bytes == 3) s = (int32_t)((uint32_t)p[2] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 8);
                    else s = (int32_t)((uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]);
                    v[c] = s * scale;
                }
                if (ch == 1) v[1] = v[0];
                float *dst = s_ring.buf[(h + i) & s_ring.mask];
                dst[0] = v[0]; dst[1] = v[1];
            }
            __atomic_thread_fence(__ATOMIC_RELEASE);
            s_ring.head = h + k;
        }
        return f * fb;
    }

    /* main loop thread (spin task) from here on */
    void on_stream_start() override
    {
        const auto &p = s_player->get_current_stream_params();
        uint32_t rate = p.sample_rate.value_or(44100);
        uint8_t bits = p.bit_depth.value_or(16), ch = p.channels.value_or(2);
        s_rate = rate; s_bytes = (uint8_t)((bits + 7) / 8); s_ch = ch;
        s_flush = true;
        s_active = true;
        ESP_LOGI(TAG, "stream: %lu Hz, %u bit, %u ch", (unsigned long)rate, bits, ch);
        /* the most recently started source wins: music started for this room from the server */
        s_own = 0;
        ap_yield(true); zs_yield(true); dlna_yield(true);
        zc_radio_stop();
        slim_pause();
        bt_status_t b; btlink_get(&b);
        if (b.streaming) btlink_cmd(ZL_CMD_PAUSE);
        zc_notify();
    }
    void on_stream_end() override
    {
        s_active = false;
        s_flush = true;
        ESP_LOGI(TAG, "stream ended");
        zc_notify();
    }
    void on_volume_changed(uint8_t volume) override { net_set_volume(volume); }
    void on_mute_changed(bool muted) override { net_set_mute(muted); }
};

struct Meta : MetadataRoleListener {
    void on_metadata(const ServerMetadataStateObject &md) override
    {
        xSemaphoreTake(s_md_lock, portMAX_DELAY);
        strlcpy(s_title, md.title.value_or("").c_str(), sizeof(s_title));
        strlcpy(s_artist, md.artist.value_or("").c_str(), sizeof(s_artist));
        strlcpy(s_album, md.album.value_or("").c_str(), sizeof(s_album));
        strlcpy(s_art, md.artwork_url.value_or("").c_str(), sizeof(s_art));
        xSemaphoreGive(s_md_lock);
        zc_notify();
    }
    void on_metadata_clear() override
    {
        xSemaphoreTake(s_md_lock, portMAX_DELAY);
        s_title[0] = s_artist[0] = s_album[0] = s_art[0] = 0;
        xSemaphoreGive(s_md_lock);
        zc_notify();
    }
};

struct Net : SendspinNetworkProvider {
    bool is_network_ready() override { return zc_wifi_state() == ZC_WIFI_CONNECTED; }
};

struct Store : SendspinPersistenceProvider {
    static bool put(const char *k, uint32_t v)
    {
        nvs_handle_t h;
        if (nvs_open("spin", NVS_READWRITE, &h) != ESP_OK) return false;
        bool ok = nvs_set_u32(h, k, v) == ESP_OK && nvs_commit(h) == ESP_OK;
        nvs_close(h);
        return ok;
    }
    static std::optional<uint32_t> get(const char *k)
    {
        nvs_handle_t h; uint32_t v;
        if (nvs_open("spin", NVS_READONLY, &h) != ESP_OK) return std::nullopt;
        bool ok = nvs_get_u32(h, k, &v) == ESP_OK;
        nvs_close(h);
        return ok ? std::optional<uint32_t>(v) : std::nullopt;
    }
    bool save_last_server_hash(uint32_t hash) override { return put("srv", hash); }
    std::optional<uint32_t> load_last_server_hash() override { return get("srv"); }
    bool save_static_delay(uint16_t d) override { return put("dly", d); }
    std::optional<uint16_t> load_static_delay() override
    {
        auto v = get("dly");
        return v ? std::optional<uint16_t>((uint16_t)*v) : std::nullopt;
    }
};

struct Events : SendspinClientListener {
    /* The box runs on mains power: Wi-Fi power save stays off all the time (zc_wifi), so other
       sources (AirPlay over UDP above all) never lose packets while the radio dozes. */
    void on_request_high_performance() override {}
    void on_release_high_performance() override {}
};
}  // namespace (these names must not clash with other files: see zspot.cpp)

static Player s_player_l;
static Meta s_meta_l;
static Net s_net;
static Store s_store;
static Events s_events;

/* ---------------- main loop ---------------- */
static void spin_task(void *arg)
{
    char id[18], name[48];
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(id, sizeof(id), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    zc_full_name(name, sizeof(name));

    SendspinClientConfig cfg;
    cfg.client_id = id;
    cfg.name = name;
    cfg.product_name = "Zumungo Streamer-Amp";
    cfg.manufacturer = "Zumungo";
    cfg.software_version = esp_app_get_description()->version;
    cfg.mac_address = id;
    cfg.httpd_psram_stack = true;
    cfg.json_arena_size = 0;                          /* internal RAM is scarce: parse in PSRAM */
    s_client = new SendspinClient(std::move(cfg));

    PlayerRoleConfig pc;
    pc.audio_formats = {
        { SendspinCodecFormat::FLAC, 2, 48000, 24 }, { SendspinCodecFormat::FLAC, 2, 44100, 24 },
        { SendspinCodecFormat::FLAC, 2, 48000, 16 }, { SendspinCodecFormat::FLAC, 2, 44100, 16 },
        { SendspinCodecFormat::OPUS, 2, 48000, 16 },
        { SendspinCodecFormat::PCM, 2, 48000, 16 }, { SendspinCodecFormat::PCM, 2, 44100, 16 },
    };
    pc.audio_buffer_capacity = 1536 * 1024;            /* encoded audio, PSRAM: the server sends several seconds ahead in bursts */
    pc.psram_stack = true;
    pc.fixed_delay_us = 0;
    auto &player = s_client->add_player(std::move(pc));
    s_player = &player;
    s_ctrl = &s_client->add_controller();
    auto &meta = s_client->add_metadata();
    MetadataRole *md = &meta;

    player.set_listener(&s_player_l);
    meta.set_listener(&s_meta_l);
    s_client->set_listener(&s_events);
    s_client->set_network_provider(&s_net);
    s_client->set_persistence_provider(&s_store);
    player.update_volume((uint8_t)audio_get_volume());
    player.update_muted(audio_get_mute());

    if (!s_client->start()) {
        ESP_LOGE(TAG, "Sendspin did not start");
        vTaskDelete(NULL);
        return;
    }

    bool announced = false, was_connected = false, was_yield = false;
    int64_t ext_since = 0;
    int last_vol = audio_get_volume(); bool last_mute = audio_get_mute();
    char last_name[48]; strlcpy(last_name, name, sizeof(last_name));
    int64_t next_check = 0;
    for (;;) {
        s_client->loop();
        int64_t now = esp_timer_get_time();
        /* buttons: sent from this task, the only one that may talk to the library */
        spin_cmd_t c;
        while (s_cmd_q && xQueueReceive(s_cmd_q, &c, 0) == pdTRUE && s_client->is_connected()) {
            ClientCommandControllerObject o{};
            bool ok = true;
            switch (c.cmd) {
            case ZC_TR_PLAY:    o.command = SendspinControllerCommand::PLAY; break;
            case ZC_TR_PAUSE:   o.command = SendspinControllerCommand::PAUSE; break;
            case ZC_TR_STOP:    o.command = SendspinControllerCommand::STOP; break;
            case ZC_TR_NEXT:    o.command = SendspinControllerCommand::NEXT; break;
            case ZC_TR_PREV:    o.command = SendspinControllerCommand::PREVIOUS; break;
            case ZC_TR_SHUFFLE: o.command = c.arg ? SendspinControllerCommand::SHUFFLE : SendspinControllerCommand::UNSHUFFLE; break;
            case ZC_TR_REPEAT:  o.command = c.arg == 1 ? SendspinControllerCommand::REPEAT_ONE :
                                            c.arg == 2 ? SendspinControllerCommand::REPEAT_ALL : SendspinControllerCommand::REPEAT_OFF; break;
            case ZC_TR_SEEK:    o.command = SendspinControllerCommand::SEEK; o.position_ms = (uint32_t)(c.arg < 0 ? 0 : c.arg); break;
            default: ok = false;
            }
            if (ok) { s_ctrl->send_command(o); ESP_LOGI(TAG, "command %d sent to the music server", c.cmd); }
        }
        if (now >= next_check) {
            next_check = now + 200000;
            {   /* what the server's controller allows, and where the track is */
                const ServerStateControllerObject &cs = s_ctrl->get_controller_state();
                spin_ctl_t k = {};
                k.connected = s_client->is_connected();
                for (auto sc : cs.supported_commands) {
                    switch (sc) {
                    case SendspinControllerCommand::PLAY:     k.caps |= ZC_CAP(ZC_TR_PLAY); break;
                    case SendspinControllerCommand::PAUSE:    k.caps |= ZC_CAP(ZC_TR_PAUSE); break;
                    case SendspinControllerCommand::STOP:     k.caps |= ZC_CAP(ZC_TR_STOP); break;
                    case SendspinControllerCommand::NEXT:     k.caps |= ZC_CAP(ZC_TR_NEXT); break;
                    case SendspinControllerCommand::PREVIOUS: k.caps |= ZC_CAP(ZC_TR_PREV); break;
                    case SendspinControllerCommand::SHUFFLE:
                    case SendspinControllerCommand::UNSHUFFLE: k.caps |= ZC_CAP(ZC_TR_SHUFFLE); break;
                    case SendspinControllerCommand::REPEAT_OFF:
                    case SendspinControllerCommand::REPEAT_ONE:
                    case SendspinControllerCommand::REPEAT_ALL: k.caps |= ZC_CAP(ZC_TR_REPEAT); break;
                    case SendspinControllerCommand::SEEK:     k.caps |= ZC_CAP(ZC_TR_SEEK); break;
                    default: break;
                    }
                }
                k.shuffle = cs.shuffle;
                k.repeat = cs.repeat == SendspinRepeatMode::ONE ? 1 : cs.repeat == SendspinRepeatMode::ALL ? 2 : 0;
                k.seek_max_ms = cs.seek_max_ms.value_or(0);
                k.pos_ms = md->get_track_progress_ms();
                k.dur_ms = md->get_track_duration_ms();
                auto ps = s_client->get_group_state().playback_state;
                k.group_playing = ps && *ps == SendspinPlaybackState::PLAYING;
                static uint16_t last_caps = 0xFFFF;
                if (k.caps != last_caps) { last_caps = k.caps; ESP_LOGI(TAG, "music server allows buttons 0x%03x", k.caps); }
                xSemaphoreTake(s_md_lock, portMAX_DELAY);
                s_ctl = k;
                xSemaphoreGive(s_md_lock);
            }
            if (!announced && zc_wifi_state() == ZC_WIFI_CONNECTED) {
                mdns_txt_item_t txt[] = { { "path", "/sendspin" } };
                char inst[48]; zc_full_name(inst, sizeof(inst));
                if (mdns_service_add(inst, "_sendspin", "_tcp", 8928, txt, 1) == ESP_OK) {
                    announced = true;
                    ESP_LOGI(TAG, "announced on mDNS as \"%s\"", inst);
                }
            }
            bool c = s_client->is_connected();
            if (c != was_connected) {
                was_connected = c;
                s_connected = c;
                ESP_LOGI(TAG, "music server %s", c ? "connected" : "disconnected");
                zc_notify();
            }
            /* the box's own volume and mute (keys, page, Home Assistant) go back to the server */
            int v = audio_get_volume(); bool m = audio_get_mute();
            if (v != last_vol) { last_vol = v; player.update_volume((uint8_t)v); }
            if (m != last_mute) { last_mute = m; player.update_muted(m); }
            /* The box started its own source (radio, Bluetooth). If music from the server is playing,
               say "external source" just long enough for the server to end that stream, then report
               back as available: while "external", the server would hold back any new music, and the
               rule is that the newest request wins, so music sent afterwards must reach the box and
               take over (on_stream_start stops the box's own source). */
            bool y = s_yield_now();
            if (y && !was_yield) {
                s_flush = true;
                if (s_active.load()) {
                    s_client->update_state(SendspinClientState::EXTERNAL_SOURCE);
                    ext_since = now;
                    ESP_LOGI(TAG, "own source started: asking the server to stop its stream");
                }
            }
            was_yield = y;
            if (ext_since && (!s_active.load() || now - ext_since > 3000000)) {
                ext_since = 0;
                s_client->update_state(SendspinClientState::SYNCHRONIZED);
                ESP_LOGI(TAG, "available to the server again");
            }
            static int64_t stat_t0; static uint32_t stat_used0, stat_dry0;
            if (now - stat_t0 >= 10000000) {
                uint32_t u = s_stat_used.load(), d = s_stat_dry.load();
                if (s_active.load() && stat_t0) {
                    double expect = (now - stat_t0) / 1e6 * s_rate.load();
                    const double ppm = ((u - stat_used0) / expect - 1) * 1e6;
                    static int64_t said;                      /* written when something is wrong, and every 10 minutes */
                    if (ppm > 1000 || ppm < -1000 || d != stat_dry0 || now - said > 600000000) { said = now;
                    ESP_LOGI(TAG, "played %lu frames (%+.0f ppm), empty blocks %lu, ring %ld",
                             (unsigned long)(u - stat_used0), ppm,
                             (unsigned long)(d - stat_dry0), (long)rs_fillf(&s_ring)); }
                }
                stat_t0 = now; stat_used0 = u; stat_dry0 = d;
            }
            /* a new room name: the mDNS name follows; the server learns it when it reconnects */
            zc_full_name(name, sizeof(name));
            if (announced && strcmp(name, last_name)) {
                strlcpy(last_name, name, sizeof(last_name));
                mdns_service_instance_name_set("_sendspin", "_tcp", name);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* ---------------- C side ---------------- */
extern "C" {

esp_err_t spin_init(uint32_t out_rate)
{
    s_out_rate = out_rate;
    s_md_lock = xSemaphoreCreateMutex();
    s_cmd_q = xQueueCreate(8, sizeof(spin_cmd_t));
    s_ring.buf = (float (*)[2])heap_caps_calloc(RING_FRAMES, sizeof(float) * 2, MALLOC_CAP_SPIRAM);
    if (!s_ring.buf) return ESP_ERR_NO_MEM;
    s_ring.mask = RING_FRAMES - 1;
    s_ring.head = RS_HIST; s_ring.base = RS_HIST; s_ring.frac = 0;
    audio_add_source(render);
    /* internal stack: this task saves to flash (last server, delay), which a PSRAM stack cannot do */
    if (xTaskCreate(spin_task, "spin", 8192, NULL, 5, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

bool spin_playing(void) { return s_active.load() && !s_yield_now(); }
bool spin_connected(void) { return s_connected.load(); }

/* the box starts its own source (radio, Bluetooth): Sendspin steps aside until it ends */
void spin_own_source(int which, bool on)
{
    uint8_t bit = (uint8_t)(1u << which);
    if (on) s_own |= bit; else s_own &= (uint8_t)~bit;
}

void spin_command(int cmd, int32_t arg)
{
    spin_cmd_t c = { cmd, arg };
    if (s_cmd_q) xQueueSend(s_cmd_q, &c, 0);
}

void spin_get_ctl(spin_ctl_t *out)
{
    if (!s_md_lock) { memset(out, 0, sizeof(*out)); return; }
    xSemaphoreTake(s_md_lock, portMAX_DELAY);
    *out = s_ctl;
    xSemaphoreGive(s_md_lock);
}

void spin_now_playing(char *title, size_t tn, char *artist, size_t an, char *album, size_t aln, char *art, size_t artn)
{
    if (!s_md_lock) return;
    xSemaphoreTake(s_md_lock, portMAX_DELAY);
    strlcpy(title, s_title, tn); strlcpy(artist, s_artist, an);
    strlcpy(album, s_album, aln); strlcpy(art, s_art, artn);
    xSemaphoreGive(s_md_lock);
}

}  /* extern "C" */
