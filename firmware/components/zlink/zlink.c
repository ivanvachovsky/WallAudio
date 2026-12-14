#include "zlink.h"
#include <string.h>

uint16_t zlink_crc16(const uint8_t *d, size_t n)
{
    uint16_t crc = 0xFFFF;
    while (n--) {
        crc ^= (uint16_t)(*d++) << 8;
        for (int i = 0; i < 8; i++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

/* COBS encode src[n] into dst; returns encoded length (no trailing zero). */
static size_t cobs_encode(const uint8_t *src, size_t n, uint8_t *dst)
{
    size_t r = 0, w = 1, code_pos = 0;
    uint8_t code = 1;
    while (r < n) {
        if (src[r] == 0) {
            dst[code_pos] = code; code = 1; code_pos = w++;
        } else {
            dst[w++] = src[r]; code++;
            if (code == 0xFF) { dst[code_pos] = code; code = 1; code_pos = w++; }
        }
        r++;
    }
    dst[code_pos] = code;
    return w;
}

/* COBS decode; returns decoded length or 0 on malformed input. */
static size_t cobs_decode(const uint8_t *src, size_t n, uint8_t *dst, size_t dst_size)
{
    size_t r = 0, w = 0;
    while (r < n) {
        uint8_t code = src[r++];
        if (code == 0 || r + code - 1 > n) return 0;
        for (uint8_t i = 1; i < code; i++) {
            if (w >= dst_size) return 0;
            dst[w++] = src[r++];
        }
        if (code != 0xFF && r < n) {
            if (w >= dst_size) return 0;
            dst[w++] = 0;
        }
    }
    return w;
}

size_t zlink_encode(uint8_t type, const void *payload, size_t len, uint8_t *out, size_t out_size)
{
    if (len > ZLINK_MAX_PAYLOAD || out_size < ZLINK_MAX_WIRE) return 0;
    uint8_t raw[ZLINK_MAX_FRAME];
    raw[0] = type; raw[1] = (uint8_t)len;
    if (len) memcpy(raw + 2, payload, len);
    uint16_t crc = zlink_crc16(raw, 2 + len);
    raw[2 + len] = (uint8_t)crc; raw[3 + len] = (uint8_t)(crc >> 8);
    size_t w = cobs_encode(raw, 4 + len, out);
    out[w++] = 0;
    return w;
}

void zlink_feed(zlink_rx_t *rx, const uint8_t *data, size_t n, zlink_handler_t handler, void *ctx)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t b = data[i];
        if (b != 0) {
            if (rx->n < sizeof(rx->buf)) rx->buf[rx->n++] = b;
            else rx->n = sizeof(rx->buf) + 1;                 /* overlong: poison until next 0x00 */
            continue;
        }
        if (rx->n == 0) continue;                             /* back-to-back delimiters */
        if (rx->n <= sizeof(rx->buf)) {
            uint8_t raw[ZLINK_MAX_FRAME];
            size_t m = cobs_decode(rx->buf, rx->n, raw, sizeof(raw));
            if (m >= 4 && raw[1] == m - 4 &&
                zlink_crc16(raw, m - 2) == (uint16_t)(raw[m - 2] | (raw[m - 1] << 8))) {
                handler(raw[0], raw + 2, raw[1], ctx);
            } else {
                rx->bad++;
            }
        } else {
            rx->bad++;
        }
        rx->n = 0;
    }
}
