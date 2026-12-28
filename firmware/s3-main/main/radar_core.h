/* HLK-LD2410B presence radar: its serial language, without any hardware in it (tests/radar_test.c runs it on a PC).
   Everything the box can set is kept by the sensor itself, also without power: the box never writes flash for it. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
#define RC_GATES 9                                     /* distance steps 0..8, each 0.75 m or 0.2 m */

typedef struct {
    bool     known;
    uint8_t  move_gate, still_gate;                    /* reach: the last step that counts, 2..8 */
    uint8_t  move[RC_GATES], still[RC_GATES];          /* 0..100: the echo must be stronger than this; still: steps 2..8 */
    uint16_t empty_s;                                  /* nobody for this long = empty */
    int8_t   fine;                                     /* 1: steps of 0.2 m, 0: 0.75 m, -1: this sensor cannot tell */
    int8_t   bt;                                       /* the sensor's own Bluetooth; -1 unknown */
    uint8_t  major, minor;  uint32_t build;            /* shown as major.minor(hex) */
} rc_cfg_t;

enum { RC_GATE = 1, RC_SENS = 2, RC_STEP = 4, RC_BT = 8, RC_FACTORY = 16, RC_LEARN = 32, RC_READ = 64 };
typedef struct {
    uint32_t what;
    uint8_t  move_gate, still_gate;  uint16_t empty_s;
    uint16_t sens_mask;  uint8_t move[RC_GATES], still[RC_GATES];
    bool     fine, bt;
} rc_want_t;

typedef struct {
    int     (*read)(uint8_t *b, int max, int ms);
    void    (*write)(const uint8_t *b, int n);
    int64_t (*now)(void);                              /* ms */
    uint8_t  buf[128];  int n;
    /* reports, ten a second */
    bool     got;  int64_t last;  uint32_t frames, bad;
    uint8_t  target;                                   /* 0 nobody, 1 moving, 2 still, 3 both */
    uint8_t  learn;                                    /* 4 measuring, 5 done, 6 failed (while it learns the empty room) */
    uint16_t move_cm, still_cm, detect_cm;  uint8_t move_e, still_e;
    bool     live;  uint8_t lm[RC_GATES], ls[RC_GATES];   /* strength per step, only in detail mode */
    /* answers */
    bool     ack;  uint8_t ack_cmd;  uint8_t a[40];  int an;
    bool     detail;                                   /* detail mode is on */
    rc_cfg_t cfg;
} rc_t;

void        rc_pump(rc_t *r, int ms);                  /* takes in whatever arrives within ms */
const char *rc_apply(rc_t *r, const rc_want_t *w);     /* NULL = done and read back; otherwise what went wrong */
bool        rc_detail(rc_t *r, bool on);
bool        rc_can_learn(const rc_cfg_t *c);
int         rc_learn_poll(rc_t *r);                    /* -1 no answer, 0 idle, 1 running, 2 finished */
#ifdef __cplusplus
}
#endif
