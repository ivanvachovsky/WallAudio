/* HLK-LD2410B presence radar, serial protocol V1.04 to V1.07 (cross-checked with the ESPHome driver).
     report   F4 F3 F2 F1 | length | type (1 detail, 2 plain) AA state ... 55 00 | F8 F7 F6 F5
     command  FD FC FB FA | length | command, values                             | 04 03 02 01
     answer   the same with 01 in the command's high byte, then 0 0 = done
   Commands are taken only between "open" (FF) and "close" (FE); there are no reports in between. */
#include <string.h>
#include "radar_core.h"

static uint16_t u16(const uint8_t *p) { return p[0] | p[1] << 8; }

static void report(rc_t *r, const uint8_t *p, int len)
{
    if (len < 13 || p[1] != 0xAA || (p[0] != 1 && p[0] != 2)) { r->bad++; return; }
    if (p[2] < 4) { r->target = p[2]; } else r->learn = p[2];           /* 4..6: it is learning the empty room */
    r->move_cm = u16(p + 3);  r->move_e = p[5];
    r->still_cm = u16(p + 6); r->still_e = p[8];
    r->detect_cm = u16(p + 9);
    r->live = p[0] == 1 && len >= 13 + 2 * RC_GATES && p[11] == RC_GATES - 1 && p[12] == RC_GATES - 1;
    if (r->live) { memcpy(r->lm, p + 13, RC_GATES); memcpy(r->ls, p + 13 + RC_GATES, RC_GATES); }
    r->frames++; r->got = true; r->last = r->now();
}
static void answer(rc_t *r, const uint8_t *p, int len)
{
    if (len < 4 || p[1] != 1) { r->bad++; return; }
    r->ack_cmd = p[0];
    r->an = len - 2 < (int)sizeof(r->a) ? len - 2 : (int)sizeof(r->a);
    memcpy(r->a, p + 2, r->an);
    r->ack = true;
}

void rc_pump(rc_t *r, int ms)
{
    static const uint8_t RH[4] = { 0xF4, 0xF3, 0xF2, 0xF1 }, RF[4] = { 0xF8, 0xF7, 0xF6, 0xF5 };
    static const uint8_t AH[4] = { 0xFD, 0xFC, 0xFB, 0xFA }, AF[4] = { 0x04, 0x03, 0x02, 0x01 };
    int k = r->read(r->buf + r->n, sizeof(r->buf) - r->n, ms);
    if (k > 0) r->n += k;
    int i = 0;
    while (r->n - i >= 6) {
        const uint8_t *b = r->buf + i;
        const bool rep = !memcmp(b, RH, 4), ans = !rep && !memcmp(b, AH, 4);
        if (!rep && !ans) { i++; continue; }
        const int len = u16(b + 4);
        if (len > 100) { i++; r->bad++; continue; }
        if (r->n - i < 6 + len + 4) break;                              /* wait for the rest */
        if (memcmp(b + 6 + len, rep ? RF : AF, 4)) r->bad++;
        else if (rep) report(r, b + 6, len);
        else answer(r, b + 6, len);
        i += 6 + len + 4;
    }
    if (i > 0) { memmove(r->buf, r->buf + i, r->n - i); r->n -= i; }
    if (r->n == sizeof(r->buf)) r->n = 0;
}

static bool cmd(rc_t *r, uint8_t c, const void *val, int vn)
{
    uint8_t f[40] = { 0xFD, 0xFC, 0xFB, 0xFA, (uint8_t)(vn + 2), 0, c, 0 };
    if (vn) memcpy(f + 8, val, vn);
    static const uint8_t end[4] = { 0x04, 0x03, 0x02, 0x01 };
    memcpy(f + 8 + vn, end, 4);
    for (int t = 0; t < 3; t++) {
        r->ack = false;
        r->write(f, 12 + vn);
        const int64_t until = r->now() + 400;
        while (r->now() < until) {
            rc_pump(r, 20);
            if (r->ack) { if (r->ack_cmd == c) return r->an >= 2 && !u16(r->a); r->ack = false; }
        }
    }
    return false;
}
static bool open_(rc_t *r) { const uint8_t v[2] = { 1, 0 }; return cmd(r, 0xFF, v, 2); }
static bool close_(rc_t *r) { return cmd(r, 0xFE, 0, 0); }

static bool read_cfg(rc_t *r)
{
    rc_cfg_t c = { .fine = -1, .bt = -1 };
    if (!cmd(r, 0x61, 0, 0) || r->an < 2 + 4 + 2 * RC_GATES + 2 || r->a[2] != 0xAA || r->a[3] != RC_GATES - 1) return false;
    const uint8_t *a = r->a + 2;
    c.move_gate = a[2]; c.still_gate = a[3];
    memcpy(c.move, a + 4, RC_GATES); memcpy(c.still, a + 4 + RC_GATES, RC_GATES);
    c.empty_s = u16(a + 4 + 2 * RC_GATES);
    if (cmd(r, 0xA0, 0, 0) && r->an >= 10) {
        c.minor = r->a[4]; c.major = r->a[5];
        c.build = (uint32_t)r->a[9] << 24 | r->a[8] << 16 | r->a[7] << 8 | r->a[6];
    }
    if (cmd(r, 0xAB, 0, 0) && r->an >= 4) c.fine = r->a[2] == 1;
    const uint8_t one[2] = { 1, 0 };
    static const uint8_t off[6] = { 0x08, 0x05, 0x04, 0x03, 0x02, 0x01 };   /* the address it gives while Bluetooth is off */
    if (cmd(r, 0xA5, one, 2) && r->an >= 8) c.bt = memcmp(r->a + 2, off, 6) != 0;
    c.known = true;
    r->cfg = c;
    return true;
}

static void put32(uint8_t *p, uint8_t word, uint32_t v)
{
    p[0] = word; p[1] = 0; p[2] = v; p[3] = v >> 8; p[4] = v >> 16; p[5] = v >> 24;
}

const char *rc_apply(rc_t *r, const rc_want_t *w)
{
    static const char *silent = "The presence sensor does not answer", *refused = "The presence sensor did not take the setting";
    const char *err = NULL;
    bool restart = false;
    if (!open_(r)) return silent;
    if (!r->cfg.known && !read_cfg(r)) { close_(r); return silent; }
    uint8_t v[18];
    if (w->what & RC_FACTORY) { if (cmd(r, 0xA2, 0, 0)) restart = true; else err = refused; }
    if (w->what & RC_GATE) {
        put32(v, 0, w->move_gate); put32(v + 6, 1, w->still_gate); put32(v + 12, 2, w->empty_s);
        if (cmd(r, 0x60, v, 18)) restart = true; else err = refused;
    }
    if (w->what & RC_SENS)
        for (int g = 0; g < RC_GATES; g++) {
            if (!(w->sens_mask >> g & 1)) continue;
            put32(v, 0, g); put32(v + 6, 1, w->move[g]); put32(v + 12, 2, w->still[g]);
            if (!cmd(r, 0x64, v, 18)) err = refused;
        }
    if (w->what & RC_STEP) { const uint8_t s[2] = { w->fine, 0 }; if (cmd(r, 0xAA, s, 2)) restart = true; else err = refused; }
    if (w->what & RC_BT) { const uint8_t s[2] = { w->bt, 0 }; if (cmd(r, 0xA4, s, 2)) restart = true; else err = refused; }
    if (restart) {
        cmd(r, 0xA3, 0, 0);
        r->detail = false;
        const int64_t until = r->now() + 1500;
        while (r->now() < until) rc_pump(r, 50);
        int t = 0;
        while (t < 4 && !open_(r)) t++;
        if (t == 4) return "The presence sensor did not come back after its restart";
    }
    if (!read_cfg(r)) err = err ? err : silent;
    else if (!err) {                                                    /* believe only what it says itself */
        const rc_cfg_t *c = &r->cfg;
        if ((w->what & RC_GATE) && (c->move_gate != w->move_gate || c->still_gate != w->still_gate || c->empty_s != w->empty_s)) err = refused;
        if (w->what & RC_SENS)
            for (int g = 0; g < RC_GATES; g++)
                if (w->sens_mask >> g & 1 && (c->move[g] != w->move[g] || (g > 1 && c->still[g] != w->still[g]))) err = refused;
        if ((w->what & RC_STEP) && c->fine != w->fine) err = refused;
        if ((w->what & RC_BT) && c->bt >= 0 && c->bt != w->bt) err = refused;
    }
    if (w->what & RC_LEARN) {
        const uint8_t s[2] = { 10, 0 };                                 /* it waits 10 s, then measures for 10 s */
        r->learn = 0;
        if (!rc_can_learn(&r->cfg) || !cmd(r, 0x0B, s, 2)) err = "This presence sensor cannot learn the empty room";
    }
    close_(r);
    return err;
}

bool rc_detail(rc_t *r, bool on)
{
    if (!open_(r)) return false;
    const bool ok = cmd(r, on ? 0x62 : 0x63, 0, 0);
    if (ok) { r->detail = on; if (!on) r->live = false; }
    close_(r);
    return ok;
}
bool rc_can_learn(const rc_cfg_t *c) { return c->major > 2 || (c->major == 2 && c->minor >= 0x44); }
int rc_learn_poll(rc_t *r)
{
    if (!open_(r)) return -1;
    const bool ok = cmd(r, 0x1B, 0, 0) && r->an >= 3;
    const int s = ok ? r->a[2] : -1;
    close_(r);
    return s;
}
