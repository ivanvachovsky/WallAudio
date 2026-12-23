#pragma once
/* Talking to the home server's assistant. The box is the server: Home Assistant connects to it (TCP 6053) and speaks the
   ESPHome native API, the same as other voice satellites. One conversation at a time.
   No ESP-IDF here: tests/voice_host.c runs this on a computer against the server's own client library. */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef enum { VC_IDLE, VC_LISTENING, VC_THINKING, VC_SPEAKING, VC_ERROR } vc_state_t;

typedef struct {
    char name[48], friendly[64], mac[18], version[24], product[32];   /* mac "84:C7:..." upper case */
    int64_t (*now_ms)(void);
    void (*log)(const char *line);
    void (*mic)(bool on);                          /* start / stop delivering microphone sound */
    int  (*mic_read)(int16_t *mono, int max);      /* 16 kHz; does not wait; returns samples */
    void (*say)(const int16_t *mono, int n);       /* answer, 16 kHz */
    int  (*say_left)(void);                        /* samples not heard yet */
    void (*say_stop)(void);
    void (*state)(vc_state_t s);                   /* on every change */
} vc_platform_t;

typedef struct {
    vc_state_t state;
    bool hub;                                      /* a server is connected and wants our voice */
    char heard[256], answer[512], error[160];      /* last conversation */
} vc_status_t;

bool vc_start(const vc_platform_t *p, int port);   /* false: port taken */
void vc_loop(int wait_ms);                         /* call for ever from one task */
/* from any task */
void vc_talk(void);
void vc_wake(const char *phrase);                  /* the same, started by a wake word */
void vc_stop(void);
void vc_get(vc_status_t *o);
