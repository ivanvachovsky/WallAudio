#include "voice_core.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>

#define MAX_CONN 4
#define RX_MAX   16384                              /* biggest message we take: a long answer's text */
#define LISTEN_MAX_MS  20000
#define THINK_MAX_MS   45000
#define SILENT_MAX_MS  150000                       /* a server that says nothing for this long is gone */

enum { M_HELLO = 1, M_HELLO_R, M_AUTH, M_AUTH_R, M_DISC, M_DISC_R, M_PING, M_PING_R, M_INFO, M_INFO_R, M_LIST = 11, M_LIST_DONE = 19,
       M_GETTIME = 36, M_VA_SUB = 89, M_VA_REQ, M_VA_RESP, M_VA_EVENT, M_VA_AUDIO = 106, M_ANNOUNCE = 119, M_ANNOUNCE_DONE,
       M_VA_CFG, M_VA_CFG_R, M_NOISE_KEY = 124, M_NOISE_KEY_R };
enum { EV_ERROR, EV_RUN_START, EV_RUN_END, EV_STT_START, EV_STT_END, EV_INTENT_START, EV_INTENT_END, EV_TTS_START, EV_TTS_END,
       EV_VAD_START = 11, EV_VAD_END, EV_STREAM_START = 98, EV_STREAM_END };
#define FEATURES (1 | 2 | 4)                        /* voice assistant, speaker, sound over this connection */

typedef struct { int fd; uint8_t *rx; int n; int64_t seen; bool voice; } conn_t;
static vc_platform_t P;
/* working buffers in one piece (on the box: large blocks go to the external memory) */
typedef struct { uint8_t msg[1400], out[640], mic_msg[1100]; int16_t mic[512], say[2048]; char text[512]; } work_t;
static work_t *W;
static int s_listen = -1;
static conn_t s_c[MAX_CONN];
static volatile bool s_ask_talk, s_ask_stop;
static char s_phrase[48];                           /* how this conversation was started; empty = by hand */
static vc_status_t s_st;
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static int64_t s_since;                             /* when the current state began */
static bool s_streaming, s_streamed, s_run_ended, s_mic;
static int64_t s_quiet_at;

/* a text cut short must not end in half a letter (UTF-8) */
static void whole_letters(char *t)
{
    size_t n = strlen(t), k = n;
    while (k && n - k < 3 && ((uint8_t)t[k - 1] & 0xC0) == 0x80) k--;
    if (!k || (uint8_t)t[k - 1] < 0xC0) return;
    uint8_t lead = t[k - 1];
    size_t want = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
    if (n - (k - 1) < want) t[k - 1] = 0;
}

static void lg(const char *f, const char *a) { char b[200]; snprintf(b, sizeof(b), f, a); whole_letters(b); P.log(b); }

/* ---------- writing messages ---------- */
typedef struct { uint8_t *b; int n, max; } pb_t;
static void raw(pb_t *p, const void *d, int n) { if (p->n + n <= p->max) { memcpy(p->b + p->n, d, n); p->n += n; } }
static void var(pb_t *p, uint32_t v) { uint8_t t[5]; int n = 0; do { t[n] = v & 0x7f; v >>= 7; if (v) t[n] |= 0x80; n++; } while (v); raw(p, t, n); }
static void f_num(pb_t *p, int id, uint32_t v) { if (v) { var(p, id << 3); var(p, v); } }
static void f_bytes(pb_t *p, int id, const void *d, int n) { if (n) { var(p, id << 3 | 2); var(p, n); raw(p, d, n); } }
static void f_str(pb_t *p, int id, const char *s) { f_bytes(p, id, s, strlen(s)); }

static void drop(conn_t *c, const char *why);

static bool put(conn_t *c, const uint8_t *d, int n)
{
    while (n > 0) {
        int k = send(c->fd, d, n, MSG_NOSIGNAL);
        if (k > 0) { d += k; n -= k; continue; }
        if (k < 0 && errno == EINTR) continue;
        return false;                               /* SO_SNDTIMEO passed or the line is dead */
    }
    return true;
}
static void msg(conn_t *c, int type, const pb_t *body)
{
    if (c->fd < 0) return;
    pb_t p = { W->msg, 0, sizeof(W->msg) };
    const int n = body ? body->n : 0;
    uint8_t zero = 0; raw(&p, &zero, 1); var(&p, n); var(&p, type);
    if (p.n + n > p.max) return;
    if (n) raw(&p, body->b, n);
    if (!put(c, p.b, p.n)) drop(c, "cannot send");
}

/* ---------- state ---------- */
static void set_state(vc_state_t s)
{
    if (s_st.state != s) { pthread_mutex_lock(&s_mx); s_st.state = s; pthread_mutex_unlock(&s_mx); s_since = P.now_ms(); P.state(s); }
}
static void set_text(char *dst, size_t max, const char *s)
{
    pthread_mutex_lock(&s_mx);
    size_t k = strlen(s); if (k > max - 1) k = max - 1;
    memcpy(dst, s, k); dst[k] = 0;
    whole_letters(dst);
    pthread_mutex_unlock(&s_mx);
}
static void mic(bool on) { if (s_mic != on) { s_mic = on; P.mic(on); } }
static conn_t *voice_conn(void) { for (int i = 0; i < MAX_CONN; i++) if (s_c[i].fd >= 0 && s_c[i].voice) return &s_c[i]; return NULL; }
static void hub_flag(void) { bool h = voice_conn() != NULL; pthread_mutex_lock(&s_mx); s_st.hub = h; pthread_mutex_unlock(&s_mx); }

static void fail(const char *text)
{
    mic(false); P.say_stop();
    set_text(s_st.error, sizeof(s_st.error), text);
    lg("voice: %s", text);
    set_state(VC_ERROR);
}
static void request(conn_t *c, bool start)
{
    uint8_t b[80]; pb_t p = { b, 0, sizeof(b) };
    f_num(&p, 1, start);                            /* the wake word, if any, was heard here: straight to speech recognition */
    /* with the phrase the server can see that another satellite heard the same call, and let only one answer */
    if (start) f_str(&p, 5, s_phrase);
    msg(c, M_VA_REQ, &p);
}
static void begin(void)
{
    conn_t *c = voice_conn();
    set_text(s_st.heard, sizeof(s_st.heard), ""); set_text(s_st.answer, sizeof(s_st.answer), ""); set_text(s_st.error, sizeof(s_st.error), "");
    if (!c) { fail("The Hub is not connected to this box."); return; }
    if (s_st.state != VC_IDLE && s_st.state != VC_ERROR) { P.say_stop(); mic(false); }
    s_streaming = s_streamed = s_run_ended = false; s_quiet_at = 0;
    request(c, true);
    if (c->fd < 0) { fail("Lost the connection to the Hub."); return; }
    mic(true);
    set_state(VC_LISTENING);
}
static void finish(void)                            /* the answer has been heard */
{
    conn_t *c = voice_conn();
    if (c && s_streamed) { uint8_t b[4]; pb_t p = { b, 0, sizeof(b) }; f_num(&p, 1, 1); msg(c, M_ANNOUNCE_DONE, &p); }
    set_state(VC_IDLE);
}
static void drop(conn_t *c, const char *why)
{
    if (c->fd < 0) return;
    bool v = c->voice;
    close(c->fd); c->fd = -1; c->voice = false; free(c->rx); c->rx = NULL;
    lg("voice: server connection closed (%s)", why);
    hub_flag();
    if (v && (s_st.state == VC_LISTENING || s_st.state == VC_THINKING || (s_st.state == VC_SPEAKING && s_streaming))) fail("Lost the connection to the Hub.");
}

/* ---------- reading messages ---------- */
typedef struct { const uint8_t *p, *e; } rd_t;
static bool r_var(rd_t *r, uint32_t *v)
{
    uint64_t x = 0;
    for (int s = 0; s < 64 && r->p < r->e; s += 7) { uint8_t b = *r->p++; x |= (uint64_t)(b & 0x7f) << s; if (!(b & 0x80)) { *v = (uint32_t)x; return true; } }
    return false;
}
/* next field: number, or bytes in *d,*n */
static bool r_field(rd_t *r, int *id, uint32_t *num, const uint8_t **d, int *n)
{
    uint32_t k, l;
    *d = NULL; *n = 0; *num = 0;
    if (r->p >= r->e || !r_var(r, &k)) return false;
    *id = k >> 3;
    switch (k & 7) {
    case 0: return r_var(r, num);
    case 1: if (r->e - r->p < 8) return false; r->p += 8; return true;
    case 5: if (r->e - r->p < 4) return false; r->p += 4; return true;
    case 2: if (!r_var(r, &l) || l > (uint32_t)(r->e - r->p)) return false; *d = r->p; *n = l; r->p += l; return true;
    default: return false;
    }
}
/* value of one entry in an event's list of name / value pairs */
static void ev_text(const uint8_t *b, int n, const char *name, char *out, size_t max)
{
    rd_t r = { b, b + n }; int id, l; uint32_t v; const uint8_t *d;
    out[0] = 0;
    while (r_field(&r, &id, &v, &d, &l)) {
        if (id != 2 || !d) continue;
        rd_t q = { d, d + l }; int i2, l2; const uint8_t *d2; bool hit = false;
        while (r_field(&q, &i2, &v, &d2, &l2)) {
            if (i2 == 1 && d2) hit = (size_t)l2 == strlen(name) && !memcmp(d2, name, l2);
            if (i2 == 2 && d2 && hit) { size_t k = (size_t)l2 < max - 1 ? (size_t)l2 : max - 1; memcpy(out, d2, k); out[k] = 0; whole_letters(out); return; }
        }
    }
}

static void event(const uint8_t *b, int n)
{
    rd_t r = { b, b + n }; int id, l, type = EV_ERROR; uint32_t v; const uint8_t *d;
    while (r_field(&r, &id, &v, &d, &l)) if (id == 1) type = v;
    if (s_st.state == VC_IDLE || s_st.state == VC_ERROR) return;             /* late words from an ended conversation */
    char *t = W->text; const size_t tn = sizeof(W->text);
    switch (type) {
    case EV_ERROR: {
        char code[48], m[120];
        ev_text(b, n, "code", code, sizeof(code)); ev_text(b, n, "message", m, sizeof(m));
        if (!strcmp(code, "duplicate_wake_up_detected")) { mic(false); P.log("voice: another satellite answers"); set_state(VC_IDLE); }
        else if (!strcmp(code, "stt-no-text-recognized")) fail("No words were understood.");
        else { char e[180]; snprintf(e, sizeof(e), "The Hub says: %s", m[0] ? m : code); fail(e); }
        break;
    }
    case EV_VAD_END: mic(false); if (s_st.state == VC_LISTENING) set_state(VC_THINKING); break;
    case EV_STT_END:
        mic(false); ev_text(b, n, "text", t, tn); set_text(s_st.heard, sizeof(s_st.heard), t);
        if (s_st.state == VC_LISTENING) set_state(VC_THINKING);
        break;
    case EV_TTS_START: ev_text(b, n, "text", t, tn); set_text(s_st.answer, sizeof(s_st.answer), t); break;
    case EV_STREAM_START: mic(false); s_streaming = s_streamed = true; set_state(VC_SPEAKING); break;
    case EV_STREAM_END: s_streaming = false; break;
    case EV_RUN_END: mic(false); s_run_ended = true; if (!s_streamed) s_quiet_at = P.now_ms() + 3000; break;
    default: break;
    }
}

static void handle(conn_t *c, int type, const uint8_t *b, int n)
{
    pb_t p = { W->out, 0, sizeof(W->out) };
    rd_t r = { b, b + n }; int id, l; uint32_t v; const uint8_t *d;
    switch (type) {
    case M_HELLO:
        while (r_field(&r, &id, &v, &d, &l)) if (id == 1 && d) { char who[64]; snprintf(who, sizeof(who), "%.*s", l < 60 ? l : 60, (const char *)d); lg("voice: %s connected", who); }
        f_num(&p, 1, 1); f_num(&p, 2, 10);
        { char t[90]; snprintf(t, sizeof(t), "%s %s", P.product, P.version); f_str(&p, 3, t); }
        f_str(&p, 4, P.name);
        msg(c, M_HELLO_R, &p); break;
    case M_AUTH: msg(c, M_AUTH_R, NULL); break;                 /* empty = accepted */
    case M_DISC: msg(c, M_DISC_R, NULL); drop(c, "server said goodbye"); break;
    case M_PING: msg(c, M_PING_R, NULL); break;
    case M_INFO: {
        char t[64]; snprintf(t, sizeof(t), "Zumungo.%s", P.product);
        f_str(&p, 2, P.name); f_str(&p, 3, P.mac); f_str(&p, 4, "2025.12.0");   /* API level we follow */
        f_str(&p, 6, P.product); f_str(&p, 8, t); f_str(&p, 9, P.version); f_num(&p, 10, 80);
        f_str(&p, 12, "Zumungo"); f_str(&p, 13, P.friendly); f_num(&p, 17, FEATURES);
        msg(c, M_INFO_R, &p); break;
    }
    case M_LIST: msg(c, M_LIST_DONE, NULL); break;              /* everything else is already there over MQTT */
    case M_GETTIME: break;
    case M_VA_SUB: {
        bool on = false;
        while (r_field(&r, &id, &v, &d, &l)) if (id == 1) on = v;
        if (on) for (int i = 0; i < MAX_CONN; i++) s_c[i].voice = false;       /* the newest server gets the voice */
        c->voice = on; hub_flag();
        lg("voice: assistant %s", on ? "ready" : "gone");
        break;
    }
    case M_VA_RESP: {
        bool err = false;
        while (r_field(&r, &id, &v, &d, &l)) if (id == 2) err = v;
        if (err && c->voice && s_st.state == VC_LISTENING) fail("The Hub could not start the assistant.");
        break;
    }
    case M_VA_EVENT: if (c->voice) event(b, n); break;
    case M_VA_AUDIO:
        if (c->voice && s_streaming) while (r_field(&r, &id, &v, &d, &l)) if (id == 1 && d) {
            int16_t *s = W->say;
            for (int k = 0; k < l / 2;) { int m = l / 2 - k; if (m > 2048) m = 2048; memcpy(s, d + 2 * k, m * 2); P.say(s, m); k += m; }
        }
        break;
    case M_ANNOUNCE: msg(c, M_ANNOUNCE_DONE, NULL); break;      /* not offered */
    case M_VA_CFG: msg(c, M_VA_CFG_R, NULL); break;             /* no wake words yet */
    case M_NOISE_KEY: msg(c, M_NOISE_KEY_R, NULL); break;       /* not offered */
    default: break;
    }
}

static void receive(conn_t *c)
{
    int k = recv(c->fd, c->rx + c->n, RX_MAX - c->n, 0);
    if (k == 0) { drop(c, "closed by the server"); return; }
    if (k < 0) { if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) drop(c, "line lost"); return; }
    c->n += k; c->seen = P.now_ms();
    int at = 0;
    while (c->fd >= 0 && at < c->n) {
        rd_t r = { c->rx + at, c->rx + c->n };
        if (*r.p == 1) {
            /* the server tries encryption: answer in the plain form, so that it knows to come back without it */
            static const uint8_t plain[] = { 0, 0, M_PING }; put(c, plain, sizeof(plain)); drop(c, "encryption asked"); return;
        }
        if (*r.p != 0) { drop(c, "not the assistant's protocol"); return; }
        r.p++;
        uint32_t len, type;
        if (!r_var(&r, &len) || !r_var(&r, &type)) { if (c->n - at > 12) drop(c, "bad message"); break; }
        if (len > RX_MAX - 16) { drop(c, "message too long"); return; }
        if (r.e - r.p < (int)len) break;
        const uint8_t *body = r.p;
        at = (int)(body - c->rx) + len;
        handle(c, type, body, len);
    }
    if (c->fd >= 0 && at) { memmove(c->rx, c->rx + at, c->n - at); c->n -= at; }
}

bool vc_start(const vc_platform_t *p, int port)
{
    P = *p;
    if (!W && !(W = malloc(sizeof(*W)))) return false;
    for (int i = 0; i < MAX_CONN; i++) s_c[i].fd = -1;
    s_listen = socket(AF_INET, SOCK_STREAM, 0);
    if (s_listen < 0) return false;
    int one = 1; setsockopt(s_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(s_listen, (struct sockaddr *)&a, sizeof(a)) || listen(s_listen, 2)) { close(s_listen); s_listen = -1; return false; }
    fcntl(s_listen, F_SETFL, fcntl(s_listen, F_GETFL, 0) | O_NONBLOCK);
    return true;
}

static void accept_one(void)
{
    int fd = accept(s_listen, NULL, NULL);
    if (fd < 0) return;
    conn_t *c = NULL;
    for (int i = 0; i < MAX_CONN; i++) if (s_c[i].fd < 0) { c = &s_c[i]; break; }
    uint8_t *rx = c ? malloc(RX_MAX) : NULL;
    if (!rx) { close(fd); return; }
    int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv = { 2, 0 }; setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct timeval tr = { 0, 20000 }; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tr, sizeof(tr));
    c->fd = fd; c->rx = rx; c->n = 0; c->voice = false; c->seen = P.now_ms();
}

void vc_loop(int wait_ms)
{
    fd_set f; FD_ZERO(&f); FD_SET(s_listen, &f); int mx = s_listen;
    for (int i = 0; i < MAX_CONN; i++) if (s_c[i].fd >= 0) { FD_SET(s_c[i].fd, &f); if (s_c[i].fd > mx) mx = s_c[i].fd; }
    struct timeval tv = { 0, (s_st.state == VC_IDLE || s_st.state == VC_ERROR ? wait_ms : 10) * 1000 };
    if (select(mx + 1, &f, NULL, NULL, &tv) > 0) {
        for (int i = 0; i < MAX_CONN; i++) if (s_c[i].fd >= 0 && FD_ISSET(s_c[i].fd, &f)) receive(&s_c[i]);
        if (FD_ISSET(s_listen, &f)) accept_one();
    }
    const int64_t now = P.now_ms();
    for (int i = 0; i < MAX_CONN; i++) if (s_c[i].fd >= 0 && now - s_c[i].seen > SILENT_MAX_MS) drop(&s_c[i], "silent");

    if (s_ask_stop) {
        s_ask_stop = s_ask_talk = false;
        if (s_st.state != VC_IDLE && s_st.state != VC_ERROR) {
            conn_t *c = voice_conn(); if (c) request(c, false);
            mic(false); P.say_stop(); finish();
        }
    }
    if (s_ask_talk) { s_ask_talk = false; begin(); }

    switch (s_st.state) {
    case VC_LISTENING: {
        int16_t *pcm = W->mic; int n;
        conn_t *c = voice_conn();
        for (int k = 0; k < 8 && c && c->fd >= 0 && s_mic && (n = P.mic_read(pcm, 512)) > 0; k++) {
            pb_t p = { W->mic_msg, 0, sizeof(W->mic_msg) }; f_bytes(&p, 1, pcm, n * 2); msg(c, M_VA_AUDIO, &p);
        }
        if (s_st.state == VC_LISTENING && now - s_since > LISTEN_MAX_MS) {
            conn_t *q = voice_conn(); if (q) request(q, false);
            fail("Nobody spoke, or the end of the sentence was not heard.");
        }
        break;
    }
    case VC_THINKING:
        if (s_quiet_at && now > s_quiet_at) finish();            /* done, with nothing to say */
        else if (now - s_since > THINK_MAX_MS) fail("The Hub did not answer in time.");
        break;
    case VC_SPEAKING: if (!s_streaming && P.say_left() <= 0) finish(); break;
    default: break;
    }
}

void vc_talk(void) { s_phrase[0] = 0; s_ask_talk = true; }
void vc_wake(const char *phrase) { size_t n = strlen(phrase); if (n > sizeof(s_phrase) - 1) n = sizeof(s_phrase) - 1; memcpy(s_phrase, phrase, n); s_phrase[n] = 0; s_ask_talk = true; }
void vc_stop(void) { s_ask_stop = true; }
void vc_get(vc_status_t *o) { pthread_mutex_lock(&s_mx); *o = s_st; pthread_mutex_unlock(&s_mx); }
