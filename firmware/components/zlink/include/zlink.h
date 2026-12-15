/*
 * zlink — message link between the ESP32-S3 (main) and the classic ESP32 (Bluetooth receiver).
 *
 * Wire format (UART, 921600 8N1):  COBS( type | len | payload[len] | crc16_lo | crc16_hi ) 0x00
 *   - CRC-16/CCITT-FALSE over type, len and payload.
 *   - A frame that fails COBS decoding, length or CRC checks is dropped silently, so ROM boot
 *     messages and line noise can never be misread as a command.
 * Shared by both firmwares; this file is the single definition of every message.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZLINK_BAUD        921600
#define ZLINK_MAX_PAYLOAD 200
#define ZLINK_MAX_FRAME   (2 + ZLINK_MAX_PAYLOAD + 2)            /* raw frame before COBS */
#define ZLINK_MAX_WIRE    (ZLINK_MAX_FRAME + ZLINK_MAX_FRAME / 254 + 2)

/* ---- S3 -> Bluetooth ESP32 ---- */
enum {
    ZL_HELLO_REQ = 0x01,   /* no payload: reply with ZL_HELLO */
    ZL_SET_NAME  = 0x02,   /* utf-8 name, e.g. "Zumungo Kitchen" */
    ZL_SET_RATE  = 0x03,   /* u32 LE: I2S rate the S3 is clocking (48000 or 96000) */
    ZL_PAIR      = 0x04,   /* u16 LE: seconds discoverable; 0 = stop now */
    ZL_CMD       = 0x05,   /* u8 command, see zl_cmd_t */
    ZL_SET_VOL   = 0x06,   /* u8 0..127 (AVRCP absolute volume) */
};

typedef enum {
    ZL_CMD_PLAY = 1, ZL_CMD_PAUSE, ZL_CMD_NEXT, ZL_CMD_PREV,
    ZL_CMD_FORGET_ALL, ZL_CMD_SLEEP, ZL_CMD_WAKE, ZL_CMD_DISCONNECT,
} zl_cmd_t;

/* ---- Bluetooth ESP32 -> S3 ---- */
enum {
    ZL_HELLO = 0x81,       /* char version[32] (app version string) */
    ZL_STATE = 0x82,       /* u8 zl_state_t */
    ZL_PEER  = 0x83,       /* utf-8 phone name ("" when none) */
    ZL_AUDIO = 0x84,       /* u8 streaming(0/1), u32 LE source rate */
    ZL_VOL   = 0x85,       /* u8 0..127 set on the phone */
    ZL_META  = 0x86,       /* u8 zl_meta_t, utf-8 text */
    ZL_LOG   = 0x87,       /* utf-8 log line (the BT chip has no console of its own) */
    ZL_STATS = 0x88,       /* zl_stats_t */
};

typedef enum { ZL_ST_IDLE = 0, ZL_ST_PAIRING, ZL_ST_CONNECTED, ZL_ST_STREAMING, ZL_ST_ASLEEP } zl_state_t;
typedef enum {
    ZL_META_TITLE = 1, ZL_META_ARTIST, ZL_META_ALBUM,
    ZL_META_DURATION,      /* text: track length in ms, as the phone gives it */
    ZL_META_POS,           /* u32 LE: position in ms, sent about once a second while playing */
} zl_meta_t;

typedef struct __attribute__((packed)) {
    uint32_t underruns;    /* I2S blocks sent as silence while streaming */
    uint32_t overruns;     /* phone blocks dropped because the buffer was full */
    int32_t  ppm;          /* current resampler trim vs nominal, parts per million */
    uint16_t fill_pct;     /* jitter buffer fill, % */
} zl_stats_t;

/* ---- encoding / decoding ---- */
uint16_t zlink_crc16(const uint8_t *d, size_t n);

/* Builds a complete wire frame (COBS + trailing 0x00) into out; returns its length, 0 on error. */
size_t zlink_encode(uint8_t type, const void *payload, size_t len, uint8_t *out, size_t out_size);

typedef struct {
    uint8_t buf[ZLINK_MAX_WIRE];
    size_t  n;
    uint32_t bad;          /* frames dropped (COBS/CRC/length) */
} zlink_rx_t;

typedef void (*zlink_handler_t)(uint8_t type, const uint8_t *payload, size_t len, void *ctx);

/* Feed received bytes; calls handler once per good frame. */
void zlink_feed(zlink_rx_t *rx, const uint8_t *data, size_t n, zlink_handler_t handler, void *ctx);

#ifdef __cplusplus
}
#endif
