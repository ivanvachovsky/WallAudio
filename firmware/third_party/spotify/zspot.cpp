/*
 * Spotify Connect for the Zumungo box, built on cspot (maintained copy from squeezelite-esp32).
 * Modelled on squeezelite-esp32's Shim.cpp (MIT), adapted to the box: login handshake on the box's
 * own web server, audio into a ring that the box's mixer drains, events to the box's host callbacks.
 * Credentials come only from the Spotify app's local handshake each time (nothing written to flash).
 */
#include <string>
#include <exception>
#include <map>
#include <atomic>
#include <mutex>
#include <memory>
#include <cstring>
#include "BellTask.h"
#include "BellUtils.h"
#include "MDNSService.h"
#include "WrappedSemaphore.h"
#include "Logger.h"
#include "CSpotContext.h"
#include "SpircHandler.h"
#include "TrackPlayer.h"
#include "LoginBlob.h"
#include "Session.h"
#include "zspot.h"
#include "zcore.h"
#include "resampler.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "cJSON.h"

static const char *TAG = "spotify";
extern "C" { char deviceId[16]; }

#define SRC_RATE    44100
#define RING_FRAMES 65536            /* about 1.5 s of audio buffered ahead */

static const zs_host_t *s_host;
static uint32_t s_out_rate = 48000;
static rs_ringf_t s_ring;
static std::atomic<bool> s_paused{false}, s_yield{false}, s_flush{false}, s_active{false};
static std::atomic<uint32_t> s_mark{0};       /* ring position where the next track starts */
static std::atomic<bool> s_mark_pending{false};
static std::mutex s_st_lock;
static zs_status_t s_st;
static std::string s_client_id, s_client_secret;

static void changed(void) { if (s_host && s_host->changed) s_host->changed(); }

/* ---------------- audio ring ---------------- */
static uint32_t ring_used(void) { return s_ring.head - (s_ring.base - RS_HIST); }

static size_t pcm_in(const uint8_t *data, size_t bytes)
{
    const int16_t *p = (const int16_t *)data;
    size_t frames = bytes / 4;
    uint32_t room = (s_ring.mask + 1) - 64 - ring_used();
    if (frames > room) frames = room;
    uint32_t h = s_ring.head;
    for (size_t i = 0; i < frames; i++) {
        float *d = s_ring.buf[(h + i) & s_ring.mask];
        d[0] = p[2 * i] * (1.0f / 32768.0f);
        d[1] = p[2 * i + 1] * (1.0f / 32768.0f);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    s_ring.head = h + (uint32_t)frames;
    return frames * 4;
}

extern "C" size_t zs_render(float *lr, size_t frames)
{
    if (s_flush.exchange(false)) { s_ring.base = s_ring.head; s_ring.frac = 0; }
    if (!s_active || s_paused || s_yield) return 0;
    if (rs_fillf(&s_ring) <= RS_HIST + 2) return 0;
    uint64_t step = (uint64_t)((double)SRC_RATE / s_out_rate * 4294967296.0);
    return rs_processf(&s_ring, step, lr, frames);
}

static uint32_t remaining_ms(void) { int32_t f = rs_fillf(&s_ring); return f > 0 ? (uint32_t)((int64_t)f * 1000 / SRC_RATE) : 0; }
static bool track_started(void) { return s_mark_pending && (int32_t)(s_ring.base - s_mark.load()) >= 0; }

/* ---------------- the player ---------------- */
namespace {
/* cspot's messages into the box log (bell's own logger prints to the serial port only) */
class ZLogger : public bell::AbstractLogger {
    static void out(esp_log_level_t lv, const std::string &file, int line, const char *fmt, va_list ap)
    {
        char b[200];
        vsnprintf(b, sizeof(b), fmt, ap);
        size_t n = strlen(b);
        while (n && (b[n - 1] == '\n' || b[n - 1] == '\r')) b[--n] = 0;
        const char *f = strrchr(file.c_str(), '/');
        ESP_LOG_LEVEL(lv, "cspot", "%s:%d %s", f ? f + 1 : file.c_str(), line, b);
    }
public:
    void debug(std::string, int, std::string, const char *, ...) override {}
    void error(std::string f, int l, std::string, const char *fmt, ...) override { va_list ap; va_start(ap, fmt); out(ESP_LOG_ERROR, f, l, fmt, ap); va_end(ap); }
    void info(std::string f, int l, std::string, const char *fmt, ...) override { va_list ap; va_start(ap, fmt); out(ESP_LOG_INFO, f, l, fmt, ap); va_end(ap); }
};
}

namespace {   /* file-private: "Player" also exists in the Sendspin glue */
class SpotPlayer : public bell::Task {
public:
    SpotPlayer(const std::string &name) : bell::Task("spotify", 32 * 1024, 0, 0), name(name) {}
    std::shared_ptr<cspot::LoginBlob> blob;
    std::unique_ptr<cspot::SpircHandler> spirc;
    bell::WrappedSemaphore clientConnected;
    std::string name;
    enum { TRACK_INIT, TRACK_NOTIFY, TRACK_STREAM, TRACK_END };
    std::atomic<int> trackStatus{TRACK_INIT};
    std::atomic<bool> linked{false}, flushed{false}, notify{true};
    int startOffset = 0, volume = 0;
    std::mutex trackMutex;
    std::string streamTrackId, playTrackId;
    cspot::TrackInfo trackInfo;

    size_t pcmWrite(uint8_t *pcm, size_t bytes, std::string_view trackId)
    {
        if (streamTrackId != trackId) {
            std::unique_lock lock(trackMutex);
            if (playTrackId != trackId && playTrackId != streamTrackId) return 0;   /* wait for the current one to start */
            streamTrackId = trackId;
            lock.unlock();
            s_mark = s_ring.head;                 /* the next track starts here in the ring */
            s_mark_pending = true;
            trackStatus = TRACK_NOTIFY;
        }
        return pcm_in(pcm, bytes);
    }

    void onEvent(std::unique_ptr<cspot::SpircHandler::Event> ev)
    {
        using E = cspot::SpircHandler::EventType;
        switch (ev->eventType) {
        case E::PLAYBACK_START: {
            std::unique_lock lock(trackMutex);
            playTrackId.clear(); streamTrackId.clear();
            lock.unlock();
            trackStatus = TRACK_INIT;
            startOffset = std::get<int>(ev->data);
            notify = !flushed; flushed = false;
            spirc->setRemoteVolume(volume);
            s_flush = true; s_paused = false; s_active = true; s_yield = false;
            { std::lock_guard g(s_st_lock); s_st.connected = true; s_st.playing = true; }
            if (s_host && s_host->playing) s_host->playing(true);      /* the newest request wins */
            ESP_LOGI(TAG, "playing from %d ms", startOffset);
            break;
        }
        case E::PLAY_PAUSE: {
            bool p = std::get<bool>(ev->data);
            s_paused = p;
            std::lock_guard g(s_st_lock);
            if (s_st.playing && p && s_st.pos_at_us) s_st.pos_ms += (uint32_t)((esp_timer_get_time() - s_st.pos_at_us) / 1000);
            s_st.playing = !p; s_st.pos_at_us = esp_timer_get_time();
            if (!p) { s_yield = false; if (s_host && s_host->playing) s_host->playing(true); }   /* resumed: take the speaker */
            break;
        }
        case E::TRACK_INFO: trackInfo = std::get<cspot::TrackInfo>(ev->data); break;
        case E::FLUSH: flushed = true; [[fallthrough]];
        case E::NEXT:
        case E::PREV: s_flush = true; s_mark_pending = false; break;
        case E::SEEK: {
            s_flush = true;
            std::lock_guard g(s_st_lock);
            s_st.pos_ms = (uint32_t)std::get<int>(ev->data); s_st.pos_at_us = esp_timer_get_time();
            break;
        }
        case E::DEPLETED: trackStatus = TRACK_END; break;
        case E::VOLUME:
            volume = std::get<int>(ev->data);
            if (s_host && s_host->set_volume) s_host->set_volume((volume * 100 + 32767) / 65535);
            break;
        case E::DISC:
            linked = false;
            s_active = false;
            { std::lock_guard g(s_st_lock); s_st = zs_status_t{}; }
            if (s_host && s_host->playing) s_host->playing(false);
            break;
        default: break;
        }
        changed();
    }

    /* an error inside cspot (it reports them as C++ exceptions) must never take the box down:
       log it, wait, start over */
    void runTask() override
    {
        for (;;) {
            try { run(); }
            catch (const std::exception &e) { ESP_LOGE(TAG, "Spotify stopped on an error: %s", e.what()); }
            catch (...) { ESP_LOGE(TAG, "Spotify stopped on an unknown error"); }
            linked = false; s_active = false;
            { std::lock_guard g(s_st_lock); s_st = zs_status_t{}; }
            if (s_host && s_host->playing) s_host->playing(false);
            BELL_SLEEP_MS(5000);
        }
    }

    bool registered = false, autoLogin = false;
    void run()
    {
        ESP_LOGI(TAG, "starting (step: login data)");
        if (!blob) blob = std::make_shared<cspot::LoginBlob>(name);
        ESP_LOGI(TAG, "Spotify Connect as \"%s\" (step: announce)", name.c_str());
        if (!registered) { registered = true; bell::MDNSService::registerService(blob->getDeviceName(), "_spotify-connect", "_tcp", "", 80,
                                           { {"VERSION", "1.0"}, {"CPath", "/spotify_info"}, {"Stack", "SP"} }); }
        ESP_LOGI(TAG, "ready: waiting for the Spotify app");
        if (autoLogin) { autoLogin = false; clientConnected.give(); }   /* saved login: sign in now */
        for (;;) {
            clientConnected.wait();                           /* the Spotify app chose this speaker */
            auto ctx = cspot::Context::createFromBlob(blob);
            ctx->config.audioFormat = AudioFormat_OGG_VORBIS_320;
            int attempts = 5;
            while (attempts) {
                try { ctx->session->connectWithRandomAp(); break; }
                catch (const std::exception &e) { ESP_LOGE(TAG, "connect failed: %s", e.what()); if (--attempts) BELL_SLEEP_MS(1000); }
            }
            if (!attempts) continue;
            ctx->config.authData = ctx->session->authenticate(blob);
            ctx->config.clientId = s_client_id;
            ctx->config.clientSecret = s_client_secret;
            if (ctx->config.authData.empty()) {
                ESP_LOGE(TAG, "Spotify login failed");
                if (blob->authType == AuthenticationType_AUTHENTICATION_STORED_SPOTIFY_CREDENTIALS && s_host && s_host->save_login) s_host->save_login("");
                continue;
            }
            ESP_LOGI(TAG, "signed in to Spotify");
            ctx->config.username = blob->username;
            blob->authData = ctx->config.authData;          /* reusable from now on */
            blob->authType = AuthenticationType_AUTHENTICATION_STORED_SPOTIFY_CREDENTIALS;
            if (s_host && s_host->save_login) s_host->save_login(ctx->getCredentialsJson().c_str());
            spirc = std::make_unique<cspot::SpircHandler>(ctx);
            linked = true;
            spirc->getTrackPlayer()->setDataCallback([this](uint8_t *d, size_t n, std::string_view id) { return pcmWrite(d, n, id); });
            spirc->setEventHandler([this](std::unique_ptr<cspot::SpircHandler::Event> e) { onEvent(std::move(e)); });
            ctx->session->startTask();
            if (s_host && s_host->set_volume) s_host->set_volume((volume * 100 + 32767) / 65535);
            { std::lock_guard g(s_st_lock); s_st.connected = true; }
            changed();
            while (linked) {
                ctx->session->handlePacket();
                if (trackStatus == TRACK_NOTIFY && track_started()) {
                    s_mark_pending = false;
                    std::unique_lock lock(trackMutex);
                    playTrackId = streamTrackId;
                    if (notify) spirc->notifyAudioReachedPlayback(playTrackId); else notify = true;
                    lock.unlock();
                    {
                        std::lock_guard g(s_st_lock);
                        strlcpy(s_st.title, trackInfo.name.c_str(), sizeof(s_st.title));
                        strlcpy(s_st.artist, trackInfo.artist.c_str(), sizeof(s_st.artist));
                        strlcpy(s_st.album, trackInfo.album.c_str(), sizeof(s_st.album));
                        strlcpy(s_st.art, trackInfo.imageUrl.c_str(), sizeof(s_st.art));
                        s_st.dur_ms = trackInfo.duration;
                        s_st.pos_ms = startOffset;
                        s_st.pos_at_us = esp_timer_get_time();
                    }
                    spirc->updatePositionMs(startOffset);
                    startOffset = 0;
                    trackStatus = TRACK_STREAM;
                    ESP_LOGI(TAG, "now: %s - %s", trackInfo.artist.c_str(), trackInfo.name.c_str());
                    changed();
                } else if (trackStatus == TRACK_END && !remaining_ms()) {
                    trackStatus = TRACK_INIT;
                    s_active = false;
                    { std::lock_guard g(s_st_lock); s_st.playing = false; }
                    spirc->notifyAudioEnded();
                    if (s_host && s_host->playing) s_host->playing(false);
                    changed();
                }
            }
            spirc->disconnect();
            spirc.reset();
            ESP_LOGI(TAG, "Spotify disconnected");
        }
    }
};
}  // namespace

static SpotPlayer *s_player;

/* ---------------- Spotify's local login handshake, on the box's web server ---------------- */
static esp_err_t h_info(httpd_req_t *r)
{
    std::string body = s_player->blob ? s_player->blob->buildZeroconfInfo() : "";
    if (body.empty()) return httpd_resp_send_500(r);
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_send(r, body.c_str(), body.size());
}

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++, o++) {
        if (*s == '+') *o = ' ';
        else if (*s == '%' && s[1] && s[2]) { char h[3] = { s[1], s[2], 0 }; *o = (char)strtol(h, NULL, 16); s += 2; }
        else *o = *s;
    }
    *o = 0;
}

static esp_err_t h_add_user(httpd_req_t *r)
{
    if (r->content_len > 0 && r->content_len < 8192) {
        char *body = (char *)calloc(1, r->content_len + 1);
        int got = 0;
        while (body && got < (int)r->content_len) {
            int n = httpd_req_recv(r, body + got, r->content_len - got);
            if (n <= 0) break;
            got += n;
        }
        std::map<std::string, std::string> q;
        if (body) {
            for (char *save = NULL, *kv = strtok_r(body, "&", &save); kv; kv = strtok_r(NULL, "&", &save)) {
                char *v = strchr(kv, '=');
                if (!v) continue;
                *v++ = 0;
                url_decode(kv); url_decode(v);
                q[kv] = v;
            }
            free(body);
        }
        if (s_player->linked) s_player->linked = false;     /* a new phone took over: drop the old session */
        s_player->blob->loadZeroconfQuery(q);
        s_player->clientConnected.give();
    }
    const char *ok = "{\"status\":101,\"statusString\":\"OK\",\"spotifyError\":0}";
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_send(r, ok, strlen(ok));
}

/* ---------------- C API ---------------- */
extern "C" esp_err_t zs_start(const zs_host_t *host, uint32_t out_rate, const char *client_id, const char *client_secret, const char *saved_login)
{
    s_host = host;
    s_out_rate = out_rate;
    s_client_id = client_id ? client_id : "";
    s_client_secret = client_secret ? client_secret : "";
    s_ring.buf = (float (*)[2])heap_caps_calloc(RING_FRAMES, sizeof(float) * 2, MALLOC_CAP_SPIRAM);
    if (!s_ring.buf) return ESP_ERR_NO_MEM;
    s_ring.mask = RING_FRAMES - 1;
    s_ring.head = s_ring.base = RS_HIST;
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(deviceId, sizeof(deviceId), "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    ESP_LOGI(TAG, "starting (step: logger)");
    bell::bellGlobalLogger = new ZLogger();
    std::set_terminate([] {
        try { if (auto e = std::current_exception()) std::rethrow_exception(e); }
        catch (const std::exception &e) { ESP_LOGE(TAG, "unhandled error: %s", e.what()); }
        catch (...) { ESP_LOGE(TAG, "unhandled error"); }
        abort();
    });
    char name[64] = "Zumungo";
    if (host && host->name) host->name(name, sizeof(name));
    ESP_LOGI(TAG, "starting (step: player task)");
    s_player = new SpotPlayer(name);
    s_player->blob = std::make_shared<cspot::LoginBlob>(name);
    if (saved_login && saved_login[0]) {
        try { s_player->blob->loadJson(saved_login); s_player->autoLogin = true; ESP_LOGI(TAG, "signing in with the saved login"); }
        catch (...) { ESP_LOGW(TAG, "saved login unreadable"); }
    }
    zc_web_add("/spotify_info", HTTP_GET, h_info);
    zc_web_add("/spotify_info", HTTP_POST, h_add_user);
    return s_player->startTask() ? ESP_OK : ESP_FAIL;
}

extern "C" void zs_login_token(const char *user, const char *access_token)
{
    if (!s_player || !s_player->blob || !access_token || !access_token[0]) return;
    if (s_player->linked) s_player->linked = false;       /* drop the old session first */
    s_player->blob->username = user ? user : "";
    s_player->blob->authData.assign(access_token, access_token + strlen(access_token));
    s_player->blob->authType = AuthenticationType_AUTHENTICATION_SPOTIFY_TOKEN;
    ESP_LOGI(TAG, "signing in from the box page");
    s_player->clientConnected.give();
}

extern "C" void zs_set_app(const char *client_id, const char *client_secret)
{
    s_client_id = client_id ? client_id : "";
    s_client_secret = client_secret ? client_secret : "";
}

extern "C" void zs_logout(void)
{
    if (!s_player) return;
    s_player->linked = false;
    if (s_player->blob) s_player->blob->authData.clear();
    if (s_host && s_host->save_login) s_host->save_login("");
}

extern "C" bool zs_signed_in(void) { return s_player && s_player->linked; }

extern "C" void zs_get(zs_status_t *out)
{
    std::lock_guard g(s_st_lock);
    *out = s_st;
}

extern "C" void zs_yield(bool y)
{
    if (y && !s_yield && s_active && !s_paused && s_player && s_player->spirc) {
        ESP_LOGI(TAG, "another source took the speaker: pausing Spotify");
        s_player->spirc->setPause(true);
    }
    s_yield = y;
}

extern "C" void zs_command(int cmd)
{
    if (!s_player || !s_player->spirc) return;
    switch (cmd) {
    case 0: s_player->spirc->setPause(!s_paused); break;
    case 1: s_yield = false; s_player->spirc->setPause(false); break;
    case 2: s_player->spirc->setPause(true); break;
    case 3: s_player->spirc->nextSong(); break;
    case 4: s_player->spirc->previousSong(); break;
    }
}

extern "C" void zs_set_volume(int pct)
{
    if (!s_player || !s_player->spirc) return;
    int v = pct * 65535 / 100;
    if (abs(v - s_player->volume) < 400) return;      /* our own echo */
    s_player->volume = v;
    s_player->spirc->setRemoteVolume(v);
}
