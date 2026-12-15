/*
 * Internet radio: connects to a station (following redirects and .pls/.m3u playlists), reads the
 * MP3 or AAC stream with its ICY song titles, and hands the compressed audio to the platform
 * (the box decodes it; the Wi-Fi test build just measures it). Reconnects by itself if the stream drops.
 */
#include <string.h>
#include <stdlib.h>
#include <strings.h>
#include <ctype.h>
#include "zcore.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_attr.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "cJSON.h"

static const char *TAG = "radio";

typedef struct { int preset; char url[192]; bool stop; } cmd_t;

static QueueHandle_t s_q;
static QueueHandle_t s_art_q;                    /* "Artist - Song" lines waiting for a cover lookup */
static SemaphoreHandle_t s_lock;
static zc_radio_status_t s_st;
static volatile bool s_stop_req;

/* response headers captured during a request */
static struct { char ctype[64]; char location[192]; int metaint; int br; char name[64]; } s_hdr;

void zc_radio_status(zc_radio_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_lock);
}

#define WITH_ST(code) do { xSemaphoreTake(s_lock, portMAX_DELAY); code; xSemaphoreGive(s_lock); } while (0)

static void set_error(const char *e)
{
    WITH_ST(strlcpy(s_st.error, e, sizeof(s_st.error)));
    if (e[0]) ESP_LOGW(TAG, "%s", e);
}

/* ICY titles are often Latin-1; make sure the page always gets valid UTF-8 */
static void to_utf8(const char *in, char *out, size_t n)
{
    bool valid = true;
    for (const unsigned char *p = (const unsigned char *)in; *p && valid; ) {
        int k = *p < 0x80 ? 0 : (*p & 0xE0) == 0xC0 ? 1 : (*p & 0xF0) == 0xE0 ? 2 : (*p & 0xF8) == 0xF0 ? 3 : -1;
        if (k < 0) { valid = false; break; }
        p++;
        while (k--) { if ((*p & 0xC0) != 0x80) { valid = false; break; } p++; }
    }
    if (valid) { strlcpy(out, in, n); return; }
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 2 < n; p++) {
        if (*p < 0x80) out[o++] = *p;
        else { out[o++] = 0xC0 | (*p >> 6); out[o++] = 0x80 | (*p & 0x3F); }
    }
    out[o] = 0;
}

static esp_err_t on_http(esp_http_client_event_t *e)
{
    if (e->event_id != HTTP_EVENT_ON_HEADER) return ESP_OK;
    if (!strcasecmp(e->header_key, "Content-Type")) strlcpy(s_hdr.ctype, e->header_value, sizeof(s_hdr.ctype));
    else if (!strcasecmp(e->header_key, "Location")) strlcpy(s_hdr.location, e->header_value, sizeof(s_hdr.location));
    else if (!strcasecmp(e->header_key, "icy-metaint")) s_hdr.metaint = atoi(e->header_value);
    else if (!strcasecmp(e->header_key, "icy-br")) s_hdr.br = atoi(e->header_value);
    else if (!strcasecmp(e->header_key, "icy-name")) strlcpy(s_hdr.name, e->header_value, sizeof(s_hdr.name));
    return ESP_OK;
}

static bool ends_with(const char *s, const char *suf)
{
    const char *q = strchr(s, '?');
    size_t l = q ? (size_t)(q - s) : strlen(s), k = strlen(suf);
    return l >= k && !strncasecmp(s + l - k, suf, k);
}

/* first stream URL inside a .pls or .m3u body */
static bool playlist_url(char *body, char *url, size_t n)
{
    for (char *line = strtok(body, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        while (isspace((unsigned char)*line)) line++;
        char *h = strstr(line, "http");
        if (!h || line[0] == '#') continue;
        if (!strncasecmp(line, "File", 4) || h == line) { strlcpy(url, h, n); return true; }
    }
    return false;
}

static void parse_meta(const char *m)
{
    const char *t = strstr(m, "StreamTitle='");
    if (!t) return;
    t += 13;
    const char *e = strstr(t, "';");
    if (!e) e = t + strlen(t);
    char raw[128];
    size_t k = e - t < (int)sizeof(raw) - 1 ? (size_t)(e - t) : sizeof(raw) - 1;
    memcpy(raw, t, k); raw[k] = 0;
    char title[96];
    to_utf8(raw, title, sizeof(title));
    /* most stations send "Artist - Song"; keep both parts, or the whole line as the song */
    char song[96] = "", artist[64] = "";
    const char *dash = strstr(title, " - ");
    if (dash && dash > title && dash[3]) {
        size_t al = dash - title < (int)sizeof(artist) - 1 ? (size_t)(dash - title) : sizeof(artist) - 1;
        memcpy(artist, title, al); artist[al] = 0;
        strlcpy(song, dash + 3, sizeof(song));
    } else {
        strlcpy(song, title, sizeof(song));
    }
    bool changed = false;
    WITH_ST(if (strcmp(s_st.title, title)) {
        strlcpy(s_st.title, title, sizeof(s_st.title));
        strlcpy(s_st.song, song, sizeof(s_st.song));
        strlcpy(s_st.artist, artist, sizeof(s_st.artist));
        changed = true; });
    if (changed) {
        ESP_LOGI(TAG, "now: %s", title);
        WITH_ST(s_st.album[0] = 0; s_st.art[0] = 0);
        char q[96]; strlcpy(q, title, sizeof(q));
        if (s_art_q) { xQueueReset(s_art_q); xQueueSend(s_art_q, q, 0); }   /* only the newest song matters */
        zc_notify();
    }
}

/* ---------- album covers: Apple's public catalogue search (no account or key needed) ---------- */
static void url_encode(const char *in, char *out, size_t n)
{
    static const char *hex = "0123456789ABCDEF";
    size_t k = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && k + 4 < n; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.') out[k++] = *p;
        else if (*p == ' ') out[k++] = '+';
        else { out[k++] = '%'; out[k++] = hex[*p >> 4]; out[k++] = hex[*p & 15]; }
    }
    out[k] = 0;
}

/* lower-case letters and digits only, so "Give It to Me Baby" matches "Give It To Me, Baby" */
static void squash(const char *in, char *out, size_t n)
{
    size_t k = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && k + 1 < n; p++)
        if (isalnum(*p)) out[k++] = tolower(*p);
    out[k] = 0;
}

static bool lookup_cover(const char *artist, const char *song, char *album, size_t an, char *art, size_t artn)
{
    char term[200], q[160];
    snprintf(q, sizeof(q), "%s %s", artist, song);
    url_encode(q, term, sizeof(term));
    char url[300];
    snprintf(url, sizeof(url), "https://itunes.apple.com/search?media=music&entity=song&limit=5&term=%s", term);
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 8000, .crt_bundle_attach = esp_crt_bundle_attach,
                                     .user_agent = "Zumungo-Streamer/1.0", .buffer_size = 2048 };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return false;
    bool ok = false;
    char *body = NULL;
    if (esp_http_client_open(c, 0) == ESP_OK && esp_http_client_fetch_headers(c) >= 0 && esp_http_client_get_status_code(c) == 200) {
        const int cap = 24 * 1024;
        body = malloc(cap + 1);
        int got = 0, n;
        while (body && got < cap && (n = esp_http_client_read(c, body + got, cap - got)) > 0) got += n;
        if (body) body[got] = 0;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (!body) return false;
    cJSON *j = cJSON_Parse(body);
    free(body);
    cJSON *res = j ? cJSON_GetObjectItem(j, "results") : NULL;
    char wa[48], wt[48], ra[48], rt[48];
    squash(artist, wa, sizeof(wa)); squash(song, wt, sizeof(wt));
    for (int i = 0; res && i < cJSON_GetArraySize(res) && !ok; i++) {
        cJSON *r = cJSON_GetArrayItem(res, i);
        cJSON *an_ = cJSON_GetObjectItem(r, "artistName"), *tn = cJSON_GetObjectItem(r, "trackName");
        cJSON *cn = cJSON_GetObjectItem(r, "collectionName"), *aw = cJSON_GetObjectItem(r, "artworkUrl100");
        if (!cJSON_IsString(an_) || !cJSON_IsString(tn) || !cJSON_IsString(aw)) continue;
        squash(an_->valuestring, ra, sizeof(ra)); squash(tn->valuestring, rt, sizeof(rt));
        /* accept only a confident match: same performer, and the song names start alike */
        size_t pre = strlen(wt) < 8 ? strlen(wt) : 8;
        bool artist_ok = wa[0] && (strstr(ra, wa) || strstr(wa, ra));
        bool song_ok = pre && !strncmp(rt, wt, pre);
        if (!artist_ok || !song_ok) continue;
        strlcpy(art, aw->valuestring, artn);
        char *sz = strstr(art, "100x100bb");                 /* ask for a 600 px cover instead of 100 px */
        if (sz) memcpy(sz, "600x600bb", 9);                  /* same length, replaced in place */
        strlcpy(album, cJSON_IsString(cn) ? cn->valuestring : "", an);
        ok = true;
    }
    cJSON_Delete(j);
    return ok;
}

static void art_task(void *arg)
{
    char line[96];
    for (;;) {
        if (xQueueReceive(s_art_q, line, portMAX_DELAY) != pdTRUE) continue;
        char artist[64] = "", song[96] = "";
        const char *dash = strstr(line, " - ");
        if (!dash) continue;                                 /* station ads and jingles: no cover */
        size_t al = dash - line < (int)sizeof(artist) - 1 ? (size_t)(dash - line) : sizeof(artist) - 1;
        memcpy(artist, line, al); artist[al] = 0;
        strlcpy(song, dash + 3, sizeof(song));
        char *paren = strchr(song, '(');                     /* "(Radio Edit)" and similar confuse the search */
        if (paren && paren > song) { *paren = 0; while (strlen(song) && song[strlen(song) - 1] == ' ') song[strlen(song) - 1] = 0; }
        char album[64] = "", art[200] = "";
        if (!lookup_cover(artist, song, album, sizeof(album), art, sizeof(art))) continue;
        bool still = false;
        WITH_ST(if (!strcmp(s_st.title, line)) { strlcpy(s_st.album, album, sizeof(s_st.album)); strlcpy(s_st.art, art, sizeof(s_st.art)); still = true; });
        if (still) { ESP_LOGI(TAG, "cover: %s", album); zc_notify(); }
    }
}

/* Opens the station, following redirects and playlists. Returns an open client positioned at the audio. */
static esp_http_client_handle_t open_stream(const char *start_url, zc_codec_t *codec)
{
    char url[192];
    strlcpy(url, start_url, sizeof(url));
    for (int hop = 0; hop < 6; hop++) {
        memset(&s_hdr, 0, sizeof(s_hdr));
        esp_http_client_config_t cfg = {
            .url = url, .event_handler = on_http, .timeout_ms = 8000, .buffer_size = 2048,
            .crt_bundle_attach = esp_crt_bundle_attach, .user_agent = "Zumungo-Streamer/1.0",
            .disable_auto_redirect = true, .keep_alive_enable = true,
        };
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (!c) { set_error("out of memory"); return NULL; }
        esp_http_client_set_header(c, "Icy-MetaData", "1");
        if (esp_http_client_open(c, 0) != ESP_OK) { esp_http_client_cleanup(c); set_error("station not reachable"); return NULL; }
        int64_t len = esp_http_client_fetch_headers(c);
        int status = esp_http_client_get_status_code(c);
        if (status >= 300 && status < 400 && s_hdr.location[0]) {
            /* relative locations are rare for radio; handle absolute ones */
            strlcpy(url, s_hdr.location, sizeof(url));
            esp_http_client_close(c); esp_http_client_cleanup(c);
            continue;
        }
        if (status != 200) {
            char e[48]; snprintf(e, sizeof(e), "station answered %d", status);
            esp_http_client_close(c); esp_http_client_cleanup(c); set_error(e); return NULL;
        }
        const char *ct = s_hdr.ctype;
        bool is_pls = strcasestr(ct, "scpls") || ends_with(url, ".pls");
        bool is_m3u = strcasestr(ct, "mpegurl") || ends_with(url, ".m3u") || ends_with(url, ".m3u8");
        if (is_pls || is_m3u) {
            char *body = calloc(1, 4097);
            int got = 0, n;
            while (body && got < 4096 && (n = esp_http_client_read(c, body + got, 4096 - got)) > 0) got += n;
            esp_http_client_close(c); esp_http_client_cleanup(c);
            if (!body) { set_error("out of memory"); return NULL; }
            bool hls = strstr(body, "#EXT-X-") != NULL;
            bool ok = !hls && playlist_url(body, url, sizeof(url));
            free(body);
            if (hls) { set_error("HLS stations come in a later update"); return NULL; }
            if (!ok) { set_error("playlist has no stream"); return NULL; }
            continue;
        }
        if (strcasestr(ct, "audio/mpeg") || strcasestr(ct, "audio/mp3")) *codec = ZC_CODEC_MP3;
        else if (strcasestr(ct, "aac") || strcasestr(ct, "audio/mp4")) *codec = ZC_CODEC_AAC;
        else if (ends_with(url, ".mp3")) *codec = ZC_CODEC_MP3;
        else if (ends_with(url, ".aac")) *codec = ZC_CODEC_AAC;
        else {
            char e[64]; snprintf(e, sizeof(e), "unsupported format (%.40s)", ct[0] ? ct : "unknown");
            esp_http_client_close(c); esp_http_client_cleanup(c); set_error(e); return NULL;
        }
        (void)len;
        WITH_ST(strlcpy(s_st.url, url, sizeof(s_st.url)));
        return c;
    }
    set_error("too many redirects");
    return NULL;
}

/* Plays until stopped, a new command arrives, or the stream fails. Returns true if it should reconnect. */
static bool play_once(const char *url)
{
    zc_codec_t codec = ZC_CODEC_UNKNOWN;
    esp_http_client_handle_t c = open_stream(url, &codec);
    if (!c) return true;
    int metaint = s_hdr.metaint;
    WITH_ST(s_st.codec = codec; s_st.kbps_nominal = s_hdr.br; s_st.error[0] = 0;
            if (!s_st.station[0] && s_hdr.name[0]) to_utf8(s_hdr.name, s_st.station, sizeof(s_st.station)));
    ESP_LOGI(TAG, "playing %s, %s %d kbps, title every %d bytes", url, codec == ZC_CODEC_MP3 ? "MP3" : "AAC", s_hdr.br, metaint);
    const zc_platform_t *pf = zc_platform();
    if (pf && pf->radio_start) pf->radio_start(codec, s_hdr.br);
    zc_notify();

    uint8_t *buf = malloc(4096);
    char *meta = malloc(4081);
    int until_meta = metaint;
    uint64_t bytes = 0; int64_t t0 = esp_timer_get_time();
    bool reconnect = true;
    while (buf && meta) {
        if (s_stop_req || uxQueueMessagesWaiting(s_q)) { reconnect = false; break; }
        int want = 4096;
        if (metaint && until_meta < want) want = until_meta;
        int n = want ? esp_http_client_read(c, (char *)buf, want) : 0;
        if (n < 0 || (n == 0 && want)) { set_error("stream dropped"); break; }
        if (n > 0) {
            if (pf && pf->radio_audio) pf->radio_audio(buf, n);
            bytes += n;
            until_meta -= n;
        }
        if (metaint && until_meta == 0) {                     /* metadata block: length byte x 16 */
            uint8_t lb;
            if (esp_http_client_read(c, (char *)&lb, 1) != 1) { set_error("stream dropped"); break; }
            int ml = lb * 16, got = 0;
            while (got < ml) { int k = esp_http_client_read(c, meta + got, ml - got); if (k <= 0) break; got += k; }
            if (got < ml) { set_error("stream dropped"); break; }
            meta[ml] = 0;
            if (ml) parse_meta(meta);
            until_meta = metaint;
        }
        int64_t now = esp_timer_get_time();
        if (now - t0 >= 5000000) {
            float kbps = bytes * 8.0f / ((now - t0) / 1000.0f);
            WITH_ST(s_st.kbps_measured = kbps);
            bytes = 0; t0 = now;
        }
    }
    free(buf); free(meta);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (pf && pf->radio_stop) pf->radio_stop();
    return reconnect;
}

static void radio_task(void *arg)
{
    cmd_t cmd;
    for (;;) {
        xQueueReceive(s_q, &cmd, portMAX_DELAY);
        while (true) {
            s_stop_req = false;
            if (cmd.stop) {
                WITH_ST(s_st.playing = false; s_st.preset = -1; s_st.title[0] = 0; s_st.song[0] = 0; s_st.artist[0] = 0; s_st.album[0] = 0; s_st.art[0] = 0; s_st.station[0] = 0; s_st.error[0] = 0;
                        s_st.kbps_measured = 0; s_st.codec = ZC_CODEC_UNKNOWN);
                zc_notify();
                break;
            }
            zc_settings_t *c = malloc(sizeof(*c));
            if (!c) break;
            zc_settings_get(c);
            char url[192], name[64] = "";
            if (cmd.preset >= 0) { strlcpy(url, c->radio[cmd.preset].url, sizeof(url)); strlcpy(name, c->radio[cmd.preset].name, sizeof(name)); }
            else strlcpy(url, cmd.url, sizeof(url));
            free(c);
            WITH_ST(s_st.playing = true; s_st.preset = cmd.preset; strlcpy(s_st.station, name, sizeof(s_st.station));
                    s_st.title[0] = 0; s_st.song[0] = 0; s_st.artist[0] = 0; s_st.album[0] = 0; s_st.art[0] = 0; s_st.reconnects = 0; s_st.kbps_measured = 0);
            int fails = 0;
            while (play_once(url)) {                          /* dropped: try again, slowly backing off */
                if (++fails > 10) { set_error("station not reachable, stopped"); break; }
                WITH_ST(s_st.reconnects++);
                for (int i = 0; i < fails * 2 && !s_stop_req && !uxQueueMessagesWaiting(s_q); i++) vTaskDelay(pdMS_TO_TICKS(500));
                if (s_stop_req || uxQueueMessagesWaiting(s_q)) break;
            }
            if (fails > 10) { WITH_ST(s_st.playing = false); zc_notify(); }
            if (uxQueueMessagesWaiting(s_q)) { xQueueReceive(s_q, &cmd, 0); continue; }   /* next command at once */
            if (s_stop_req) { cmd.stop = true; continue; }
            break;
        }
    }
}

static volatile int s_last_preset = -1;
int zc_radio_last_preset(void) { return s_last_preset; }

esp_err_t zc_radio_play_preset(int idx)
{
    if (idx < 0 || idx >= ZC_PRESETS) return ESP_ERR_INVALID_ARG;
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) return ESP_ERR_NO_MEM;
    zc_settings_get(c);
    bool empty = !c->radio[idx].url[0];
    free(c);
    if (empty) return ESP_ERR_NOT_FOUND;
    cmd_t m = { .preset = idx };
    s_last_preset = idx;
    xQueueSend(s_q, &m, pdMS_TO_TICKS(100));
    return ESP_OK;
}

/* the next or previous saved station, wrapping around; skips empty slots */
esp_err_t zc_radio_step(int dir)
{
    zc_settings_t *c = malloc(sizeof(*c));
    if (!c) return ESP_ERR_NO_MEM;
    zc_settings_get(c);
    int cur = s_st.preset >= 0 ? s_st.preset : s_last_preset;
    int pick = -1;
    for (int k = 1; k <= ZC_PRESETS; k++) {
        int i = ((cur < 0 ? (dir > 0 ? -1 : 0) : cur) + dir * k + ZC_PRESETS * 2) % ZC_PRESETS;
        if (c->radio[i].url[0]) { pick = i; break; }
    }
    free(c);
    if (pick < 0) return ESP_ERR_NOT_FOUND;
    return zc_radio_play_preset(pick);
}

esp_err_t zc_radio_play_url(const char *url)
{
    if (!url || strncmp(url, "http", 4)) return ESP_ERR_INVALID_ARG;
    cmd_t m = { .preset = -1 };
    strlcpy(m.url, url, sizeof(m.url));
    xQueueSend(s_q, &m, pdMS_TO_TICKS(100));
    return ESP_OK;
}

void zc_radio_stop(void)
{
    s_stop_req = true;
    cmd_t m = { .stop = true };
    xQueueSend(s_q, &m, 0);
}

void zc_radio_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_q = xQueueCreate(4, sizeof(cmd_t));
    s_st.preset = -1;
    /* stacks in PSRAM: internal RAM is kept for Wi-Fi, TLS and DMA. Neither task writes flash. */
    xTaskCreatePinnedToCoreWithCaps(radio_task, "zc_radio", 12288, NULL, 6, NULL, tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);   /* the platform decodes in this task */
    s_art_q = xQueueCreate(1, 96);
    xTaskCreatePinnedToCoreWithCaps(art_task, "zc_art", 6144, NULL, 3, NULL, tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
