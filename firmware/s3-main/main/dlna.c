/*
 * UPnP / DLNA
 *
 *  1. The box as a network speaker (a UPnP "MediaRenderer"): apps such as BubbleUPnP, foobar2000,
 *     Windows "Cast to device", Plex, Jellyfin or Music Assistant's DLNA player find it on the
 *     network (SSDP) and send it a song address (SOAP). The box fetches the song over HTTP, decodes
 *     it (MP3, AAC, M4A, FLAC, WAV, L16, Ogg) and plays it. A second address sent ahead of time
 *     (SetNextAVTransportURI) is fetched before the first ends, so there is no gap between songs.
 *     Apps that subscribe get told of changes (GENA events: play state, song, volume).
 *
 *  2. A music-library browser for the box's own page: the box finds the media servers at home
 *     (a NAS, Plex, Jellyfin, Windows Media Player sharing...), browses their folders for the page
 *     and plays what is picked from a queue kept here, with no app involved.
 *
 *  Tasks (stacks in PSRAM: none of them writes flash):
 *    dlna      commands, the play queue, track changes          dlna_rx   fetches and decodes the audio
 *    dlna_evt  sends events to subscribed apps                  ssdp      answers searches, announces the box
 *  The UPnP pages, actions and subscriptions are served by the box's web server on port 80 (/upnp/...).
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include "zamp.h"
#include "zcore.h"
#include "resampler.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_tls.h"
#include "esp_crt_bundle.h"
#include "esp_audio_simple_dec.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/inet.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include "esp_attr.h"

static const char *TAG = "dlna";

#define RING_FRAMES  (1u << 16)          /* 65536 frames: 1.4 s at 48 kHz, 512 kB of PSRAM, taken on first use */
#define MAX_SUBS     8
#define MAX_SERVERS  12
#define MAX_QUEUE    1000
#define SSDP_ADDR    "239.255.255.250"
#define SSDP_PORT    1900

/* ======================================================================================
 * small helpers: PSRAM string builder, XML, URLs, times
 * ====================================================================================== */
static void *ps_malloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
static void *ps_calloc(size_t a, size_t n) { return heap_caps_calloc(a, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
static char *ps_strdup(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *d = ps_malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}
static char *ps_strndup(const char *s, size_t n)
{
    char *d = ps_malloc(n + 1);
    if (d) { memcpy(d, s, n); d[n] = 0; }
    return d;
}

typedef struct { char *b; size_t n, cap; bool oom; } sb_t;
static bool sb_init(sb_t *s, size_t cap)
{
    s->b = ps_malloc(cap); s->n = 0; s->cap = s->b ? cap : 0; s->oom = !s->b;
    if (s->b) s->b[0] = 0;
    return s->b != NULL;
}
static void sb_add(sb_t *s, const char *d, size_t n)
{
    if (s->oom) return;
    if (s->n + n + 1 > s->cap) {
        size_t c = s->cap ? s->cap : 256;
        while (c < s->n + n + 1) c *= 2;
        char *nb = heap_caps_realloc(s->b, c, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!nb) { s->oom = true; return; }
        s->b = nb; s->cap = c;
    }
    memcpy(s->b + s->n, d, n); s->n += n; s->b[s->n] = 0;
}
static void sb_str(sb_t *s, const char *d) { if (d) sb_add(s, d, strlen(d)); }
static void sb_fmt(sb_t *s, const char *fmt, ...)
{
    char tmp[256];
    va_list ap; va_start(ap, fmt);
    int k = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (k < 0) return;
    if (k < (int)sizeof(tmp)) { sb_add(s, tmp, k); return; }
    char *big = ps_malloc(k + 1);
    if (!big) { s->oom = true; return; }
    va_start(ap, fmt); vsnprintf(big, k + 1, fmt, ap); va_end(ap);
    sb_add(s, big, k); free(big);
}
static void sb_esc(sb_t *s, const char *d)          /* XML text */
{
    if (!d) return;
    for (; *d; d++) {
        switch (*d) {
        case '<': sb_add(s, "&lt;", 4); break;
        case '>': sb_add(s, "&gt;", 4); break;
        case '&': sb_add(s, "&amp;", 5); break;
        case '"': sb_add(s, "&quot;", 6); break;
        case '\'': sb_add(s, "&apos;", 6); break;
        default: sb_add(s, d, 1);
        }
    }
}
static void sb_json(sb_t *s, const char *d)          /* a JSON string, quotes included */
{
    sb_add(s, "\"", 1);
    for (; d && *d; d++) {
        unsigned char c = (unsigned char)*d;
        if (c == '"' || c == '\\') { sb_add(s, "\\", 1); sb_add(s, d, 1); }
        else if (c < 0x20) { char u[8]; snprintf(u, sizeof(u), "\\u%04x", c); sb_add(s, u, 6); }
        else sb_add(s, d, 1);
    }
    sb_add(s, "\"", 1);
}
static void sb_free(sb_t *s) { free(s->b); s->b = NULL; s->n = s->cap = 0; }

/* XML entities, in place */
static void xml_unescape(char *s)
{
    char *o = s;
    while (*s) {
        if (*s == '&') {
            char *semi = strchr(s, ';');
            if (semi && semi - s <= 10) {
                size_t n = semi - s + 1;
                if (!strncmp(s, "&lt;", n)) *o++ = '<';
                else if (!strncmp(s, "&gt;", n)) *o++ = '>';
                else if (!strncmp(s, "&amp;", n)) *o++ = '&';
                else if (!strncmp(s, "&quot;", n)) *o++ = '"';
                else if (!strncmp(s, "&apos;", n)) *o++ = '\'';
                else if (s[1] == '#') {
                    unsigned long cp = s[2] == 'x' || s[2] == 'X' ? strtoul(s + 3, NULL, 16) : strtoul(s + 2, NULL, 10);
                    if (cp < 0x80) *o++ = (char)cp;
                    else if (cp < 0x800) { *o++ = 0xC0 | (cp >> 6); *o++ = 0x80 | (cp & 0x3F); }
                    else if (cp < 0x10000) { *o++ = 0xE0 | (cp >> 12); *o++ = 0x80 | ((cp >> 6) & 0x3F); *o++ = 0x80 | (cp & 0x3F); }
                    else { *o++ = 0xF0 | (cp >> 18); *o++ = 0x80 | ((cp >> 12) & 0x3F); *o++ = 0x80 | ((cp >> 6) & 0x3F); *o++ = 0x80 | (cp & 0x3F); }
                } else { memmove(o, s, n); o += n; }
                s = semi + 1;
                continue;
            }
        }
        *o++ = *s++;
    }
    *o = 0;
}

/* finds <tag ...>content</tag> (or <tag .../>) inside [s, end). Namespace prefixes must match as written,
   except that a tag given without a prefix also matches "<x:tag" (SOAP bodies vary). */
static bool xml_find(const char *s, const char *end, const char *tag, const char **attr, const char **cs, const char **ce, const char **after)
{
    size_t tl = strlen(tag);
    bool any_prefix = !strchr(tag, ':');
    for (const char *p = s; p && p < end; ) {
        p = memchr(p, '<', end - p);
        if (!p) return false;
        const char *n = p + 1;
        if (*n == '/' || *n == '?' || *n == '!') { p = n; continue; }
        const char *name = n;
        if (any_prefix) {
            const char *q = n;
            while (q < end && *q != '>' && *q != ' ' && *q != '/' && *q != ':' && *q != '\t' && *q != '\r' && *q != '\n') q++;
            if (q < end && *q == ':') name = q + 1;
        }
        if ((size_t)(end - name) > tl && !strncmp(name, tag, tl) &&
            (name[tl] == '>' || name[tl] == ' ' || name[tl] == '/' || name[tl] == '\t' || name[tl] == '\r' || name[tl] == '\n')) {
            const char *gt = memchr(name, '>', end - name);
            if (!gt) return false;
            if (attr) *attr = name + tl;
            if (gt[-1] == '/') {                                 /* <tag/> */
                if (cs) *cs = gt;
                if (ce) *ce = gt;
                if (after) *after = gt + 1;
                return true;
            }
            /* the closing tag, written with the same prefix as the opening one */
            char close[64];
            int cl = snprintf(close, sizeof(close), "</%.*s>", (int)(name + tl - n), n);
            const char *c = gt + 1;
            const char *e = NULL;
            while (c < end) {
                const char *f = memchr(c, '<', end - c);
                if (!f) break;
                if ((size_t)(end - f) >= (size_t)cl && !strncmp(f, close, cl)) { e = f; break; }
                c = f + 1;
            }
            if (!e) return false;
            if (cs) *cs = gt + 1;
            if (ce) *ce = e;
            if (after) *after = e + cl;
            return true;
        }
        p = n;
    }
    return false;
}

/* the unescaped text of <tag> into out; false if missing */
static bool xml_text(const char *s, const char *end, const char *tag, char *out, size_t n)
{
    const char *cs, *ce;
    if (!xml_find(s, end, tag, NULL, &cs, &ce, NULL)) { if (n) out[0] = 0; return false; }
    size_t k = ce - cs < (ptrdiff_t)n - 1 ? (size_t)(ce - cs) : n - 1;
    memcpy(out, cs, k); out[k] = 0;
    xml_unescape(out);
    return true;
}
/* the same, as a new PSRAM string (for long values such as metadata) */
static char *xml_text_dup(const char *s, const char *end, const char *tag)
{
    const char *cs, *ce;
    if (!xml_find(s, end, tag, NULL, &cs, &ce, NULL)) return NULL;
    char *d = ps_strndup(cs, ce - cs);
    if (d) xml_unescape(d);
    return d;
}
/* an attribute from the text between the tag name and '>' */
static bool xml_attr(const char *attr, const char *name, char *out, size_t n)
{
    if (n) out[0] = 0;
    if (!attr) return false;
    const char *gt = strchr(attr, '>');
    size_t nl = strlen(name);
    for (const char *p = attr; p && (!gt || p < gt); p++) {
        if ((p == attr || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n' || p[-1] == '\r') && !strncmp(p, name, nl) && p[nl] == '=') {
            char q = p[nl + 1];
            if (q != '"' && q != '\'') return false;
            const char *v = p + nl + 2, *e = strchr(v, q);
            if (!e) return false;
            size_t k = (size_t)(e - v) < n - 1 ? (size_t)(e - v) : n - 1;
            memcpy(out, v, k); out[k] = 0;
            xml_unescape(out);
            return true;
        }
    }
    return false;
}

/* "H:MM:SS(.fff)" <-> milliseconds */
static uint32_t hms_to_ms(const char *t)
{
    if (!t || !*t) return 0;
    unsigned h = 0, m = 0; double s = 0;
    if (sscanf(t, "%u:%u:%lf", &h, &m, &s) == 3) return (uint32_t)(h * 3600000u + m * 60000u + s * 1000.0);
    if (sscanf(t, "%u:%lf", &m, &s) == 2) return (uint32_t)(m * 60000u + s * 1000.0);
    return (uint32_t)(atof(t) * 1000.0);
}
static void ms_to_hms(uint32_t ms, char *out, size_t n)
{
    uint32_t s = ms / 1000;
    snprintf(out, n, "%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
}

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) { char h[3] = { s[1], s[2], 0 }; *o++ = (char)strtol(h, NULL, 16); s += 2; }
        else *o++ = *s;
    }
    *o = 0;
}

static bool parse_url_tls(const char *url, char *host, size_t hn, uint16_t *port, const char **path, bool *tls)
{
    bool s = !strncasecmp(url, "https://", 8);
    if (!s && strncasecmp(url, "http://", 7)) return false;
    if (tls) *tls = s; else if (s) return false;                    /* events and libraries: plain HTTP only */
    const char *h = url + (s ? 8 : 7);
    const char *slash = strchr(h, '/');
    size_t len = slash ? (size_t)(slash - h) : strlen(h);
    const char *at = memchr(h, '@', len);                           /* user:pass@ is not used here */
    if (at) { len -= at + 1 - h; h = at + 1; }
    const char *colon = memchr(h, ':', len);
    size_t hl = colon ? (size_t)(colon - h) : len;
    if (!hl || hl >= hn) return false;
    memcpy(host, h, hl); host[hl] = 0;
    *port = colon ? (uint16_t)atoi(colon + 1) : (s ? 443 : 80);
    *path = slash ? slash : "/";
    return true;
}
static bool parse_url(const char *url, char *host, size_t hn, uint16_t *port, const char **path)
{
    return parse_url_tls(url, host, hn, port, path, NULL);
}

static void my_ip(char *out, size_t n) { zc_wifi_ip(out, n); }

/* ======================================================================================
 * HTTP client (plain sockets; follows the caller's lead on redirects)
 * ====================================================================================== */
typedef struct {
    int fd;
    esp_tls_t *tls;              /* https (songs from streaming services, sent by apps) */
    int status;
    bool chunked, chunk_eof;
    int64_t length;              /* body length, -1 unknown */
    int64_t total;               /* whole resource size (Content-Range), -1 unknown */
    size_t chunk_left;
    char ctype[96];
    char location[600];
    uint8_t pre[4096]; size_t pre_n, pre_off;      /* body bytes that came with the headers */
} hc_t;

static bool send_all(int fd, const void *d, size_t n);
static void hc_close(hc_t *c);
static int hc_recv(hc_t *c, void *b, size_t n)
{
    if (!c->tls) return recv(c->fd, b, n, 0);
    for (;;) {
        int k = esp_tls_conn_read(c->tls, b, n);
        if (k == ESP_TLS_ERR_SSL_WANT_READ || k == ESP_TLS_ERR_SSL_WANT_WRITE) continue;
        return k < 0 ? -1 : k;
    }
}
static bool hc_send(hc_t *c, const void *d, size_t n)
{
    if (!c->tls) return send_all(c->fd, d, n);
    const uint8_t *p = d;
    while (n) {
        int k = esp_tls_conn_write(c->tls, p, n);
        if (k == ESP_TLS_ERR_SSL_WANT_READ || k == ESP_TLS_ERR_SSL_WANT_WRITE) continue;
        if (k <= 0) return false;
        p += k; n -= k;
    }
    return true;
}
static int hc_raw(hc_t *c, uint8_t *b, size_t n)
{
    if (c->pre_off < c->pre_n) {
        size_t k = c->pre_n - c->pre_off < n ? c->pre_n - c->pre_off : n;
        memcpy(b, c->pre + c->pre_off, k); c->pre_off += k;
        return (int)k;
    }
    return hc_recv(c, b, n);
}

static int connect_to(const char *host, uint16_t port, int timeout_ms)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res = NULL;
    char ps[8]; snprintf(ps, sizeof(ps), "%u", port);
    if (getaddrinfo(host, ps, &hints, &res) || !res) { ESP_LOGW(TAG, "%s: name not found", host); return -1; }
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) { freeaddrinfo(res); return -1; }
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int r = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (r < 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (r < 0) {
        fd_set w; FD_ZERO(&w); FD_SET(fd, &w);
        struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
        if (select(fd + 1, NULL, &w, NULL, &tv) <= 0) { close(fd); return -1; }
        int err = 0; socklen_t el = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
        if (err) { close(fd); return -1; }
    }
    fcntl(fd, F_SETFL, fl);
    struct timeval tv = { .tv_sec = timeout_ms / 1000 + 1 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

static bool send_all(int fd, const void *d, size_t n)
{
    const uint8_t *p = d;
    while (n) { int k = send(fd, p, n, 0); if (k <= 0) return false; p += k; n -= k; }
    return true;
}

/* sends the request and reads the reply's headers. extra: more header lines, each ending in \r\n */
static bool hc_open(hc_t *c, const char *method, const char *url, const char *extra, const void *body, size_t blen, int timeout_ms)
{
    memset(c, 0, sizeof(*c));
    c->fd = -1; c->length = -1; c->total = -1;
    char host[96]; uint16_t port; const char *path; bool tls = false;
    if (!parse_url_tls(url, host, sizeof(host), &port, &path, &tls)) { ESP_LOGW(TAG, "not a web address"); return false; }
    if (tls) {
        esp_tls_cfg_t tc = { .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = timeout_ms };
        c->tls = esp_tls_init();
        if (!c->tls || esp_tls_conn_new_sync(host, strlen(host), port, &tc, c->tls) != 1) {
            int me = 0, fl = 0; esp_tls_error_handle_t eh = NULL;
            esp_err_t te = c->tls && esp_tls_get_error_handle(c->tls, &eh) == ESP_OK ? esp_tls_get_and_clear_last_error(eh, &me, &fl) : ESP_FAIL;
            ESP_LOGW(TAG, "%s:%u: no secure connection (%s, tls -0x%x, cert 0x%x, internal free %u)", host, port, esp_err_to_name(te), -me, fl,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
            if (c->tls) esp_tls_conn_destroy(c->tls);
            c->tls = NULL;
            return false;
        }
        esp_tls_get_conn_sockfd(c->tls, &c->fd);
        struct timeval tv = { .tv_sec = timeout_ms / 1000 + 1 };
        setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    } else {
        c->fd = connect_to(host, port, timeout_ms);
        if (c->fd < 0) { ESP_LOGW(TAG, "%s:%u: no connection", host, port); return false; }
    }
    sb_t q;
    if (!sb_init(&q, 512)) { close(c->fd); c->fd = -1; return false; }
    sb_fmt(&q, "%s ", method); sb_str(&q, path);
    sb_fmt(&q, " HTTP/1.1\r\nHost: %s", host);
    if (port != (tls ? 443 : 80)) sb_fmt(&q, ":%u", port);
    sb_fmt(&q, "\r\nUser-Agent: Zumungo/%s UPnP/1.0 DLNADOC/1.50\r\nAccept: */*\r\nConnection: close\r\n", esp_app_get_description()->version);
    if (extra) sb_str(&q, extra);
    if (body) sb_fmt(&q, "Content-Length: %u\r\n", (unsigned)blen);
    sb_str(&q, "\r\n");
    bool ok = !q.oom && hc_send(c, q.b, q.n) && (!body || hc_send(c, body, blen));
    sb_free(&q);
    if (!ok) { hc_close(c); return false; }
    /* headers */
    char *h = ps_malloc(4096);
    if (!h) { hc_close(c); return false; }
    size_t hn = 0; char *eoh = NULL;
    while (hn < 4095) {
        int k = hc_recv(c, h + hn, 4095 - hn);
        if (k <= 0) break;
        hn += k; h[hn] = 0;
        if ((eoh = strstr(h, "\r\n\r\n"))) break;
    }
    if (!eoh) { ESP_LOGW(TAG, "%s:%u: no reply (%u bytes)", host, port, (unsigned)hn); free(h); hc_close(c); return false; }
    size_t body_at = eoh + 4 - h;
    c->pre_n = hn - body_at < sizeof(c->pre) ? hn - body_at : sizeof(c->pre);
    memcpy(c->pre, h + body_at, c->pre_n);
    *eoh = 0;
    c->status = 0;
    sscanf(h, "HTTP/%*s %d", &c->status);
    for (char *line = strstr(h, "\r\n"); line; line = strstr(line + 2, "\r\n")) {
        char *v = line + 2, *colon = strchr(v, ':');
        char *nl = strstr(v, "\r\n");
        if (!colon || (nl && colon > nl)) continue;
        size_t kl = colon - v;
        char *val = colon + 1; while (*val == ' ' || *val == '\t') val++;
        size_t vl = nl ? (size_t)(nl - val) : strlen(val);
        if (kl == 14 && !strncasecmp(v, "Content-Length", 14)) c->length = strtoll(val, NULL, 10);
        else if (kl == 17 && !strncasecmp(v, "Transfer-Encoding", 17)) c->chunked = vl >= 7 && strcasestr(val, "chunked") && (size_t)(strcasestr(val, "chunked") - val) < vl;
        else if (kl == 12 && !strncasecmp(v, "Content-Type", 12)) { size_t k = vl < sizeof(c->ctype) - 1 ? vl : sizeof(c->ctype) - 1; memcpy(c->ctype, val, k); c->ctype[k] = 0; }
        else if (kl == 8 && !strncasecmp(v, "Location", 8)) { size_t k = vl < sizeof(c->location) - 1 ? vl : sizeof(c->location) - 1; memcpy(c->location, val, k); c->location[k] = 0; }
        else if (kl == 13 && !strncasecmp(v, "Content-Range", 13)) { char *sl = memchr(val, '/', vl); if (sl && sl[1] != '*') c->total = strtoll(sl + 1, NULL, 10); }
    }
    free(h);
    if (c->total < 0 && c->status == 200) c->total = c->length;
    return true;
}

static int hc_read(hc_t *c, uint8_t *b, size_t n)
{
    if (!c->chunked) return hc_raw(c, b, n);
    if (c->chunk_eof) return 0;
    if (!c->chunk_left) {
        char line[24]; size_t ln = 0; uint8_t ch;
        for (;;) {                                               /* "<hex>[;ext]\r\n", maybe after the previous chunk's \r\n */
            int k = hc_raw(c, &ch, 1);
            if (k <= 0) return k;
            if (ch == '\n') { if (ln) break; continue; }
            if (ch != '\r' && ln < sizeof(line) - 1) line[ln++] = (char)ch;
        }
        line[ln] = 0;
        c->chunk_left = strtoul(line, NULL, 16);
        if (!c->chunk_left) { c->chunk_eof = true; return 0; }
    }
    int k = hc_raw(c, b, n < c->chunk_left ? n : c->chunk_left);
    if (k > 0) c->chunk_left -= k;
    return k;
}

static void hc_close(hc_t *c)
{
    if (c->tls) { esp_tls_conn_destroy(c->tls); c->tls = NULL; }      /* closes its socket too */
    else if (c->fd >= 0) close(c->fd);
    c->fd = -1;
}

/* the whole body into a new PSRAM string (at most cap bytes) */
static char *hc_read_all(hc_t *c, size_t cap)
{
    sb_t s;
    if (!sb_init(&s, 8192)) return NULL;
    uint8_t *b = ps_malloc(4096);
    if (!b) { sb_free(&s); return NULL; }
    for (;;) {
        int k = hc_read(c, b, 4096);
        if (k <= 0) break;
        sb_add(&s, (char *)b, k);
        if (s.oom || s.n > cap) break;
    }
    free(b);
    if (s.oom) { sb_free(&s); return NULL; }
    return s.b;
}

/* ======================================================================================
 * tracks and their metadata (DIDL-Lite)
 * ====================================================================================== */
typedef struct {
    char *url;
    char *meta;                  /* DIDL-Lite (unescaped), may be NULL */
    char title[96], artist[64], album[64], art[200];
    uint32_t dur_ms;
} track_t;

static void track_clear(track_t *t) { free(t->url); free(t->meta); memset(t, 0, sizeof(*t)); }

static void didl_fields(track_t *t)
{
    t->title[0] = t->artist[0] = t->album[0] = t->art[0] = 0;
    if (!t->meta) return;
    const char *s = t->meta, *e = s + strlen(s);
    xml_text(s, e, "dc:title", t->title, sizeof(t->title));
    if (!xml_text(s, e, "upnp:artist", t->artist, sizeof(t->artist))) xml_text(s, e, "dc:creator", t->artist, sizeof(t->artist));
    xml_text(s, e, "upnp:album", t->album, sizeof(t->album));
    xml_text(s, e, "upnp:albumArtURI", t->art, sizeof(t->art));
    const char *attr;
    if (!t->dur_ms && xml_find(s, e, "res", &attr, NULL, NULL, NULL)) {
        char d[24];
        if (xml_attr(attr, "duration", d, sizeof(d))) t->dur_ms = hms_to_ms(d);
    }
}

static void didl_build(sb_t *s, const track_t *t)
{
    sb_str(s, "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
              "xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\"><item id=\"0\" parentID=\"-1\" restricted=\"1\"><dc:title>");
    sb_esc(s, t->title[0] ? t->title : "Unknown");
    sb_str(s, "</dc:title>");
    if (t->artist[0]) { sb_str(s, "<upnp:artist>"); sb_esc(s, t->artist); sb_str(s, "</upnp:artist><dc:creator>"); sb_esc(s, t->artist); sb_str(s, "</dc:creator>"); }
    if (t->album[0]) { sb_str(s, "<upnp:album>"); sb_esc(s, t->album); sb_str(s, "</upnp:album>"); }
    if (t->art[0]) { sb_str(s, "<upnp:albumArtURI>"); sb_esc(s, t->art); sb_str(s, "</upnp:albumArtURI>"); }
    sb_str(s, "<upnp:class>object.item.audioItem.musicTrack</upnp:class><res protocolInfo=\"http-get:*:audio/*:*\"");
    if (t->dur_ms) { char d[24]; ms_to_hms(t->dur_ms, d, sizeof(d)); sb_fmt(s, " duration=\"%s.000\"", d); }
    sb_str(s, ">"); sb_esc(s, t->url); sb_str(s, "</res></item></DIDL-Lite>");
}

/* ======================================================================================
 * the player: ring buffer, audio side
 * ====================================================================================== */
typedef enum { PS_STOPPED, PS_BUFFERING, PS_RUNNING, PS_PAUSED } pstate_t;
typedef enum { F_NONE, F_MP3, F_AAC, F_M4A, F_FLAC, F_WAV, F_OGG, F_L16 } fmt_t;

static rs_ringf_t s_ring;
static volatile bool s_rx_active_flag;          /* a stream is being read (or about to be) */
static volatile bool s_rx_busy;                 /* the reader is inside a song */
static uint32_t s_out_rate = 48000;
static volatile pstate_t s_ps = PS_STOPPED;

static struct {
    volatile uint32_t cur_rate;          /* the playing track's sample rate (0 = not known yet) */
    volatile uint32_t next_start, next_rate;
    volatile bool next_pending;          /* the next track's samples are in the ring */
    volatile uint64_t played;            /* frames of the current track played */
    volatile uint32_t base_ms;           /* where the current track was started from (seek) */
    volatile bool ev_boundary, ev_end, ev_started;
    volatile uint32_t underruns;
} s_o;

static size_t render(float *lr, size_t frames)
{
    pstate_t st = s_ps;
    if (st == PS_STOPPED || st == PS_PAUSED || !s_ring.buf) return 0;
    uint32_t fill = (uint32_t)rs_fillf(&s_ring);
    if (st == PS_BUFFERING) {
        uint32_t rate = s_o.cur_rate;
        if (!rate) return 0;                                    /* the first samples are not decoded yet */
        if (fill < RS_HIST + rate / 2 && s_rx_active_flag) return 0;    /* half a second first */
        if (fill <= RS_HIST + 1) return 0;
        s_ps = st = PS_RUNNING;
        s_o.ev_started = true;
    }
    uint32_t rate = s_o.cur_rate ? s_o.cur_rate : 44100;
    if (s_o.next_pending && (int32_t)(s_o.next_start - s_ring.base) <= 0) {
        s_o.cur_rate = rate = s_o.next_rate; s_o.next_pending = false;
        s_o.played = 0; s_o.base_ms = 0; s_o.ev_boundary = true;
    }
    uint64_t step = (uint64_t)((double)rate / s_out_rate * 4294967296.0);
    uint32_t before = s_ring.base;
    size_t got = rs_processf(&s_ring, step, lr, frames);
    s_o.played += (uint32_t)(s_ring.base - before);
    if (got < frames) {
        if (!s_rx_active_flag && !s_o.next_pending) { s_ps = PS_STOPPED; s_o.ev_end = true; }
        else { s_ps = PS_BUFFERING; s_o.underruns++; }          /* network too slow: fill up again */
    }
    return got;
}

/* ======================================================================================
 * fetching and decoding (dlna_rx task)
 * ====================================================================================== */
static struct {
    volatile uint32_t gen;               /* bumps on every new request: the reader drops older work */
    char *url;                           /* what to fetch (owned by the reader once started) */
    uint32_t start_ms;
    bool queued;                         /* goes behind the playing track (gapless) */
    volatile bool ev_done, ev_failed;    /* for the control task */
    volatile int fd;
    /* learned from the playing track: lets a later seek fetch from a byte offset */
    char seen_url[200];
    fmt_t seen_fmt;
    int64_t seen_total;
    uint32_t seen_bitrate;
    /* FLAC: its STREAMINFO header, to start decoding from the middle of the file */
    uint8_t flac_hdr[42]; bool flac_ok; uint32_t flac_rate, flac_bs; uint64_t flac_samples;
    /* WAV: its header up to the samples */
    uint8_t wav_hdr[256]; uint16_t wav_hdr_n, wav_fb; uint32_t wav_rate, wav_data_off;
    volatile uint32_t found_dur_ms; volatile bool found_queued;      /* a length learned from the file itself */
} s_rx;

static TaskHandle_t s_rx_task, s_ctl_task;
static esp_audio_simple_dec_handle_t s_dec;
static uint8_t *s_dec_out; static uint32_t s_dec_cap;
static struct { uint32_t rate; uint8_t bytes, ch; bool big; volatile uint32_t skip; } s_pcm;

static void rx_abort(void)
{
    s_rx.gen++;
    int fd = s_rx.fd;
    if (fd >= 0) shutdown(fd, SHUT_RDWR);
}

static void track_begins(const char *what)
{
    pstate_t p = s_ps;
    bool has_audio = rs_fillf(&s_ring) > RS_HIST && (p == PS_RUNNING || p == PS_PAUSED || p == PS_BUFFERING) && s_o.cur_rate;
    if (s_rx.queued && has_audio) {
        s_o.next_start = s_ring.head; s_o.next_rate = s_pcm.rate; s_o.next_pending = true;
    } else {
        s_o.cur_rate = s_pcm.rate; s_o.next_pending = false;
        if (s_rx.queued) { s_o.played = 0; s_o.base_ms = 0; s_o.ev_boundary = true; }   /* the last one already ran out */
    }
    ESP_LOGI(TAG, "stream: %s %lu Hz, %u bit, %u ch%s", what, (unsigned long)s_pcm.rate, s_pcm.bytes * 8, s_pcm.ch, s_rx.queued ? " (next)" : "");
}

static bool ring_push(const uint8_t *d, size_t n, uint32_t gen)
{
    if (s_rx.gen != gen) return false;
    const size_t fb = (size_t)s_pcm.bytes * s_pcm.ch;
    size_t frames = n / fb, f = 0;
    if (s_pcm.skip) {                                           /* seeking by decoding from the start */
        size_t k = s_pcm.skip < frames ? s_pcm.skip : frames;
        s_pcm.skip -= k; f = k;
    }
    const float scale = 1.0f / 2147483648.0f;
    while (f < frames) {
        uint32_t used = s_ring.head - (s_ring.base - RS_HIST);
        int32_t space = (int32_t)(s_ring.mask + 1) - 64 - (int32_t)used;
        if (space <= 0) {                                       /* full: wait (TCP holds the sender back) */
            if (s_rx.gen != gen) return false;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (s_rx.gen != gen) return false;
        size_t k = frames - f < (size_t)space ? frames - f : (size_t)space;
        uint32_t h = s_ring.head;
        for (size_t i = 0; i < k; i++, f++) {
            const uint8_t *p = d + f * fb;
            float v[2] = { 0, 0 };
            for (int c = 0; c < s_pcm.ch && c < 2; c++, p += s_pcm.bytes) {
                int32_t s;
                switch (s_pcm.bytes) {
                case 2: s = s_pcm.big ? (int32_t)((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16) : (int32_t)((uint32_t)p[1] << 24 | (uint32_t)p[0] << 16); break;
                case 3: s = (int32_t)((uint32_t)p[2] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 8); break;
                case 4: s = (int32_t)((uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]); break;
                default: s = (int32_t)((uint32_t)(p[0] ^ 0x80) << 24); break;
                }
                v[c] = s * scale;
            }
            if (s_pcm.ch == 1) v[1] = v[0];
            float *dst = s_ring.buf[(h + i) & s_ring.mask];
            dst[0] = v[0]; dst[1] = v[1];
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        s_ring.head = h + k;
    }
    return true;
}

/* feed compressed bytes to the decoder; the PCM goes into the ring */
static bool dec_feed(uint8_t *d, size_t n, bool eos, uint32_t gen, bool *first, uint32_t start_ms)
{
    if (!s_dec_out) {
        s_dec_cap = 32768;
        s_dec_out = ps_malloc(s_dec_cap);
        if (!s_dec_out) { s_dec_cap = 0; return false; }
    }
    esp_audio_simple_dec_raw_t raw = { .buffer = d, .len = (uint32_t)n, .eos = eos };
    for (int guard = 0; guard < 256; guard++) {
        if (s_rx.gen != gen) return false;
        esp_audio_simple_dec_out_t out = { .buffer = s_dec_out, .len = s_dec_cap };
        esp_audio_err_t e = esp_audio_simple_dec_process(s_dec, &raw, &out);
        if (e == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            uint8_t *nb = heap_caps_realloc(s_dec_out, out.needed_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!nb) return false;
            s_dec_out = nb; s_dec_cap = out.needed_size;
            continue;
        }
        if (e != ESP_AUDIO_ERR_OK && !raw.consumed && !out.decoded_size) {
            if (*first && e != ESP_AUDIO_ERR_DATA_LACK) { ESP_LOGW(TAG, "this song could not be decoded (%d)", e); return false; }
            return true;                                         /* needs more data, or a damaged frame mid-song */
        }
        if (out.decoded_size) {
            if (*first) {
                esp_audio_simple_dec_info_t info;
                if (esp_audio_simple_dec_get_info(s_dec, &info) != ESP_AUDIO_ERR_OK || !info.sample_rate ||
                    (info.bits_per_sample != 16 && info.bits_per_sample != 24 && info.bits_per_sample != 32) || info.channel < 1 || info.channel > 8) {
                    ESP_LOGW(TAG, "this song has a layout the box does not play");
                    return false;
                }
                s_pcm.rate = info.sample_rate; s_pcm.bytes = info.bits_per_sample / 8; s_pcm.ch = info.channel; s_pcm.big = false;
                if (info.bitrate) s_rx.seen_bitrate = info.bitrate;
                if (start_ms) s_pcm.skip = (uint32_t)((uint64_t)start_ms * s_pcm.rate / 1000);   /* decode from the start, drop up to here */
                *first = false;
                if (s_rx.gen != gen) return false;
                track_begins("decoded");
            }
            size_t fb = (size_t)s_pcm.bytes * s_pcm.ch;
            if (s_pcm.ch > 2) {                                  /* keep the front left/right of multichannel audio */
                size_t frames = out.decoded_size / fb;
                for (size_t i = 0; i < frames; i++) memmove(s_dec_out + i * s_pcm.bytes * 2, s_dec_out + i * fb, s_pcm.bytes * 2);
                uint8_t ch = s_pcm.ch; s_pcm.ch = 2;
                bool ok = ring_push(s_dec_out, frames * s_pcm.bytes * 2, gen);
                s_pcm.ch = ch;
                if (!ok) return false;
            } else if (!ring_push(s_dec_out, out.decoded_size / fb * fb, gen)) return false;
        }
        if (!raw.consumed && !out.decoded_size) break;
        raw.buffer += raw.consumed; raw.len -= raw.consumed; raw.consumed = 0;
        if (!raw.len && !eos) break;
        if (!raw.len && eos && !out.decoded_size) break;
    }
    return true;
}

static fmt_t fmt_from(const char *ctype, const char *url, const uint8_t *head, size_t hn)
{
    char ct[96]; strlcpy(ct, ctype ? ctype : "", sizeof(ct));
    for (char *p = ct; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (strstr(ct, "audio/l16")) return F_L16;
    if (strstr(ct, "flac")) return F_FLAC;
    if (strstr(ct, "mpeg") || strstr(ct, "mp3")) return F_MP3;
    if (strstr(ct, "aac")) return F_AAC;
    if (strstr(ct, "mp4") || strstr(ct, "m4a")) return F_M4A;
    if (strstr(ct, "wav")) return F_WAV;
    if (strstr(ct, "ogg") || strstr(ct, "vorbis") || strstr(ct, "opus")) return F_OGG;
    /* the file's own first bytes */
    if (hn >= 4 && !memcmp(head, "fLaC", 4)) return F_FLAC;
    if (hn >= 12 && !memcmp(head, "RIFF", 4) && !memcmp(head + 8, "WAVE", 4)) return F_WAV;
    if (hn >= 4 && !memcmp(head, "OggS", 4)) return F_OGG;
    if (hn >= 8 && !memcmp(head + 4, "ftyp", 4)) return F_M4A;
    if (hn >= 3 && !memcmp(head, "ID3", 3)) return F_MP3;
    if (hn >= 2 && head[0] == 0xFF && (head[1] & 0xF6) == 0xF0) return F_AAC;      /* ADTS */
    if (hn >= 2 && head[0] == 0xFF && (head[1] & 0xE0) == 0xE0) return F_MP3;
    /* the address */
    const char *q = url ? strchr(url, '?') : NULL;
    size_t ul = url ? (q ? (size_t)(q - url) : strlen(url)) : 0;
    const char *dot = NULL;
    for (size_t i = 0; i < ul; i++) if (url[i] == '.') dot = url + i;
    if (dot) {
        if (!strncasecmp(dot, ".flac", 5)) return F_FLAC;
        if (!strncasecmp(dot, ".mp3", 4)) return F_MP3;
        if (!strncasecmp(dot, ".m4a", 4) || !strncasecmp(dot, ".mp4", 4) || !strncasecmp(dot, ".alac", 5)) return F_M4A;
        if (!strncasecmp(dot, ".aac", 4)) return F_AAC;
        if (!strncasecmp(dot, ".wav", 4)) return F_WAV;
        if (!strncasecmp(dot, ".ogg", 4) || !strncasecmp(dot, ".oga", 4) || !strncasecmp(dot, ".opus", 5)) return F_OGG;
    }
    return F_NONE;
}

static const char *fmt_name(fmt_t f)
{
    static const char *n[] = { "?", "MP3", "AAC", "M4A", "FLAC", "WAV", "Ogg", "L16" };
    return n[f];
}

/* FLAC frame header at b (RFC 9639 9.1): length of a valid header, 0 if not one; *num = frame or sample number */
static uint8_t crc8(const uint8_t *d, size_t n)
{
    uint8_t c = 0;
    while (n--) { c ^= *d++; for (int i = 0; i < 8; i++) c = c & 0x80 ? (uint8_t)(c << 1) ^ 0x07 : (uint8_t)(c << 1); }
    return c;
}
static size_t flac_frame_at(const uint8_t *b, size_t n, uint64_t *num, bool *variable)
{
    if (n < 16 || b[0] != 0xFF || (b[1] & 0xFE) != 0xF8) return 0;
    uint8_t bs = b[2] >> 4, sr = b[2] & 15, ch = b[3] >> 4, bps = (b[3] >> 1) & 7;
    if (!bs || sr == 15 || ch > 10 || bps == 3 || (b[3] & 1)) return 0;
    size_t i = 4;
    uint8_t c0 = b[i];
    int extra = c0 < 0x80 ? 0 : c0 >= 0xFE ? 6 : c0 >= 0xFC ? 5 : c0 >= 0xF8 ? 4 : c0 >= 0xF0 ? 3 : c0 >= 0xE0 ? 2 : c0 >= 0xC0 ? 1 : -1;
    if (extra < 0) return 0;
    uint64_t v = extra ? (c0 & (0x3F >> extra)) : c0;
    for (int k = 1; k <= extra; k++) { if ((b[i + k] & 0xC0) != 0x80) return 0; v = v << 6 | (b[i + k] & 0x3F); }
    i += 1 + extra;
    if (bs == 6) i += 1; else if (bs == 7) i += 2;
    if (sr == 12) i += 1; else if (sr == 13 || sr == 14) i += 2;
    if (i + 1 > n || crc8(b, i) != b[i]) return 0;
    *num = v; *variable = b[1] & 1;
    return i + 1;
}

/* plays one song address into the ring. Returns false if it could not be played at all. */
static bool rx_play(const char *url0, uint32_t start_ms, uint32_t gen)
{
    static EXT_RAM_BSS_ATTR uint8_t buf[16384];
    char *url = ps_strdup(url0);
    if (!url) return false;
    bool same = !strncmp(s_rx.seen_url, url, sizeof(s_rx.seen_url) - 1);
    int64_t offset = 0;
    enum { MID_NONE, MID_FLAC, MID_WAV } mid = MID_NONE;   /* fetched from the middle: what has to go in front */
    if (start_ms && same && (s_rx.seen_fmt == F_MP3 || s_rx.seen_fmt == F_AAC) && s_rx.seen_total > 0 && s_rx.seen_bitrate) {
        offset = (int64_t)start_ms * (s_rx.seen_bitrate / 8) / 1000;   /* constant-bitrate estimate */
    } else if (start_ms && same && s_rx.seen_fmt == F_FLAC && s_rx.flac_ok && s_rx.seen_total > 0 && s_rx.flac_samples && s_rx.flac_rate) {
        double dur = (double)s_rx.flac_samples * 1000.0 / s_rx.flac_rate;
        offset = (int64_t)(start_ms / dur * s_rx.seen_total);       /* close; the frame found there says exactly where */
        mid = MID_FLAC;
    } else if (start_ms && same && s_rx.seen_fmt == F_WAV && s_rx.wav_hdr_n && s_rx.wav_fb && s_rx.wav_rate) {
        offset = s_rx.wav_data_off + (int64_t)((uint64_t)start_ms * s_rx.wav_rate / 1000) * s_rx.wav_fb;
        mid = MID_WAV;
    }
    if (offset && s_rx.seen_total > 0 && offset >= s_rx.seen_total) offset = s_rx.seen_total - 1;
    s_pcm.skip = 0;
    hc_t *c = ps_calloc(1, sizeof(hc_t));
    if (!c) { free(url); return false; }
    c->fd = -1;
    bool played_any = false, ok = false, first = true;
    fmt_t fmt = F_NONE;
    int64_t got = 0, total = -1;
    size_t peek_carry = 0;
    for (int attempt = 0, redirects = 0; attempt < 4 && s_rx.gen == gen; attempt++) {
        char extra[160] = "transferMode.dlna.org: Streaming\r\n";
        int64_t from = offset + got;
        if (from > 0) snprintf(extra + strlen(extra), sizeof(extra) - strlen(extra), "Range: bytes=%lld-\r\n", (long long)from);
        if (!hc_open(c, "GET", url, extra, NULL, 0, 6000)) { ESP_LOGW(TAG, "could not reach the song's server"); vTaskDelay(pdMS_TO_TICKS(500)); continue; }
        s_rx.fd = c->fd;
        if ((c->status == 301 || c->status == 302 || c->status == 303 || c->status == 307 || c->status == 308) && c->location[0] && redirects++ < 4) {
            free(url); url = ps_strdup(c->location); hc_close(c); s_rx.fd = -1; attempt--;
            if (!url) break;
            continue;
        }
        if (c->status != 200 && c->status != 206) { ESP_LOGW(TAG, "song server said %d", c->status); hc_close(c); s_rx.fd = -1; break; }
        if (from > 0 && c->status == 200) {
            if (got) { hc_close(c); s_rx.fd = -1; break; }        /* cannot resume this one */
            offset = 0; mid = MID_NONE;                          /* no byte ranges: decode from the start and skip */
        }
        if (total < 0) total = c->total >= 0 ? c->total : c->length;
        if (first && fmt == F_NONE) {
            int k = hc_read(c, buf, 512);                        /* peek at the first bytes */
            if (k <= 0) { hc_close(c); s_rx.fd = -1; continue; }
            fmt = offset ? s_rx.seen_fmt : fmt_from(c->ctype, url, buf, k);
            if (!offset) {                                       /* remembered now: a seek can come before the song ends */
                strlcpy(s_rx.seen_url, url0, sizeof(s_rx.seen_url));
                s_rx.seen_fmt = fmt; s_rx.seen_total = total;
            }
            if (!offset && fmt == F_FLAC) {                      /* keep STREAMINFO: length, and seeking later */
                s_rx.flac_ok = false;
                if (k >= 42 && !memcmp(buf, "fLaC", 4) && (buf[4] & 0x7F) == 0) {
                    const uint8_t *si = buf + 8;
                    memcpy(s_rx.flac_hdr, buf, 42); s_rx.flac_hdr[4] |= 0x80;      /* the only metadata block */
                    uint32_t minbs = si[0] << 8 | si[1], maxbs = si[2] << 8 | si[3];
                    s_rx.flac_rate = (uint32_t)si[10] << 12 | si[11] << 4 | si[12] >> 4;
                    s_rx.flac_samples = (uint64_t)(si[13] & 15) << 32 | (uint32_t)si[14] << 24 | si[15] << 16 | si[16] << 8 | si[17];
                    s_rx.flac_bs = minbs == maxbs ? minbs : 0;
                    s_rx.flac_ok = s_rx.flac_rate > 0;
                    if (s_rx.flac_ok && s_rx.flac_samples) { s_rx.found_queued = s_rx.queued; s_rx.found_dur_ms = (uint32_t)(s_rx.flac_samples * 1000 / s_rx.flac_rate); }
                }
            } else if (!offset && fmt == F_WAV) {                /* keep the header up to the samples */
                s_rx.wav_hdr_n = 0;
                if (k >= 12 && !memcmp(buf, "RIFF", 4) && !memcmp(buf + 8, "WAVE", 4)) {
                    for (size_t i = 12; i + 8 <= (size_t)k; ) {
                        uint32_t len = buf[i + 4] | buf[i + 5] << 8 | buf[i + 6] << 16 | (uint32_t)buf[i + 7] << 24;
                        if (!memcmp(buf + i, "fmt ", 4) && i + 24 <= (size_t)k) {
                            s_rx.wav_rate = buf[i + 12] | buf[i + 13] << 8 | buf[i + 14] << 16 | (uint32_t)buf[i + 15] << 24;
                            s_rx.wav_fb = buf[i + 20] | buf[i + 21] << 8;
                        }
                        if (!memcmp(buf + i, "data", 4)) {
                            if (i + 8 <= sizeof(s_rx.wav_hdr)) { memcpy(s_rx.wav_hdr, buf, i + 8); s_rx.wav_hdr_n = i + 8; s_rx.wav_data_off = i + 8; }
                            break;
                        }
                        i += 8 + len + (len & 1);
                    }
                    if (s_rx.wav_hdr_n && s_rx.wav_fb && s_rx.wav_rate && total > 0) {
                        s_rx.found_queued = s_rx.queued;
                        s_rx.found_dur_ms = (uint32_t)((uint64_t)(total - s_rx.wav_data_off) / s_rx.wav_fb * 1000 / s_rx.wav_rate);
                    }
                }
            }
            ESP_LOGI(TAG, "song: %s, %s, %lld bytes%s", fmt_name(fmt), c->ctype, (long long)total, offset ? " (from the middle)" : "");
            if (fmt == F_NONE) { ESP_LOGW(TAG, "unknown song format: %s", c->ctype); hc_close(c); s_rx.fd = -1; break; }
            if (fmt == F_L16) {
                char *r = strcasestr(c->ctype, "rate="), *ch = strcasestr(c->ctype, "channels=");
                s_pcm.rate = r ? atoi(r + 5) : 44100; s_pcm.ch = ch ? atoi(ch + 9) : 2; s_pcm.bytes = 2; s_pcm.big = true;
                if (s_pcm.ch < 1 || s_pcm.ch > 2) s_pcm.ch = 2;
                if (start_ms && !offset) s_pcm.skip = (uint32_t)((uint64_t)start_ms * s_pcm.rate / 1000);
                first = false;
                track_begins("L16");
            } else {
                static const esp_audio_simple_dec_type_t T[] = { 0, ESP_AUDIO_SIMPLE_DEC_TYPE_MP3, ESP_AUDIO_SIMPLE_DEC_TYPE_AAC,
                    ESP_AUDIO_SIMPLE_DEC_TYPE_M4A, ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC, ESP_AUDIO_SIMPLE_DEC_TYPE_WAV, ESP_AUDIO_SIMPLE_DEC_TYPE_OGG };
                esp_audio_simple_dec_cfg_t cfg = { .dec_type = T[fmt] };
                if (esp_audio_simple_dec_open(&cfg, &s_dec) != ESP_AUDIO_ERR_OK) { ESP_LOGE(TAG, "no %s decoder", fmt_name(fmt)); s_dec = NULL; hc_close(c); s_rx.fd = -1; break; }
                if (offset) s_pcm.skip = 0;
            }
            got += k;
            if (mid == MID_FLAC) {                               /* find a frame, then decode from it behind STREAMINFO */
                size_t n = k, at = 0; uint64_t num = 0; bool var = false, found = false;
                while (!found && s_rx.gen == gen) {
                    for (at = 0; at + 16 <= n; at++) if (flac_frame_at(buf + at, n - at, &num, &var)) { found = true; break; }
                    if (found || n >= sizeof(buf) - 64) break;
                    int m = hc_read(c, buf + n, sizeof(buf) - n);
                    if (m <= 0) break;
                    n += m; got += m;
                }
                if (!found) { ESP_LOGW(TAG, "no FLAC frame where the seek landed"); hc_close(c); s_rx.fd = -1; break; }
                uint64_t sample = var ? num : num * (s_rx.flac_bs ? s_rx.flac_bs : 4096);
                s_o.base_ms = (uint32_t)(sample * 1000 / s_rx.flac_rate);
                uint8_t hdr[42]; memcpy(hdr, s_rx.flac_hdr, 42);
                if (!dec_feed(hdr, 42, false, gen, &first, 0) || !dec_feed(buf + at, n - at, false, gen, &first, 0)) { hc_close(c); s_rx.fd = -1; break; }
            } else if (mid == MID_WAV) {
                uint8_t *h = ps_malloc(s_rx.wav_hdr_n);
                if (h) { memcpy(h, s_rx.wav_hdr, s_rx.wav_hdr_n); dec_feed(h, s_rx.wav_hdr_n, false, gen, &first, 0); free(h); }
                s_o.base_ms = start_ms;
                if (!dec_feed(buf, k, false, gen, &first, 0)) { hc_close(c); s_rx.fd = -1; break; }
            } else if (fmt == F_L16) peek_carry = k;
            else if (!dec_feed(buf, k, false, gen, &first, offset ? 0 : start_ms)) { hc_close(c); s_rx.fd = -1; break; }
        }
        size_t carry = peek_carry; peek_carry = 0;
        int64_t busy_since = esp_timer_get_time();
        for (;;) {
            if (s_rx.gen != gen) break;
            if (esp_timer_get_time() - busy_since > 20000) {     /* decoding fast (a seek, or catching up): let other tasks run */
                vTaskDelay(2);
                busy_since = esp_timer_get_time();
            }
            int k = hc_read(c, buf + carry, sizeof(buf) - carry);
            if (k <= 0) break;
            got += k;
            if (fmt == F_L16) {
                size_t n = carry + k, use = n & ~(size_t)3;
                if (!ring_push(buf, use, gen)) break;
                carry = n - use; memmove(buf, buf + use, carry);
            } else if (!dec_feed(buf, k, false, gen, &first, offset ? 0 : start_ms)) break;
            played_any = played_any || !first;
        }
        hc_close(c); s_rx.fd = -1;
        if (s_rx.gen != gen) break;
        if (total > 0 && offset + got < total) {                 /* cut off: pick up where it stopped */
            ESP_LOGW(TAG, "song cut off at %lld of %lld bytes: resuming", (long long)(offset + got), (long long)total);
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }
        ok = true;
        break;
    }
    if (s_dec) {
        if (ok && s_rx.gen == gen) dec_feed(buf, 0, true, gen, &first, 0);   /* the last frame */
        esp_audio_simple_dec_close(s_dec); s_dec = NULL;
    }
    free(c); free(url);
    return !first || played_any;
}

static void rx_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint32_t gen = s_rx.gen;
        char *url = s_rx.url; s_rx.url = NULL;
        if (!url) continue;
        s_rx_active_flag = true;
        uint32_t start = s_rx.start_ms;
        s_rx.seen_bitrate = strncmp(s_rx.seen_url, url, sizeof(s_rx.seen_url) - 1) ? 0 : s_rx.seen_bitrate;
        s_rx_busy = true;
        bool ok = rx_play(url, start, gen);
        s_rx_busy = false;
        free(url);
        if (s_rx.gen == gen) {
            s_rx_active_flag = false;
            if (ok) s_rx.ev_done = true; else s_rx.ev_failed = true;
            if (s_ctl_task) xTaskNotifyGive(s_ctl_task);
        }
    }
}

/* ======================================================================================
 * transport: what is loaded, what plays next, the box-page queue
 * ====================================================================================== */
typedef enum { W_STOPPED, W_PLAYING, W_PAUSED } want_t;
static SemaphoreHandle_t s_lock;
static track_t s_cur, s_next;
static want_t s_want = W_STOPPED;
static bool s_next_started;              /* the next track's stream has been started (queued) */
static uint32_t s_stop_pos;              /* a seek while stopped: start from here */
static track_t *s_q; static int s_qn, s_qi = -1;   /* the box page's queue */
static volatile bool s_yielded;
static volatile uint32_t s_avt_seq, s_rc_seq;      /* bump to send an event */

typedef enum { OP_SET_URI, OP_SET_NEXT, OP_PLAY, OP_PAUSE, OP_STOP, OP_SEEK, OP_NEXT, OP_PREV, OP_QUEUE, OP_YIELD } op_t;
typedef struct { op_t op; int32_t arg; char *url, *meta; track_t *q; int qn; } cmd_t;
static QueueHandle_t s_cmdq;

static void post(op_t op, int32_t arg, char *url, char *meta)
{
    cmd_t c = { .op = op, .arg = arg, .url = url, .meta = meta };
    if (!s_cmdq || xQueueSend(s_cmdq, &c, pdMS_TO_TICKS(200)) != pdTRUE) { free(url); free(meta); }
}

static void flush_ring(void)
{
    s_ps = PS_STOPPED;
    rx_abort();
    for (int i = 0; i < 30 && s_rx_busy; i++) vTaskDelay(pdMS_TO_TICKS(10));   /* the reader leaves the ring alone */
    vTaskDelay(pdMS_TO_TICKS(20));                               /* let the audio task leave render() */
    s_ring.base = s_ring.head + RS_HIST; s_ring.frac = 0;
    s_o.next_pending = false; s_o.played = 0; s_o.cur_rate = 0;
    s_o.ev_boundary = s_o.ev_end = s_o.ev_started = false;
    s_rx.ev_done = s_rx.ev_failed = false;
    s_rx_active_flag = false;
    s_next_started = false;
}

static bool ring_ready(void)
{
    if (s_ring.buf) return true;
    float (*b)[2] = heap_caps_malloc(RING_FRAMES * sizeof(float) * 2, MALLOC_CAP_SPIRAM);
    if (!b) { ESP_LOGE(TAG, "no memory for the music buffer (PSRAM free %u)", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM)); return false; }
    s_ring.head = 0; s_ring.base = RS_HIST;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    s_ring.buf = b;
    return true;
}

static void start_stream(const char *url, uint32_t start_ms, bool queued)
{
    if (!ring_ready()) { s_rx.ev_failed = true; return; }
    if (!queued) rx_abort();
    uint32_t gen = ++s_rx.gen;
    (void)gen;
    free(s_rx.url);
    s_rx.url = ps_strdup(url);
    s_rx.start_ms = start_ms;
    s_rx.queued = queued;
    s_rx.ev_done = s_rx.ev_failed = false;
    s_rx_active_flag = true;
    xTaskNotifyGive(s_rx_task);
}

static void play_from(uint32_t ms)
{
    flush_ring();
    if (!s_cur.url) return;
    s_o.base_ms = ms;
    s_ps = s_want == W_PAUSED ? PS_PAUSED : PS_BUFFERING;
    start_stream(s_cur.url, ms, false);
    s_avt_seq++;
}

static void set_track(track_t *t, char *url, char *meta)
{
    track_clear(t);
    t->url = url; t->meta = meta;
    didl_fields(t);
}

static void copy_track(track_t *d, const track_t *s)
{
    track_clear(d);
    *d = *s;
    d->url = ps_strdup(s->url);
    d->meta = ps_strdup(s->meta);
}

/* the next track: from the box page's queue, or the one an app sent ahead */
static const track_t *upcoming(void)
{
    if (s_qi >= 0) return s_qi + 1 < s_qn ? &s_q[s_qi + 1] : NULL;
    return s_next.url ? &s_next : NULL;
}

static void take_speaker(void)
{
    s_yielded = false;
    net_dlna_playing(true);
}

static void queue_clear(void)
{
    for (int i = 0; i < s_qn; i++) track_clear(&s_q[i]);
    free(s_q); s_q = NULL; s_qn = 0; s_qi = -1;
}

static void advance(void)                                        /* the next track became the current one */
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_qi >= 0 && s_qi + 1 < s_qn) { s_qi++; copy_track(&s_cur, &s_q[s_qi]); }
    else if (s_next.url) { track_clear(&s_cur); s_cur = s_next; memset(&s_next, 0, sizeof(s_next)); }
    xSemaphoreGive(s_lock);
    s_next_started = false;
    s_avt_seq++;
    ESP_LOGI(TAG, "now: %s - %s", s_cur.artist, s_cur.title);
    zc_notify();
}

static void jump_to(int qi)                                      /* queue position, or -1: the app's next track */
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (qi >= 0) { s_qi = qi; copy_track(&s_cur, &s_q[qi]); }
    else if (s_next.url) { track_clear(&s_cur); s_cur = s_next; memset(&s_next, 0, sizeof(s_next)); }
    xSemaphoreGive(s_lock);
    if (s_want != W_PLAYING) take_speaker();
    s_want = W_PLAYING;
    play_from(0);
    zc_notify();
}

static void do_cmd(cmd_t *c)
{
    switch (c->op) {
    case OP_SET_URI: {
        bool was_playing = s_want == W_PLAYING;
        flush_ring();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        queue_clear();                                           /* an app took over */
        set_track(&s_cur, c->url, c->meta);
        track_clear(&s_next);
        xSemaphoreGive(s_lock);
        c->url = c->meta = NULL;
        s_stop_pos = 0;
        s_want = was_playing ? W_PLAYING : W_STOPPED;
        if (was_playing) play_from(0);
        ESP_LOGI(TAG, "song from an app: %s - %s", s_cur.artist, s_cur.title);
        s_avt_seq++;
        break;
    }
    case OP_SET_NEXT: {
        bool same = c->url && s_next.url && !strcmp(c->url, s_next.url);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_qi >= 0) queue_clear();
        if (c->url && c->url[0]) set_track(&s_next, c->url, c->meta); else { track_clear(&s_next); free(c->url); free(c->meta); }
        xSemaphoreGive(s_lock);
        c->url = c->meta = NULL;
        if (s_next_started && !same) {                           /* a different next song than the one already fetched */
            s_next_started = false;
            rx_abort();
            for (int i = 0; i < 30 && s_rx_busy; i++) vTaskDelay(pdMS_TO_TICKS(10));
            if (s_o.next_pending) { s_ring.head = s_o.next_start; s_o.next_pending = false; }   /* drop its samples */
            s_rx_active_flag = false;
            s_rx.ev_done = true;                                 /* fetch the new one behind the current song */
        }
        s_avt_seq++;
        break;
    }
    case OP_PLAY:
        if (!s_cur.url) break;
        take_speaker();
        if (s_want == W_PAUSED && s_ps == PS_PAUSED) {
            s_want = W_PLAYING;
            s_ps = rs_fillf(&s_ring) > RS_HIST + 1 ? PS_RUNNING : PS_BUFFERING;
        } else if (s_want != W_PLAYING || s_ps == PS_STOPPED) {
            s_want = W_PLAYING;
            play_from(s_stop_pos); s_stop_pos = 0;
        }
        s_avt_seq++;
        break;
    case OP_PAUSE:
        if (s_want == W_PLAYING) { s_want = W_PAUSED; if (s_ps != PS_STOPPED) s_ps = PS_PAUSED; s_avt_seq++; net_dlna_playing(false); }
        break;
    case OP_YIELD:
        if (s_want == W_PLAYING) { s_yielded = true; s_want = W_PAUSED; if (s_ps != PS_STOPPED) s_ps = PS_PAUSED; s_avt_seq++; spin_own_source(SPIN_OWN_DLNA, false); ESP_LOGI(TAG, "another source took the speaker: pausing"); }
        break;
    case OP_STOP:
        flush_ring();
        if (s_want != W_STOPPED) net_dlna_playing(false);
        s_want = W_STOPPED; s_stop_pos = 0; s_o.base_ms = 0;
        s_avt_seq++;
        break;
    case OP_SEEK:
        if (!s_cur.url) break;
        if (s_want == W_STOPPED) { s_stop_pos = (uint32_t)c->arg; s_avt_seq++; break; }
        play_from((uint32_t)c->arg);
        break;
    case OP_NEXT:
        if (s_qi >= 0) { if (s_qi + 1 < s_qn) jump_to(s_qi + 1); }
        else if (s_next.url) jump_to(-1);
        break;
    case OP_PREV: {
        uint32_t pos = s_o.base_ms + (uint32_t)(s_o.played * 1000 / (s_o.cur_rate ? s_o.cur_rate : 44100));
        if (s_qi > 0 && pos < 4000) jump_to(s_qi - 1);
        else if (s_want != W_STOPPED) play_from(0);
        break;
    }
    case OP_QUEUE:
        flush_ring();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        queue_clear();
        track_clear(&s_next);
        s_q = c->q; s_qn = c->qn; c->q = NULL;
        xSemaphoreGive(s_lock);
        jump_to(c->arg < s_qn ? c->arg : 0);
        ESP_LOGI(TAG, "playing %d songs from the music library", s_qn);
        break;
    }
    free(c->url); free(c->meta);
    if (c->q) { for (int i = 0; i < c->qn; i++) track_clear(&c->q[i]); free(c->q); }
}

static void ctl_task(void *arg)
{
    for (;;) {
        cmd_t c;
        if (xQueueReceive(s_cmdq, &c, pdMS_TO_TICKS(40)) == pdTRUE) { do_cmd(&c); zc_notify(); }
        /* the current song's stream ended: fetch the next one behind it (no gap) */
        if (s_rx.ev_done) {
            s_rx.ev_done = false;
            const track_t *n = upcoming();
            if (n && !s_next_started && s_want != W_STOPPED) {
                s_next_started = true;
                start_stream(n->url, 0, true);
            }
        }
        if (s_rx.ev_failed) {
            s_rx.ev_failed = false;
            ESP_LOGW(TAG, "song could not be played");
            if (s_next_started) {                                /* the queued one failed: skip it later */
                s_next_started = false;
            } else if (upcoming() && s_want == W_PLAYING) {
                if (s_qi >= 0) jump_to(s_qi + 1); else jump_to(-1);
            } else {
                s_want = W_STOPPED; s_ps = PS_STOPPED; s_avt_seq++; zc_notify();
            }
        }
        if (s_o.ev_started) { s_o.ev_started = false; s_avt_seq++; zc_notify(); }
        if (s_rx.found_dur_ms) {                                 /* the file told its length (FLAC, WAV) */
            uint32_t d = s_rx.found_dur_ms; s_rx.found_dur_ms = 0;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            track_t *t = s_rx.found_queued ? (track_t *)upcoming() : &s_cur;
            if (t && !t->dur_ms) { t->dur_ms = d; s_avt_seq++; }
            xSemaphoreGive(s_lock);
        }
        if (s_o.ev_boundary) { s_o.ev_boundary = false; advance(); }
        if (s_o.ev_end) {
            s_o.ev_end = false;
            if (s_next_started && upcoming()) { advance(); play_from(0); }      /* its stream failed to start in time */
            else if (upcoming() && s_want == W_PLAYING) { if (s_qi >= 0) jump_to(s_qi + 1); else jump_to(-1); }
            else { s_want = W_STOPPED; s_o.base_ms = 0; s_o.played = 0; s_avt_seq++; net_dlna_playing(false); zc_notify(); }
        }
    }
}

/* ======================================================================================
 * public: what net.c shows and the buttons
 * ====================================================================================== */
bool dlna_playing(void) { return s_want == W_PLAYING && (s_ps == PS_RUNNING || s_ps == PS_BUFFERING); }
bool dlna_has_media(void) { return s_cur.url != NULL; }
void dlna_yield(bool y) { if (y && s_want == W_PLAYING) post(OP_YIELD, 0, NULL, NULL); }

static uint32_t pos_ms(void)
{
    if (s_want == W_STOPPED) return s_stop_pos;
    uint32_t r = s_o.cur_rate ? s_o.cur_rate : 44100;
    return s_o.base_ms + (uint32_t)(s_o.played * 1000 / r);
}

void dlna_get(dlna_status_t *o)
{
    memset(o, 0, sizeof(*o));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    o->loaded = s_cur.url != NULL;
    o->playing = dlna_playing();
    o->has_next = upcoming() != NULL;
    o->has_prev = s_qi > 0;
    o->dur_ms = s_cur.dur_ms;
    o->pos_ms = pos_ms();
    if (o->dur_ms && o->pos_ms > o->dur_ms) o->pos_ms = o->dur_ms;
    strlcpy(o->title, s_cur.title, sizeof(o->title));
    strlcpy(o->artist, s_cur.artist, sizeof(o->artist));
    strlcpy(o->album, s_cur.album, sizeof(o->album));
    strlcpy(o->art, s_cur.art, sizeof(o->art));
    xSemaphoreGive(s_lock);
}

void dlna_command(int cmd, int32_t arg)
{
    switch (cmd) {
    case ZC_TR_PLAY: post(OP_PLAY, 0, NULL, NULL); break;
    case ZC_TR_PAUSE: post(OP_PAUSE, 0, NULL, NULL); break;
    case ZC_TR_PLAY_PAUSE: post(s_want == W_PLAYING ? OP_PAUSE : OP_PLAY, 0, NULL, NULL); break;
    case ZC_TR_STOP: post(OP_STOP, 0, NULL, NULL); break;
    case ZC_TR_NEXT: post(OP_NEXT, 0, NULL, NULL); break;
    case ZC_TR_PREV: post(OP_PREV, 0, NULL, NULL); break;
    case ZC_TR_SEEK: post(OP_SEEK, arg < 0 ? 0 : arg, NULL, NULL); break;
    default: break;
    }
}

/* ======================================================================================
 * UPnP device: description, service descriptions (SCPD), SOAP actions
 * ====================================================================================== */
static char s_uuid[48];
#define ST_DEV "urn:schemas-upnp-org:device:MediaRenderer:1"
#define ST_AVT "urn:schemas-upnp-org:service:AVTransport:1"
#define ST_RC  "urn:schemas-upnp-org:service:RenderingControl:1"
#define ST_CM  "urn:schemas-upnp-org:service:ConnectionManager:1"

static const char *SINK =
    "http-get:*:audio/mpeg:*,http-get:*:audio/mp3:*,http-get:*:audio/flac:*,http-get:*:audio/x-flac:*,"
    "http-get:*:audio/wav:*,http-get:*:audio/x-wav:*,http-get:*:audio/wave:*,http-get:*:audio/aac:*,http-get:*:audio/aacp:*,"
    "http-get:*:audio/mp4:*,http-get:*:audio/x-m4a:*,http-get:*:audio/m4a:*,http-get:*:audio/ogg:*,http-get:*:application/ogg:*,"
    "http-get:*:audio/L16;rate=44100;channels=2:*,http-get:*:audio/L16;rate=48000;channels=2:*,http-get:*:audio/L16;rate=44100;channels=1:*";

/* compact service tables: actions "Name:in Arg=StateVar,out Arg=StateVar;..." and state variables */
typedef struct { const char *name, *type; bool events; const char *allowed; } svar_t;

static const char *AVT_ACTIONS =
    "SetAVTransportURI:in InstanceID=A_ARG_TYPE_InstanceID,in CurrentURI=AVTransportURI,in CurrentURIMetaData=AVTransportURIMetaData;"
    "SetNextAVTransportURI:in InstanceID=A_ARG_TYPE_InstanceID,in NextURI=NextAVTransportURI,in NextURIMetaData=NextAVTransportURIMetaData;"
    "GetMediaInfo:in InstanceID=A_ARG_TYPE_InstanceID,out NrTracks=NumberOfTracks,out MediaDuration=CurrentMediaDuration,out CurrentURI=AVTransportURI,"
        "out CurrentURIMetaData=AVTransportURIMetaData,out NextURI=NextAVTransportURI,out NextURIMetaData=NextAVTransportURIMetaData,"
        "out PlayMedium=PlaybackStorageMedium,out RecordMedium=RecordStorageMedium,out WriteStatus=RecordMediumWriteStatus;"
    "GetTransportInfo:in InstanceID=A_ARG_TYPE_InstanceID,out CurrentTransportState=TransportState,out CurrentTransportStatus=TransportStatus,out CurrentSpeed=TransportPlaySpeed;"
    "GetPositionInfo:in InstanceID=A_ARG_TYPE_InstanceID,out Track=CurrentTrack,out TrackDuration=CurrentTrackDuration,out TrackMetaData=CurrentTrackMetaData,"
        "out TrackURI=CurrentTrackURI,out RelTime=RelativeTimePosition,out AbsTime=AbsoluteTimePosition,out RelCount=RelativeCounterPosition,out AbsCount=AbsoluteCounterPosition;"
    "GetDeviceCapabilities:in InstanceID=A_ARG_TYPE_InstanceID,out PlayMedia=PossiblePlaybackStorageMedia,out RecMedia=PossibleRecordStorageMedia,out RecQualityModes=PossibleRecordQualityModes;"
    "GetTransportSettings:in InstanceID=A_ARG_TYPE_InstanceID,out PlayMode=CurrentPlayMode,out RecQualityMode=CurrentRecordQualityMode;"
    "Stop:in InstanceID=A_ARG_TYPE_InstanceID;"
    "Play:in InstanceID=A_ARG_TYPE_InstanceID,in Speed=TransportPlaySpeed;"
    "Pause:in InstanceID=A_ARG_TYPE_InstanceID;"
    "Seek:in InstanceID=A_ARG_TYPE_InstanceID,in Unit=A_ARG_TYPE_SeekMode,in Target=A_ARG_TYPE_SeekTarget;"
    "Next:in InstanceID=A_ARG_TYPE_InstanceID;"
    "Previous:in InstanceID=A_ARG_TYPE_InstanceID;"
    "SetPlayMode:in InstanceID=A_ARG_TYPE_InstanceID,in NewPlayMode=CurrentPlayMode;"
    "GetCurrentTransportActions:in InstanceID=A_ARG_TYPE_InstanceID,out Actions=CurrentTransportActions";
static const svar_t AVT_VARS[] = {
    { "TransportState", "string", false, "STOPPED,PLAYING,PAUSED_PLAYBACK,TRANSITIONING,NO_MEDIA_PRESENT" },
    { "TransportStatus", "string", false, "OK,ERROR_OCCURRED" },
    { "PlaybackStorageMedium", "string", false, "NONE,NETWORK" },
    { "RecordStorageMedium", "string", false, "NOT_IMPLEMENTED" },
    { "PossiblePlaybackStorageMedia", "string", false, NULL },
    { "PossibleRecordStorageMedia", "string", false, NULL },
    { "CurrentPlayMode", "string", false, "NORMAL,SHUFFLE,REPEAT_ONE,REPEAT_ALL" },
    { "TransportPlaySpeed", "string", false, "1" },
    { "RecordMediumWriteStatus", "string", false, "NOT_IMPLEMENTED" },
    { "CurrentRecordQualityMode", "string", false, "NOT_IMPLEMENTED" },
    { "PossibleRecordQualityModes", "string", false, NULL },
    { "NumberOfTracks", "ui4", false, NULL },
    { "CurrentTrack", "ui4", false, NULL },
    { "CurrentTrackDuration", "string", false, NULL },
    { "CurrentMediaDuration", "string", false, NULL },
    { "CurrentTrackMetaData", "string", false, NULL },
    { "CurrentTrackURI", "string", false, NULL },
    { "AVTransportURI", "string", false, NULL },
    { "AVTransportURIMetaData", "string", false, NULL },
    { "NextAVTransportURI", "string", false, NULL },
    { "NextAVTransportURIMetaData", "string", false, NULL },
    { "RelativeTimePosition", "string", false, NULL },
    { "AbsoluteTimePosition", "string", false, NULL },
    { "RelativeCounterPosition", "i4", false, NULL },
    { "AbsoluteCounterPosition", "i4", false, NULL },
    { "CurrentTransportActions", "string", false, NULL },
    { "LastChange", "string", true, NULL },
    { "A_ARG_TYPE_SeekMode", "string", false, "REL_TIME,ABS_TIME,TRACK_NR" },
    { "A_ARG_TYPE_SeekTarget", "string", false, NULL },
    { "A_ARG_TYPE_InstanceID", "ui4", false, NULL },
    { NULL } };

static const char *RC_ACTIONS =
    "ListPresets:in InstanceID=A_ARG_TYPE_InstanceID,out CurrentPresetNameList=PresetNameList;"
    "SelectPreset:in InstanceID=A_ARG_TYPE_InstanceID,in PresetName=A_ARG_TYPE_PresetName;"
    "GetMute:in InstanceID=A_ARG_TYPE_InstanceID,in Channel=A_ARG_TYPE_Channel,out CurrentMute=Mute;"
    "SetMute:in InstanceID=A_ARG_TYPE_InstanceID,in Channel=A_ARG_TYPE_Channel,in DesiredMute=Mute;"
    "GetVolume:in InstanceID=A_ARG_TYPE_InstanceID,in Channel=A_ARG_TYPE_Channel,out CurrentVolume=Volume;"
    "SetVolume:in InstanceID=A_ARG_TYPE_InstanceID,in Channel=A_ARG_TYPE_Channel,in DesiredVolume=Volume;"
    "GetVolumeDB:in InstanceID=A_ARG_TYPE_InstanceID,in Channel=A_ARG_TYPE_Channel,out CurrentVolume=VolumeDB;"
    "SetVolumeDB:in InstanceID=A_ARG_TYPE_InstanceID,in Channel=A_ARG_TYPE_Channel,in DesiredVolume=VolumeDB;"
    "GetVolumeDBRange:in InstanceID=A_ARG_TYPE_InstanceID,in Channel=A_ARG_TYPE_Channel,out MinValue=VolumeDB,out MaxValue=VolumeDB";
static const svar_t RC_VARS[] = {
    { "PresetNameList", "string", false, NULL },
    { "Mute", "boolean", false, NULL },
    { "Volume", "ui2", false, "0..100" },
    { "VolumeDB", "i2", false, NULL },
    { "LastChange", "string", true, NULL },
    { "A_ARG_TYPE_Channel", "string", false, "Master" },
    { "A_ARG_TYPE_InstanceID", "ui4", false, NULL },
    { "A_ARG_TYPE_PresetName", "string", false, "FactoryDefaults" },
    { NULL } };

static const char *CM_ACTIONS =
    "GetProtocolInfo:out Source=SourceProtocolInfo,out Sink=SinkProtocolInfo;"
    "GetCurrentConnectionIDs:out ConnectionIDs=CurrentConnectionIDs;"
    "GetCurrentConnectionInfo:in ConnectionID=A_ARG_TYPE_ConnectionID,out RcsID=A_ARG_TYPE_RcsID,out AVTransportID=A_ARG_TYPE_AVTransportID,"
        "out ProtocolInfo=A_ARG_TYPE_ProtocolInfo,out PeerConnectionManager=A_ARG_TYPE_ConnectionManager,out PeerConnectionID=A_ARG_TYPE_ConnectionID,"
        "out Direction=A_ARG_TYPE_Direction,out Status=A_ARG_TYPE_ConnectionStatus";
static const svar_t CM_VARS[] = {
    { "SourceProtocolInfo", "string", true, NULL },
    { "SinkProtocolInfo", "string", true, NULL },
    { "CurrentConnectionIDs", "string", true, NULL },
    { "A_ARG_TYPE_ConnectionStatus", "string", false, "OK,ContentFormatMismatch,InsufficientBandwidth,UnreliableChannel,Unknown" },
    { "A_ARG_TYPE_ConnectionManager", "string", false, NULL },
    { "A_ARG_TYPE_Direction", "string", false, "Input,Output" },
    { "A_ARG_TYPE_ProtocolInfo", "string", false, NULL },
    { "A_ARG_TYPE_ConnectionID", "i4", false, NULL },
    { "A_ARG_TYPE_AVTransportID", "i4", false, NULL },
    { "A_ARG_TYPE_RcsID", "i4", false, NULL },
    { NULL } };

static void scpd(sb_t *s, const char *actions, const svar_t *vars)
{
    sb_str(s, "<?xml version=\"1.0\" encoding=\"utf-8\"?><scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
              "<specVersion><major>1</major><minor>0</minor></specVersion><actionList>");
    for (const char *a = actions; a && *a; ) {
        const char *end = strchr(a, ';'); if (!end) end = a + strlen(a);
        const char *colon = memchr(a, ':', end - a);
        sb_str(s, "<action><name>"); sb_add(s, a, (colon ? colon : end) - a); sb_str(s, "</name>");
        if (colon && colon + 1 < end) {
            sb_str(s, "<argumentList>");
            for (const char *g = colon + 1; g < end; ) {
                const char *ge = memchr(g, ',', end - g); if (!ge) ge = end;
                const char *sp = memchr(g, ' ', ge - g), *eq = memchr(g, '=', ge - g);
                if (sp && eq) {
                    sb_str(s, "<argument><name>"); sb_add(s, sp + 1, eq - sp - 1);
                    sb_str(s, "</name><direction>"); sb_add(s, g, sp - g);
                    sb_str(s, "</direction><relatedStateVariable>"); sb_add(s, eq + 1, ge - eq - 1);
                    sb_str(s, "</relatedStateVariable></argument>");
                }
                g = ge + (ge < end);
            }
            sb_str(s, "</argumentList>");
        }
        sb_str(s, "</action>");
        a = *end ? end + 1 : end;
    }
    sb_str(s, "</actionList><serviceStateTable>");
    for (const svar_t *v = vars; v->name; v++) {
        sb_fmt(s, "<stateVariable sendEvents=\"%s\"><name>%s</name><dataType>%s</dataType>", v->events ? "yes" : "no", v->name, v->type);
        if (v->allowed && !strcmp(v->allowed, "0..100")) sb_str(s, "<allowedValueRange><minimum>0</minimum><maximum>100</maximum><step>1</step></allowedValueRange>");
        else if (v->allowed) {
            sb_str(s, "<allowedValueList>");
            for (const char *p = v->allowed; *p; ) {
                const char *e = strchr(p, ','); if (!e) e = p + strlen(p);
                sb_str(s, "<allowedValue>"); sb_add(s, p, e - p); sb_str(s, "</allowedValue>");
                p = *e ? e + 1 : e;
            }
            sb_str(s, "</allowedValueList>");
        }
        sb_str(s, "</stateVariable>");
    }
    sb_str(s, "</serviceStateTable></scpd>");
}

static void description(sb_t *s)
{
    char name[48]; zc_full_name(name, sizeof(name));
    uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_STA);
    sb_str(s, "<?xml version=\"1.0\" encoding=\"utf-8\"?><root xmlns=\"urn:schemas-upnp-org:device-1-0\" xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\">"
              "<specVersion><major>1</major><minor>0</minor></specVersion><device><deviceType>" ST_DEV "</deviceType><friendlyName>");
    sb_esc(s, name);
    sb_fmt(s, "</friendlyName><manufacturer>Zumungo</manufacturer><manufacturerURL>https://zumungo.com</manufacturerURL>"
              "<modelDescription>Wi-Fi streamer-amplifier</modelDescription><modelName>Zumungo Streamer-Amp</modelName>"
              "<modelNumber>%s</modelNumber><serialNumber>%02X%02X%02X%02X%02X%02X</serialNumber><UDN>%s</UDN>"
              "<dlna:X_DLNADOC>DMR-1.50</dlna:X_DLNADOC><serviceList>",
           esp_app_get_description()->version, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], s_uuid);
    sb_str(s, "<service><serviceType>" ST_AVT "</serviceType><serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>"
              "<SCPDURL>/upnp/avt.xml</SCPDURL><controlURL>/upnp/avt/ctl</controlURL><eventSubURL>/upnp/avt/evt</eventSubURL></service>"
              "<service><serviceType>" ST_RC "</serviceType><serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>"
              "<SCPDURL>/upnp/rc.xml</SCPDURL><controlURL>/upnp/rc/ctl</controlURL><eventSubURL>/upnp/rc/evt</eventSubURL></service>"
              "<service><serviceType>" ST_CM "</serviceType><serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId>"
              "<SCPDURL>/upnp/cm.xml</SCPDURL><controlURL>/upnp/cm/ctl</controlURL><eventSubURL>/upnp/cm/evt</eventSubURL></service>"
              "</serviceList><presentationURL>/</presentationURL></device></root>");
}

static const char *transport_state(void)
{
    if (!s_cur.url) return "NO_MEDIA_PRESENT";
    if (s_want == W_PAUSED) return "PAUSED_PLAYBACK";
    if (s_want == W_PLAYING) return s_ps == PS_BUFFERING && !s_o.played ? "TRANSITIONING" : "PLAYING";
    return "STOPPED";
}
static const char *transport_actions(void)
{
    if (!s_cur.url) return "";
    if (s_want == W_PLAYING) return "Pause,Stop,Seek,Next,Previous";
    return "Play,Stop,Seek,Next,Previous";
}

/* the AVTransport LastChange text (not yet escaped for the event) */
static void avt_lastchange(sb_t *s)
{
    char d[24];
    sb_str(s, "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/AVT/\"><InstanceID val=\"0\">");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    sb_fmt(s, "<TransportState val=\"%s\"/><TransportStatus val=\"OK\"/><TransportPlaySpeed val=\"1\"/>"
              "<PlaybackStorageMedium val=\"%s\"/><CurrentPlayMode val=\"NORMAL\"/><NumberOfTracks val=\"%d\"/><CurrentTrack val=\"%d\"/>",
           transport_state(), s_cur.url ? "NETWORK" : "NONE", s_cur.url ? 1 : 0, s_cur.url ? 1 : 0);
    ms_to_hms(s_cur.dur_ms, d, sizeof(d));
    sb_fmt(s, "<CurrentTrackDuration val=\"%s\"/><CurrentMediaDuration val=\"%s\"/>", d, d);
    sb_str(s, "<AVTransportURI val=\""); sb_esc(s, s_cur.url ? s_cur.url : ""); sb_str(s, "\"/>");
    sb_str(s, "<CurrentTrackURI val=\""); sb_esc(s, s_cur.url ? s_cur.url : ""); sb_str(s, "\"/>");
    sb_t m; sb_init(&m, 1024);
    if (s_cur.meta) sb_str(&m, s_cur.meta); else if (s_cur.url) didl_build(&m, &s_cur);
    sb_str(s, "<AVTransportURIMetaData val=\""); sb_esc(s, m.b); sb_str(s, "\"/>");
    sb_str(s, "<CurrentTrackMetaData val=\""); sb_esc(s, m.b); sb_str(s, "\"/>");
    sb_free(&m);
    const track_t *n = upcoming();
    sb_str(s, "<NextAVTransportURI val=\""); sb_esc(s, n ? n->url : ""); sb_str(s, "\"/>");
    sb_str(s, "<NextAVTransportURIMetaData val=\""); if (n && n->meta) sb_esc(s, n->meta); sb_str(s, "\"/>");
    sb_fmt(s, "<CurrentTransportActions val=\"%s\"/>", transport_actions());
    xSemaphoreGive(s_lock);
    sb_str(s, "</InstanceID></Event>");
}
static void rc_lastchange(sb_t *s)
{
    sb_fmt(s, "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/RCS/\"><InstanceID val=\"0\"><Volume channel=\"Master\" val=\"%d\"/>"
              "<Mute channel=\"Master\" val=\"%d\"/><PresetNameList val=\"FactoryDefaults\"/></InstanceID></Event>",
           audio_get_volume(), audio_get_mute() ? 1 : 0);
}

/* ---- SOAP ---- */
static esp_err_t soap_reply(httpd_req_t *r, const char *svc, const char *action, sb_t *args)
{
    sb_t s;
    if (!sb_init(&s, 1024 + (args ? args->n : 0))) return httpd_resp_send_500(r);
    sb_fmt(&s, "<?xml version=\"1.0\" encoding=\"utf-8\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
               "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%sResponse xmlns:u=\"%s\">", action, svc);
    if (args && args->b) sb_add(&s, args->b, args->n);
    sb_fmt(&s, "</u:%sResponse></s:Body></s:Envelope>", action);
    httpd_resp_set_type(r, "text/xml; charset=\"utf-8\"");
    httpd_resp_set_hdr(r, "EXT", "");
    esp_err_t e = httpd_resp_send(r, s.b, s.n);
    sb_free(&s);
    return e;
}
static esp_err_t soap_fault(httpd_req_t *r, int code, const char *desc)
{
    char b[640];
    snprintf(b, sizeof(b), "<?xml version=\"1.0\" encoding=\"utf-8\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
             "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><s:Fault><faultcode>s:Client</faultcode>"
             "<faultstring>UPnPError</faultstring><detail><UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>%d</errorCode>"
             "<errorDescription>%s</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>", code, desc);
    httpd_resp_set_status(r, "500 Internal Server Error");
    httpd_resp_set_type(r, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(r, b, HTTPD_RESP_USE_STRLEN);
}
static void arg_add(sb_t *a, const char *name, const char *val)       /* val is plain text */
{
    sb_fmt(a, "<%s>", name); sb_esc(a, val ? val : ""); sb_fmt(a, "</%s>", name);
}

static char *read_body(httpd_req_t *r, size_t max)
{
    if (r->content_len > max) return NULL;
    char *b = ps_malloc(r->content_len + 1);
    if (!b) return NULL;
    size_t got = 0;
    while (got < r->content_len) {
        int k = httpd_req_recv(r, b + got, r->content_len - got);
        if (k == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (k <= 0) { free(b); return NULL; }
        got += k;
    }
    b[got] = 0;
    return b;
}

static esp_err_t avt_action(httpd_req_t *r, const char *act, const char *b, const char *e)
{
    sb_t a; sb_init(&a, 2048);
    char v[64], d[24];
    esp_err_t res;
    if (!strcmp(act, "SetAVTransportURI") || !strcmp(act, "SetNextAVTransportURI")) {
        bool next = act[3] == 'N';
        char *uri = xml_text_dup(b, e, next ? "NextURI" : "CurrentURI");
        char *meta = xml_text_dup(b, e, next ? "NextURIMetaData" : "CurrentURIMetaData");
        if (!uri || (!next && !uri[0])) { free(uri); free(meta); sb_free(&a); return soap_fault(r, 402, "Invalid Args"); }
        if (uri[0] && strncasecmp(uri, "http://", 7) && strncasecmp(uri, "https://", 8)) { free(uri); free(meta); sb_free(&a); return soap_fault(r, 716, "Resource not found"); }
        if (meta && !meta[0]) { free(meta); meta = NULL; }
        post(next ? OP_SET_NEXT : OP_SET_URI, 0, uri, meta);
        vTaskDelay(pdMS_TO_TICKS(30));                           /* let it be applied before the app asks back */
    } else if (!strcmp(act, "Play")) {
        if (!s_cur.url) { sb_free(&a); return soap_fault(r, 701, "Transition not available"); }
        post(OP_PLAY, 0, NULL, NULL);
    } else if (!strcmp(act, "Pause")) post(OP_PAUSE, 0, NULL, NULL);
    else if (!strcmp(act, "Stop")) post(OP_STOP, 0, NULL, NULL);
    else if (!strcmp(act, "Next")) post(OP_NEXT, 0, NULL, NULL);
    else if (!strcmp(act, "Previous")) post(OP_PREV, 0, NULL, NULL);
    else if (!strcmp(act, "Seek")) {
        char unit[16], target[32];
        xml_text(b, e, "Unit", unit, sizeof(unit));
        xml_text(b, e, "Target", target, sizeof(target));
        if (!strcmp(unit, "TRACK_NR")) post(OP_SEEK, 0, NULL, NULL);
        else if (!strcmp(unit, "REL_TIME") || !strcmp(unit, "ABS_TIME")) post(OP_SEEK, (int32_t)hms_to_ms(target), NULL, NULL);
        else { sb_free(&a); return soap_fault(r, 710, "Seek mode not supported"); }
    } else if (!strcmp(act, "SetPlayMode")) {
    } else if (!strcmp(act, "GetTransportInfo")) {
        arg_add(&a, "CurrentTransportState", transport_state()); arg_add(&a, "CurrentTransportStatus", "OK"); arg_add(&a, "CurrentSpeed", "1");
    } else if (!strcmp(act, "GetCurrentTransportActions")) {
        arg_add(&a, "Actions", transport_actions());
    } else if (!strcmp(act, "GetDeviceCapabilities")) {
        arg_add(&a, "PlayMedia", "NETWORK"); arg_add(&a, "RecMedia", "NOT_IMPLEMENTED"); arg_add(&a, "RecQualityModes", "NOT_IMPLEMENTED");
    } else if (!strcmp(act, "GetTransportSettings")) {
        arg_add(&a, "PlayMode", "NORMAL"); arg_add(&a, "RecQualityMode", "NOT_IMPLEMENTED");
    } else if (!strcmp(act, "GetMediaInfo") || !strcmp(act, "GetPositionInfo")) {
        bool media = act[3] == 'M';
        xSemaphoreTake(s_lock, portMAX_DELAY);
        sb_t m; sb_init(&m, 1024);
        if (s_cur.meta) sb_str(&m, s_cur.meta); else if (s_cur.url) didl_build(&m, &s_cur);
        ms_to_hms(s_cur.dur_ms, d, sizeof(d));
        if (media) {
            const track_t *n = upcoming();
            arg_add(&a, "NrTracks", s_cur.url ? "1" : "0"); arg_add(&a, "MediaDuration", d);
            arg_add(&a, "CurrentURI", s_cur.url); arg_add(&a, "CurrentURIMetaData", m.b);
            arg_add(&a, "NextURI", n ? n->url : ""); arg_add(&a, "NextURIMetaData", n && n->meta ? n->meta : "");
            arg_add(&a, "PlayMedium", s_cur.url ? "NETWORK" : "NONE"); arg_add(&a, "RecordMedium", "NOT_IMPLEMENTED"); arg_add(&a, "WriteStatus", "NOT_IMPLEMENTED");
        } else {
            uint32_t p = pos_ms(); if (s_cur.dur_ms && p > s_cur.dur_ms) p = s_cur.dur_ms;
            ms_to_hms(p, v, sizeof(v));
            arg_add(&a, "Track", s_cur.url ? "1" : "0"); arg_add(&a, "TrackDuration", d); arg_add(&a, "TrackMetaData", m.b);
            arg_add(&a, "TrackURI", s_cur.url); arg_add(&a, "RelTime", v); arg_add(&a, "AbsTime", v);
            arg_add(&a, "RelCount", "2147483647"); arg_add(&a, "AbsCount", "2147483647");
        }
        sb_free(&m);
        xSemaphoreGive(s_lock);
    } else { sb_free(&a); return soap_fault(r, 401, "Invalid Action"); }
    res = soap_reply(r, ST_AVT, act, &a);
    sb_free(&a);
    return res;
}

static int db256_from_pct(int pct) { return pct <= 0 ? -15360 : (int)((pct - 100) * 0.6f * 256); }
static int pct_from_db256(int v) { int p = (int)lroundf(100 + v / 256.0f / 0.6f); return p < 0 ? 0 : p > 100 ? 100 : p; }

static esp_err_t rc_action(httpd_req_t *r, const char *act, const char *b, const char *e)
{
    sb_t a; sb_init(&a, 512);
    char v[24];
    if (!strcmp(act, "GetVolume")) { snprintf(v, sizeof(v), "%d", audio_get_volume()); arg_add(&a, "CurrentVolume", v); }
    else if (!strcmp(act, "SetVolume")) { xml_text(b, e, "DesiredVolume", v, sizeof(v)); net_set_volume(atoi(v)); s_rc_seq++; }
    else if (!strcmp(act, "GetMute")) arg_add(&a, "CurrentMute", audio_get_mute() ? "1" : "0");
    else if (!strcmp(act, "SetMute")) { xml_text(b, e, "DesiredMute", v, sizeof(v)); net_set_mute(v[0] == '1' || !strcasecmp(v, "true")); s_rc_seq++; }
    else if (!strcmp(act, "GetVolumeDB")) { snprintf(v, sizeof(v), "%d", db256_from_pct(audio_get_volume())); arg_add(&a, "CurrentVolume", v); }
    else if (!strcmp(act, "SetVolumeDB")) { xml_text(b, e, "DesiredVolume", v, sizeof(v)); net_set_volume(pct_from_db256(atoi(v))); s_rc_seq++; }
    else if (!strcmp(act, "GetVolumeDBRange")) { arg_add(&a, "MinValue", "-15360"); arg_add(&a, "MaxValue", "0"); }
    else if (!strcmp(act, "ListPresets")) arg_add(&a, "CurrentPresetNameList", "FactoryDefaults");
    else if (!strcmp(act, "SelectPreset")) {}
    else { sb_free(&a); return soap_fault(r, 401, "Invalid Action"); }
    esp_err_t res = soap_reply(r, ST_RC, act, &a);
    sb_free(&a);
    return res;
}

static esp_err_t cm_action(httpd_req_t *r, const char *act, const char *b, const char *e)
{
    sb_t a; sb_init(&a, 1024);
    if (!strcmp(act, "GetProtocolInfo")) { arg_add(&a, "Source", ""); arg_add(&a, "Sink", SINK); }
    else if (!strcmp(act, "GetCurrentConnectionIDs")) arg_add(&a, "ConnectionIDs", "0");
    else if (!strcmp(act, "GetCurrentConnectionInfo")) {
        arg_add(&a, "RcsID", "0"); arg_add(&a, "AVTransportID", "0"); arg_add(&a, "ProtocolInfo", "");
        arg_add(&a, "PeerConnectionManager", ""); arg_add(&a, "PeerConnectionID", "-1"); arg_add(&a, "Direction", "Input"); arg_add(&a, "Status", "OK");
    } else { sb_free(&a); return soap_fault(r, 401, "Invalid Action"); }
    esp_err_t res = soap_reply(r, ST_CM, act, &a);
    sb_free(&a);
    return res;
}

/* ======================================================================================
 * events (GENA)
 * ====================================================================================== */
typedef struct { bool used, initial; int svc; char sid[48]; char cb[200]; uint32_t seq; int64_t expires_us; uint8_t fails; } sub_t;
static EXT_RAM_BSS_ATTR sub_t s_subs[MAX_SUBS];
static SemaphoreHandle_t s_sub_lock;
static TaskHandle_t s_evt_task;

static bool send_event(sub_t *sub, const char *body, size_t blen)
{
    char host[96]; uint16_t port; const char *path;
    if (!parse_url(sub->cb, host, sizeof(host), &port, &path)) return false;
    int fd = connect_to(host, port, 1500);
    if (fd < 0) { ESP_LOGW(TAG, "event to %s:%u: no connection", host, port); return false; }
    char h[512];
    int n = snprintf(h, sizeof(h), "NOTIFY %s HTTP/1.1\r\nHOST: %s:%u\r\nCONTENT-TYPE: text/xml; charset=\"utf-8\"\r\nNT: upnp:event\r\n"
                     "NTS: upnp:propchange\r\nSID: %s\r\nSEQ: %lu\r\nCONTENT-LENGTH: %u\r\nCONNECTION: close\r\n\r\n",
                     path, host, port, sub->sid, (unsigned long)sub->seq, (unsigned)blen);
    bool ok = send_all(fd, h, n) && send_all(fd, body, blen);
    if (ok) {
        char rb[32]; int k = recv(fd, rb, sizeof(rb) - 1, 0);
        if (k > 0) { rb[k] = 0; ok = strstr(rb, " 200") != NULL; if (!ok) { char *e = strchr(rb, '\r'); if (e) *e = 0; ESP_LOGW(TAG, "event to %s:%u: %s", host, port, rb); } }
        else ESP_LOGW(TAG, "event to %s:%u: no reply", host, port);
    }
    close(fd);
    sub->seq = sub->seq == 0xFFFFFFFFu ? 1 : sub->seq + 1;
    return ok;
}

static void build_event(sb_t *out, int svc)
{
    sb_str(out, "<?xml version=\"1.0\" encoding=\"utf-8\"?><e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">");
    if (svc == 2) {
        sb_str(out, "<e:property><SourceProtocolInfo></SourceProtocolInfo></e:property><e:property><SinkProtocolInfo>");
        sb_esc(out, SINK);
        sb_str(out, "</SinkProtocolInfo></e:property><e:property><CurrentConnectionIDs>0</CurrentConnectionIDs></e:property>");
    } else {
        sb_t lc; sb_init(&lc, 4096);
        if (svc == 0) avt_lastchange(&lc); else rc_lastchange(&lc);
        sb_str(out, "<e:property><LastChange>"); sb_esc(out, lc.b); sb_str(out, "</LastChange></e:property>");
        sb_free(&lc);
    }
    sb_str(out, "</e:propertyset>");
}

static void evt_task(void *arg)
{
    uint32_t avt_sent = 0, rc_sent = 0;
    int last_vol = -1; bool last_mute = false;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
        int vol = audio_get_volume(); bool mute = audio_get_mute();
        if (vol != last_vol || mute != last_mute) { last_vol = vol; last_mute = mute; s_rc_seq++; }
        bool avt = s_avt_seq != avt_sent, rc = s_rc_seq != rc_sent;
        avt_sent = s_avt_seq; rc_sent = s_rc_seq;
        int64_t now = esp_timer_get_time();
        for (int i = 0; i < MAX_SUBS; i++) {
            sub_t snap;
            xSemaphoreTake(s_sub_lock, portMAX_DELAY);
            sub_t *s = &s_subs[i];
            if (s->used && now > s->expires_us) { s->used = false; ESP_LOGI(TAG, "app subscription ended"); }
            bool go = s->used && (s->initial || (s->svc == 0 && avt) || (s->svc == 1 && rc));
            if (go) { s->initial = false; snap = *s; }
            xSemaphoreGive(s_sub_lock);
            if (!go) continue;
            sb_t body;
            if (!sb_init(&body, 4096)) continue;
            build_event(&body, snap.svc);
            bool ok = !body.oom && send_event(&snap, body.b, body.n);
            sb_free(&body);
            xSemaphoreTake(s_sub_lock, portMAX_DELAY);
            if (s->used && !strcmp(s->sid, snap.sid)) {
                s->seq = snap.seq;
                s->fails = ok ? 0 : s->fails + 1;
                if (s->fails >= 3) { s->used = false; ESP_LOGI(TAG, "app stopped answering events: dropped"); }
            }
            xSemaphoreGive(s_sub_lock);
        }
    }
}

static int svc_of(const char *uri)
{
    if (!strncmp(uri, "/upnp/avt", 9)) return 0;
    if (!strncmp(uri, "/upnp/rc", 8)) return 1;
    if (!strncmp(uri, "/upnp/cm", 8)) return 2;
    return -1;
}

static esp_err_t h_subscribe(httpd_req_t *r)
{
    int svc = svc_of(r->uri);
    if (svc < 0 || !strstr(r->uri, "/evt")) return httpd_resp_send_404(r);
    char sid[64] = "", cb[256] = "", to[32] = "";
    httpd_req_get_hdr_value_str(r, "SID", sid, sizeof(sid));
    httpd_req_get_hdr_value_str(r, "CALLBACK", cb, sizeof(cb));
    httpd_req_get_hdr_value_str(r, "TIMEOUT", to, sizeof(to));
    int secs = 1800;
    if (!strncasecmp(to, "Second-", 7) && isdigit((unsigned char)to[7])) secs = atoi(to + 7);
    if (secs < 60) secs = 60;
    if (secs > 7200) secs = 7200;
    int64_t exp = esp_timer_get_time() + (int64_t)secs * 1000000;
    xSemaphoreTake(s_sub_lock, portMAX_DELAY);
    sub_t *s = NULL;
    if (sid[0]) {                                                  /* renewal */
        for (int i = 0; i < MAX_SUBS; i++) if (s_subs[i].used && !strcmp(s_subs[i].sid, sid)) s = &s_subs[i];
        if (!s) { xSemaphoreGive(s_sub_lock); httpd_resp_set_status(r, "412 Precondition Failed"); return httpd_resp_send(r, NULL, 0); }
        s->expires_us = exp;
    } else {
        char *lt = strchr(cb, '<'), *gt = lt ? strchr(lt, '>') : NULL;
        if (!lt || !gt || strncasecmp(lt + 1, "http://", 7)) { xSemaphoreGive(s_sub_lock); httpd_resp_set_status(r, "412 Precondition Failed"); return httpd_resp_send(r, NULL, 0); }
        *gt = 0;
        int slot = -1; int64_t oldest = INT64_MAX;
        for (int i = 0; i < MAX_SUBS; i++) {
            if (!s_subs[i].used) { slot = i; break; }
            if (s_subs[i].expires_us < oldest) { oldest = s_subs[i].expires_us; slot = i; }
        }
        s = &s_subs[slot];
        memset(s, 0, sizeof(*s));
        s->used = true; s->svc = svc; s->initial = true; s->expires_us = exp;
        strlcpy(s->cb, lt + 1, sizeof(s->cb));
        uint32_t r1 = esp_random(), r2 = esp_random();
        snprintf(s->sid, sizeof(s->sid), "uuid:%08lx-%04lx-%04lx-%04lx-%08lx%04lx", (unsigned long)r1, (unsigned long)(r2 >> 16), (unsigned long)(r2 & 0xFFFF),
                 (unsigned long)(esp_random() & 0xFFFF), (unsigned long)esp_random(), (unsigned long)(esp_random() & 0xFFFF));
        char who[64]; strlcpy(who, s->cb + 7, sizeof(who)); char *sl = strchr(who, '/'); if (sl) *sl = 0;
        ESP_LOGI(TAG, "app at %s subscribed to %s events", who, svc == 0 ? "transport" : svc == 1 ? "volume" : "connection");
    }
    char t[32]; snprintf(t, sizeof(t), "Second-%d", secs);
    char sidc[48]; strlcpy(sidc, s->sid, sizeof(sidc));
    xSemaphoreGive(s_sub_lock);
    httpd_resp_set_hdr(r, "SID", sidc);
    httpd_resp_set_hdr(r, "TIMEOUT", t);
    httpd_resp_set_hdr(r, "SERVER", "ESP-IDF UPnP/1.0 Zumungo/1.0");
    esp_err_t e = httpd_resp_send(r, NULL, 0);
    if (s_evt_task) xTaskNotifyGive(s_evt_task);                    /* the first event follows the reply */
    return e;
}

static esp_err_t h_unsubscribe(httpd_req_t *r)
{
    char sid[64] = "";
    httpd_req_get_hdr_value_str(r, "SID", sid, sizeof(sid));
    xSemaphoreTake(s_sub_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_SUBS; i++) if (s_subs[i].used && !strcmp(s_subs[i].sid, sid)) s_subs[i].used = false;
    xSemaphoreGive(s_sub_lock);
    return httpd_resp_send(r, NULL, 0);
}

/* GET /upnp/desc.xml, /upnp/avt.xml, /upnp/rc.xml, /upnp/cm.xml */
static esp_err_t h_upnp_get(httpd_req_t *r)
{
    sb_t s;
    if (!sb_init(&s, 8192)) return httpd_resp_send_500(r);
    if (!strcmp(r->uri, "/upnp/desc.xml")) description(&s);
    else if (!strcmp(r->uri, "/upnp/avt.xml")) scpd(&s, AVT_ACTIONS, AVT_VARS);
    else if (!strcmp(r->uri, "/upnp/rc.xml")) scpd(&s, RC_ACTIONS, RC_VARS);
    else if (!strcmp(r->uri, "/upnp/cm.xml")) scpd(&s, CM_ACTIONS, CM_VARS);
    else { sb_free(&s); return httpd_resp_send_404(r); }
    httpd_resp_set_type(r, "text/xml; charset=\"utf-8\"");
    esp_err_t e = s.oom ? httpd_resp_send_500(r) : httpd_resp_send(r, s.b, s.n);
    sb_free(&s);
    return e;
}

/* POST /upnp/<svc>/ctl */
static esp_err_t h_upnp_post(httpd_req_t *r)
{
    int svc = svc_of(r->uri);
    if (svc < 0 || !strstr(r->uri, "/ctl")) return httpd_resp_send_404(r);
    char sa[160] = "";
    httpd_req_get_hdr_value_str(r, "SOAPACTION", sa, sizeof(sa));
    char *hash = strrchr(sa, '#');
    if (!hash) return soap_fault(r, 401, "Invalid Action");
    char act[48]; strlcpy(act, hash + 1, sizeof(act));
    char *q = strchr(act, '"'); if (q) *q = 0;
    char *body = read_body(r, 64 * 1024);
    if (!body) return soap_fault(r, 402, "Invalid Args");
    const char *b = body, *e = body + strlen(body);
    esp_err_t res = svc == 0 ? avt_action(r, act, b, e) : svc == 1 ? rc_action(r, act, b, e) : cm_action(r, act, b, e);
    free(body);
    if (svc == 0 && s_evt_task) xTaskNotifyGive(s_evt_task);
    return res;
}

/* ======================================================================================
 * SSDP: answer searches, announce the box
 * ====================================================================================== */
static const char *k_targets[] = { "upnp:rootdevice", NULL /* uuid */, ST_DEV, ST_AVT, ST_RC, ST_CM };

static int ssdp_msg(char *out, size_t n, bool reply, int i, const char *nts, const char *ip)
{
    const char *nt = i == 1 ? s_uuid : k_targets[i];
    char usn[128];
    if (i == 1) strlcpy(usn, s_uuid, sizeof(usn)); else snprintf(usn, sizeof(usn), "%s::%s", s_uuid, nt);
    const char *ver = esp_app_get_description()->version;
    if (reply)
        return snprintf(out, n, "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=1800\r\nEXT:\r\nLOCATION: http://%s/upnp/desc.xml\r\n"
                        "SERVER: ESP-IDF UPnP/1.0 Zumungo/%s\r\nST: %s\r\nUSN: %s\r\nBOOTID.UPNP.ORG: 1\r\nCONFIGID.UPNP.ORG: 1\r\nContent-Length: 0\r\n\r\n",
                        ip, ver, nt, usn);
    if (!strcmp(nts, "ssdp:byebye"))
        return snprintf(out, n, "NOTIFY * HTTP/1.1\r\nHOST: " SSDP_ADDR ":1900\r\nNT: %s\r\nNTS: ssdp:byebye\r\nUSN: %s\r\n\r\n", nt, usn);
    return snprintf(out, n, "NOTIFY * HTTP/1.1\r\nHOST: " SSDP_ADDR ":1900\r\nCACHE-CONTROL: max-age=1800\r\nLOCATION: http://%s/upnp/desc.xml\r\n"
                    "NT: %s\r\nNTS: ssdp:alive\r\nSERVER: ESP-IDF UPnP/1.0 Zumungo/%s\r\nUSN: %s\r\nBOOTID.UPNP.ORG: 1\r\nCONFIGID.UPNP.ORG: 1\r\n\r\n",
                    ip, nt, ver, usn);
}

static void ssdp_announce(int fd, const char *ip, const char *nts)
{
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(SSDP_PORT) };
    inet_aton(SSDP_ADDR, &to.sin_addr);
    char m[600];
    for (int i = 0; i < 6; i++) {
        int n = ssdp_msg(m, sizeof(m), false, i, nts, ip);
        sendto(fd, m, n, 0, (struct sockaddr *)&to, sizeof(to));
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

static int ssdp_socket(const char *ip)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(SSDP_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(fd, (struct sockaddr *)&a, sizeof(a))) { close(fd); return -1; }
    struct ip_mreq mr = { 0 };
    inet_aton(SSDP_ADDR, &mr.imr_multiaddr);
    inet_aton(ip, &mr.imr_interface);
    if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr))) ESP_LOGW(TAG, "could not join the UPnP group");
    uint8_t ttl = 2; setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    struct in_addr ifa; inet_aton(ip, &ifa); setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof(ifa));
    return fd;
}

static void ssdp_task(void *arg)
{
    char ip[16] = "", now_ip[16];
    int fd = -1;
    int64_t next_alive = 0;
    char *b = ps_malloc(1536), *m = ps_malloc(640);
    for (;;) {
        if (zc_wifi_state() != ZC_WIFI_CONNECTED) { if (fd >= 0) { close(fd); fd = -1; } vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
        my_ip(now_ip, sizeof(now_ip));
        if (fd < 0 || strcmp(ip, now_ip)) {
            if (fd >= 0) close(fd);
            strlcpy(ip, now_ip, sizeof(ip));
            fd = ssdp_socket(ip);
            if (fd < 0) { vTaskDelay(pdMS_TO_TICKS(5000)); continue; }
            ESP_LOGI(TAG, "network speaker (UPnP/DLNA) on http://%s/upnp/desc.xml (PSRAM free %u, largest %u)", ip,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
            ssdp_announce(fd, ip, "ssdp:byebye");
            next_alive = 0;
        }
        int64_t now = esp_timer_get_time();
        if (now >= next_alive) {
            ssdp_announce(fd, ip, "ssdp:alive");
            next_alive = now + (next_alive ? 600LL : 3LL) * 1000000;    /* again soon after start, then every 10 minutes */
        }
        fd_set rf; FD_ZERO(&rf); FD_SET(fd, &rf);
        struct timeval tv = { .tv_sec = 1 };
        if (select(fd + 1, &rf, NULL, NULL, &tv) <= 0) continue;
        struct sockaddr_in from; socklen_t fl = sizeof(from);
        int k = recvfrom(fd, b, 1535, 0, (struct sockaddr *)&from, &fl);
        if (k <= 0) continue;
        b[k] = 0;
        if (strncmp(b, "M-SEARCH", 8)) continue;
        char st[160] = "";
        char *p = strcasestr(b, "\nST:");
        if (p) { p += 4; while (*p == ' ') p++; size_t i = 0; while (p[i] && p[i] != '\r' && p[i] != '\n' && i < sizeof(st) - 1) { st[i] = p[i]; i++; } st[i] = 0; }
        if (!st[0]) continue;
        bool all = !strcmp(st, "ssdp:all");
        for (int i = 0; i < 6; i++) {
            const char *t = i == 1 ? s_uuid : k_targets[i];
            if (!all && strcmp(st, t)) continue;
            int n = ssdp_msg(m, 640, true, i, NULL, ip);
            sendto(fd, m, n, 0, (struct sockaddr *)&from, fl);
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
}

/* ======================================================================================
 * music-library browser (for the box page)
 * ====================================================================================== */
typedef struct { char udn[64], name[64], ctl[200]; } server_t;
static EXT_RAM_BSS_ATTR server_t s_srv[MAX_SERVERS];
static int s_nsrv;
static int64_t s_srv_at;
static SemaphoreHandle_t s_browse_lock;

static void base_of(const char *url, char *out, size_t n)           /* "http://host:port" */
{
    const char *p = strstr(url, "://");
    const char *slash = p ? strchr(p + 3, '/') : NULL;
    size_t k = slash ? (size_t)(slash - url) : strlen(url);
    if (k >= n) k = n - 1;
    memcpy(out, url, k); out[k] = 0;
}

static void server_add(const char *location)
{
    hc_t *c = ps_calloc(1, sizeof(hc_t));
    if (!c) return;
    if (!hc_open(c, "GET", location, NULL, NULL, 0, 3000) || c->status != 200) { hc_close(c); free(c); return; }
    char *x = hc_read_all(c, 128 * 1024);
    hc_close(c); free(c);
    if (!x) return;
    const char *e = x + strlen(x);
    server_t sv = { 0 };
    xml_text(x, e, "friendlyName", sv.name, sizeof(sv.name));
    xml_text(x, e, "UDN", sv.udn, sizeof(sv.udn));
    char base[160] = "";
    if (!xml_text(x, e, "URLBase", base, sizeof(base)) || !base[0]) base_of(location, base, sizeof(base));
    size_t bl = strlen(base); if (bl && base[bl - 1] == '/') base[bl - 1] = 0;
    for (const char *p = x; p < e; ) {                               /* the ContentDirectory service, in any (embedded) device */
        const char *cs, *ce, *after;
        if (!xml_find(p, e, "service", NULL, &cs, &ce, &after)) break;
        char type[96], ctl[200];
        xml_text(cs, ce, "serviceType", type, sizeof(type));
        if (strstr(type, "ContentDirectory") && xml_text(cs, ce, "controlURL", ctl, sizeof(ctl))) {
            if (!strncasecmp(ctl, "http", 4)) strlcpy(sv.ctl, ctl, sizeof(sv.ctl));
            else {
                sb_t u; sb_init(&u, 256);
                sb_str(&u, base); if (ctl[0] != '/') sb_str(&u, "/"); sb_str(&u, ctl);
                strlcpy(sv.ctl, u.b ? u.b : "", sizeof(sv.ctl));
                sb_free(&u);
            }
            break;
        }
        p = after;
    }
    free(x);
    if (!sv.ctl[0] || !sv.udn[0] || !strcmp(sv.udn, s_uuid)) return;
    for (int i = 0; i < s_nsrv; i++) if (!strcmp(s_srv[i].udn, sv.udn)) return;
    if (!sv.name[0]) strlcpy(sv.name, "Media server", sizeof(sv.name));
    if (s_nsrv < MAX_SERVERS) { s_srv[s_nsrv++] = sv; ESP_LOGI(TAG, "music library found: %s", sv.name); }
}

static void discover_servers(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return;
    char ip[16]; my_ip(ip, sizeof(ip));
    struct in_addr ifa; inet_aton(ip, &ifa); setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof(ifa));
    uint8_t ttl = 2; setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(SSDP_PORT) };
    inet_aton(SSDP_ADDR, &to.sin_addr);
    const char *q = "M-SEARCH * HTTP/1.1\r\nHOST: " SSDP_ADDR ":1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\n"
                    "ST: urn:schemas-upnp-org:device:MediaServer:1\r\nUSER-AGENT: ESP-IDF UPnP/1.1 Zumungo/1.0\r\n\r\n";
    sendto(fd, q, strlen(q), 0, (struct sockaddr *)&to, sizeof(to));
    char (*locs)[200] = ps_calloc(24, 200);
    int nl = 0;
    char *b = ps_malloc(1536);
    int64_t until = esp_timer_get_time() + 2600000;
    bool again = false;
    while (b && locs && esp_timer_get_time() < until) {
        if (!again && esp_timer_get_time() > until - 1800000) { sendto(fd, q, strlen(q), 0, (struct sockaddr *)&to, sizeof(to)); again = true; }
        fd_set rf; FD_ZERO(&rf); FD_SET(fd, &rf);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
        if (select(fd + 1, &rf, NULL, NULL, &tv) <= 0) continue;
        int k = recv(fd, b, 1535, 0);
        if (k <= 0) continue;
        b[k] = 0;
        char *p = strcasestr(b, "\nLOCATION:");
        if (!p) continue;
        p += 10; while (*p == ' ') p++;
        char loc[200]; size_t i = 0;
        while (p[i] && p[i] != '\r' && p[i] != '\n' && i < sizeof(loc) - 1) { loc[i] = p[i]; i++; }
        loc[i] = 0;
        bool dup = false;
        for (int j = 0; j < nl; j++) if (!strcmp(locs[j], loc)) dup = true;
        if (!dup && nl < 24) strlcpy(locs[nl++], loc, 200);
    }
    close(fd);
    free(b);
    s_nsrv = 0;
    for (int j = 0; j < nl; j++) server_add(locs[j]);
    free(locs);
    s_srv_at = esp_timer_get_time();
}

static const char *k_ok_mime[] = { "audio/flac", "audio/x-flac", "audio/mpeg", "audio/mp3", "audio/mp4", "audio/x-m4a", "audio/m4a",
                                   "audio/aac", "audio/aacp", "audio/wav", "audio/x-wav", "audio/wave", "audio/L16", "audio/ogg", "application/ogg", NULL };

/* one DIDL-Lite element as a JSON object for the page */
static void didl_json(sb_t *out, const char *cs, const char *ce, const char *attr, bool container, bool *first)
{
    char id[256], title[160], s2[128], art[256], tmp[24];
    xml_attr(attr, "id", id, sizeof(id));
    xml_text(cs, ce, "dc:title", title, sizeof(title));
    xml_text(cs, ce, "upnp:albumArtURI", art, sizeof(art));
    if (container) {
        xml_attr(attr, "childCount", tmp, sizeof(tmp));
        sb_str(out, *first ? "" : ","); *first = false;
        sb_str(out, "{\"t\":\"c\",\"id\":"); sb_json(out, id);
        sb_str(out, ",\"title\":"); sb_json(out, title);
        if (art[0]) { sb_str(out, ",\"art\":"); sb_json(out, art); }
        if (tmp[0]) sb_fmt(out, ",\"n\":%d", atoi(tmp));
        sb_str(out, "}");
        return;
    }
    /* an item: its playable address */
    char url[512] = "", dur[24] = "";
    for (const char *p = cs; p < ce; ) {
        const char *ra, *rs, *re, *after;
        if (!xml_find(p, ce, "res", &ra, &rs, &re, &after)) break;
        char pi[160];
        xml_attr(ra, "protocolInfo", pi, sizeof(pi));
        const char *mime = strchr(pi, ':'); mime = mime ? strchr(mime + 1, ':') : NULL;
        bool ok = false;
        if (mime) for (int i = 0; k_ok_mime[i]; i++) if (!strncasecmp(mime + 1, k_ok_mime[i], strlen(k_ok_mime[i]))) ok = true;
        if (ok && re - rs < (ptrdiff_t)sizeof(url)) {
            memcpy(url, rs, re - rs); url[re - rs] = 0; xml_unescape(url);
            xml_attr(ra, "duration", dur, sizeof(dur));
            break;
        }
        p = after;
    }
    if (!url[0]) return;                                             /* not music (or a format the box does not play) */
    sb_str(out, *first ? "" : ","); *first = false;
    sb_str(out, "{\"t\":\"i\",\"id\":"); sb_json(out, id);
    sb_str(out, ",\"title\":"); sb_json(out, title);
    if (!xml_text(cs, ce, "upnp:artist", s2, sizeof(s2))) xml_text(cs, ce, "dc:creator", s2, sizeof(s2));
    if (s2[0]) { sb_str(out, ",\"artist\":"); sb_json(out, s2); }
    if (xml_text(cs, ce, "upnp:album", s2, sizeof(s2)) && s2[0]) { sb_str(out, ",\"album\":"); sb_json(out, s2); }
    if (art[0]) { sb_str(out, ",\"art\":"); sb_json(out, art); }
    if (dur[0]) sb_fmt(out, ",\"dur\":%lu", (unsigned long)hms_to_ms(dur));
    sb_str(out, ",\"url\":"); sb_json(out, url);
    sb_str(out, "}");
}

static bool browse(const server_t *sv, const char *obj, int start, sb_t *out)
{
    sb_t req; if (!sb_init(&req, 1024)) return false;
    sb_str(&req, "<?xml version=\"1.0\" encoding=\"utf-8\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                 "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:Browse xmlns:u=\"urn:schemas-upnp-org:service:ContentDirectory:1\">"
                 "<ObjectID>");
    sb_esc(&req, obj);
    sb_fmt(&req, "</ObjectID><BrowseFlag>BrowseDirectChildren</BrowseFlag><Filter>*</Filter><StartingIndex>%d</StartingIndex>"
                 "<RequestedCount>100</RequestedCount><SortCriteria></SortCriteria></u:Browse></s:Body></s:Envelope>", start);
    hc_t *c = ps_calloc(1, sizeof(hc_t));
    bool ok = c && hc_open(c, "POST", sv->ctl, "Content-Type: text/xml; charset=\"utf-8\"\r\n"
                           "SOAPACTION: \"urn:schemas-upnp-org:service:ContentDirectory:1#Browse\"\r\n", req.b, req.n, 6000);
    sb_free(&req);
    if (!ok || c->status != 200) { ESP_LOGW(TAG, "library browse failed (%d)", c ? c->status : 0); if (c) hc_close(c); free(c); return false; }
    char *x = hc_read_all(c, 2 * 1024 * 1024);
    hc_close(c); free(c);
    if (!x) return false;
    char *didl = xml_text_dup(x, x + strlen(x), "Result");
    char num[16] = "", total[16] = "";
    xml_text(x, x + strlen(x), "NumberReturned", num, sizeof(num));
    xml_text(x, x + strlen(x), "TotalMatches", total, sizeof(total));
    free(x);
    if (!didl) return false;
    sb_fmt(out, "{\"start\":%d,\"returned\":%d,\"total\":%d,\"items\":[", start, atoi(num), atoi(total));
    bool first = true;
    const char *e = didl + strlen(didl);
    for (const char *p = didl; p < e; ) {                             /* containers and items, in the server's order */
        const char *nc = strstr(p, "<container"), *ni = strstr(p, "<item");
        if (!nc && !ni) break;
        bool cont = nc && (!ni || nc < ni);
        const char *attr, *cs, *ce, *after;
        if (!xml_find(cont ? nc : ni, e, cont ? "container" : "item", &attr, &cs, &ce, &after)) break;
        didl_json(out, cs, ce, attr, cont, &first);
        p = after;
    }
    sb_str(out, "]}");
    free(didl);
    return !out->oom;
}

static esp_err_t send_json(httpd_req_t *r, sb_t *s)
{
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, s->b, s->n);
}

/* GET /api/dlna                       -> the library servers ({"servers":[...]}); &refresh=1 looks again
   GET /api/dlna?s=<udn>&id=<obj>&start=N  -> one folder of a server */
static esp_err_t h_api_get(httpd_req_t *r)
{
    size_t ql = httpd_req_get_url_query_len(r);
    char *q = ps_malloc(ql + 1), *sv = ps_malloc(ql + 1), *id = ps_malloc(ql + 1);
    char tmp[16];
    if (!q || !sv || !id) { free(q); free(sv); free(id); return httpd_resp_send_500(r); }
    q[0] = sv[0] = id[0] = 0;
    if (ql) httpd_req_get_url_query_str(r, q, ql + 1);
    sb_t out; sb_init(&out, 16384);
    esp_err_t res;
    xSemaphoreTake(s_browse_lock, portMAX_DELAY);
    if (ql && httpd_query_key_value(q, "s", sv, ql + 1) == ESP_OK) {
        url_decode(sv);
        if (httpd_query_key_value(q, "id", id, ql + 1) != ESP_OK) strcpy(id, "0");
        url_decode(id);
        int start = httpd_query_key_value(q, "start", tmp, sizeof(tmp)) == ESP_OK ? atoi(tmp) : 0;
        const server_t *s = NULL;
        for (int i = 0; i < s_nsrv; i++) if (!strcmp(s_srv[i].udn, sv)) s = &s_srv[i];
        if (!s) { xSemaphoreGive(s_browse_lock); free(q); free(sv); free(id); sb_free(&out); httpd_resp_set_status(r, "404 Not Found"); return httpd_resp_sendstr(r, "{\"error\":\"That music library is gone. Look again.\"}"); }
        server_t copy = *s;
        bool ok = browse(&copy, id, start, &out);
        xSemaphoreGive(s_browse_lock);
        free(q); free(sv); free(id);
        if (!ok) { sb_free(&out); httpd_resp_set_status(r, "502 Bad Gateway"); return httpd_resp_sendstr(r, "{\"error\":\"The music library did not answer.\"}"); }
        res = send_json(r, &out);
        sb_free(&out);
        return res;
    }
    bool refresh = ql && httpd_query_key_value(q, "refresh", tmp, sizeof(tmp)) == ESP_OK && tmp[0] == '1';
    if (refresh || !s_srv_at || esp_timer_get_time() - s_srv_at > 300LL * 1000000) discover_servers();
    sb_str(&out, "{\"servers\":[");
    for (int i = 0; i < s_nsrv; i++) {
        if (i) sb_str(&out, ",");
        sb_str(&out, "{\"id\":"); sb_json(&out, s_srv[i].udn); sb_str(&out, ",\"name\":"); sb_json(&out, s_srv[i].name); sb_str(&out, "}");
    }
    sb_str(&out, "]}");
    xSemaphoreGive(s_browse_lock);
    free(q); free(sv); free(id);
    res = send_json(r, &out);
    sb_free(&out);
    return res;
}

/* a JSON string value: "key":"..." -> new PSRAM string (handles \" \\ \/ \uXXXX) */
static char *json_str(const char *obj, const char *end, const char *key)
{
    char k[24]; snprintf(k, sizeof(k), "\"%s\"", key);
    const char *p = obj;
    size_t kl = strlen(k);
    for (;;) {
        p = strstr(p, k);
        if (!p || p >= end) return NULL;
        const char *c = p + kl; while (*c == ' ') c++;
        if (*c == ':') { p = c + 1; break; }
        p = c;
    }
    while (*p == ' ') p++;
    if (*p != '"') return NULL;
    p++;
    sb_t s; if (!sb_init(&s, 64)) return NULL;
    for (; *p && *p != '"' && p < end; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'u' && isxdigit((unsigned char)p[1])) {
                char h[5] = { p[1], p[2], p[3], p[4], 0 }; unsigned cp = strtoul(h, NULL, 16); p += 4;
                char u[4]; int n = 0;
                if (cp < 0x80) u[n++] = cp; else if (cp < 0x800) { u[n++] = 0xC0 | (cp >> 6); u[n++] = 0x80 | (cp & 0x3F); }
                else { u[n++] = 0xE0 | (cp >> 12); u[n++] = 0x80 | ((cp >> 6) & 0x3F); u[n++] = 0x80 | (cp & 0x3F); }
                sb_add(&s, u, n);
            } else { char ch = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p; sb_add(&s, &ch, 1); }
        } else sb_add(&s, p, 1);
    }
    if (s.oom) { sb_free(&s); return NULL; }
    return s.b;
}
static long json_num(const char *obj, const char *end, const char *key)
{
    char k[24]; snprintf(k, sizeof(k), "\"%s\"", key);
    const char *p = strstr(obj, k);
    if (!p || p >= end) return 0;
    p += strlen(k); while (*p == ' ' || *p == ':') p++;
    return strtol(p, NULL, 10);
}

/* POST /api/dlna {"queue":[{"url","title","artist","album","art","dur"},...],"start":i} */
static esp_err_t h_api_post(httpd_req_t *r)
{
    char *body = read_body(r, 512 * 1024);
    if (!body) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "too big");
    const char *q = strstr(body, "\"queue\"");
    const char *arr = q ? strchr(q, '[') : NULL;
    if (!arr) { free(body); return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "queue needed"); }
    int cap = 0;
    for (const char *x = arr; *x && cap < MAX_QUEUE; x++) if (*x == '{') cap++;
    track_t *list = cap ? ps_calloc(cap, sizeof(track_t)) : NULL;
    if (cap && !list) ESP_LOGE(TAG, "no memory for a %d-song queue (PSRAM free %u, largest %u)", cap,
                               (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    int n = 0;
    const char *p = arr + 1;
    while (list && n < cap) {                                       /* objects hold no nested braces */
        const char *ob = strchr(p, '{');
        if (!ob) break;
        const char *cb = ob + 1;
        bool inq = false;
        for (; *cb; cb++) { if (*cb == '\\' && inq) { cb++; continue; } if (*cb == '"') inq = !inq; else if (!inq && *cb == '}') break; }
        if (!*cb) break;
        track_t *t = &list[n];
        t->url = json_str(ob, cb, "url");
        if (t->url && (!strncasecmp(t->url, "http://", 7) || !strncasecmp(t->url, "https://", 8))) {
            char *s;
            if ((s = json_str(ob, cb, "title"))) { strlcpy(t->title, s, sizeof(t->title)); free(s); }
            if ((s = json_str(ob, cb, "artist"))) { strlcpy(t->artist, s, sizeof(t->artist)); free(s); }
            if ((s = json_str(ob, cb, "album"))) { strlcpy(t->album, s, sizeof(t->album)); free(s); }
            if ((s = json_str(ob, cb, "art"))) { strlcpy(t->art, s, sizeof(t->art)); free(s); }
            t->dur_ms = (uint32_t)json_num(ob, cb, "dur");
            n++;
        } else { free(t->url); t->url = NULL; }
        p = cb + 1;
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
        if (*p != ',') break;                                        /* the end of the list */
        p++;
    }
    long start = json_num(body, body + strlen(body), "start");
    free(body);
    if (!n) { free(list); return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "nothing playable"); }
    cmd_t c = { .op = OP_QUEUE, .arg = (int32_t)(start >= 0 && start < n ? start : 0), .q = list, .qn = n };
    if (xQueueSend(s_cmdq, &c, pdMS_TO_TICKS(500)) != pdTRUE) {
        for (int i = 0; i < n; i++) track_clear(&list[i]);
        free(list);
        return httpd_resp_send_500(r);
    }
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_sendstr(r, "{\"ok\":true}");
}

/* ======================================================================================
 * start
 * ====================================================================================== */
static void start_task(void *arg)
{
    while (zc_web_add("/upnp/*", HTTP_GET, h_upnp_get) == ESP_ERR_INVALID_STATE) vTaskDelay(pdMS_TO_TICKS(500));
    zc_web_add("/upnp/*", HTTP_POST, h_upnp_post);
    zc_web_add("/upnp/*", HTTP_SUBSCRIBE, h_subscribe);
    zc_web_add("/upnp/*", HTTP_UNSUBSCRIBE, h_unsubscribe);
    zc_web_add("/api/dlna", HTTP_GET, h_api_get);
    zc_web_add("/api/dlna", HTTP_POST, h_api_post);
    xTaskCreatePinnedToCoreWithCaps(ssdp_task, "ssdp", 4096, NULL, 4, NULL, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    vTaskDelete(NULL);
}

esp_err_t dlna_init(uint32_t out_rate)
{
    s_out_rate = out_rate;
    s_ring.mask = RING_FRAMES - 1;                  /* the buffer itself comes with the first song */
    s_ring.head = 0; s_ring.base = RS_HIST;
    s_rx.fd = -1;
    uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_uuid, sizeof(s_uuid), "uuid:5a756d75-6e67-6f00-8000-%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    s_lock = xSemaphoreCreateMutex();
    s_sub_lock = xSemaphoreCreateMutex();
    s_browse_lock = xSemaphoreCreateMutex();
    s_cmdq = xQueueCreate(8, sizeof(cmd_t));
    audio_add_source(render);
    const uint32_t ps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    xTaskCreatePinnedToCoreWithCaps(rx_task, "dlna_rx", 16384, NULL, 5, &s_rx_task, 0, ps);
    xTaskCreatePinnedToCoreWithCaps(ctl_task, "dlna", 6144, NULL, 6, &s_ctl_task, 0, ps);
    xTaskCreatePinnedToCoreWithCaps(evt_task, "dlna_evt", 6144, NULL, 3, &s_evt_task, 0, ps);
    xTaskCreatePinnedToCoreWithCaps(start_task, "dlna_start", 3072, NULL, 3, NULL, 0, ps);
    return ESP_OK;
}
