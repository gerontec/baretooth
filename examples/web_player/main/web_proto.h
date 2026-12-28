/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * What the web page and the board say to each other over the board's USB port. No ESP-IDF in here: test/ runs it on a
 * computer, and web/src/proto.js is the other end.
 *
 * Page to board, binary:
 *   'B' 'T' | type | stream | length (u16) | CRC-16/CCITT of the 6 bytes before | `length` bytes
 * All numbers are little-endian. Bytes that fit no header are skipped until one does.
 *
 *   'H' hello: u32 nonce, also 'X'  'S' search: u16 ms              'X' stop the search or connect that runs
 *   'C' connect: address (6)        'L' connect the one used last   'D' disconnect
 *   'F' forget: address (6)         'V' volume: u8 0..127           'P' play     'U' pause
 *   'N' new stream: u32 sample rate, u8 channels. What waits of the last one is dropped.
 *   'A' sound of `stream`: 16-bit PCM, whole frames. That of another stream is dropped.
 *   'E' that was all of `stream`
 *   'I' track: u32 length in ms, u32 position in ms, then title, artist and album, each with a zero at the end
 *
 * Board to page, one line each, starting with '@' (other lines are log):
 *   @c <stream> <bytes>     credit: so much of the stream has left the board's buffer. The page keeps at most `buffer`
 *                           bytes (from hello) beyond that on the way, so nothing is ever dropped.
 *   @{"t":"...",...}        all else, as JSON. The answer to hello is "hello", "bonds", a "bond" each and "state", or a
 *                           "hello" with an error alone.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WP_PROTOCOL 1
#define WP_HEAD 8u
#define WP_MAX_DATA 1024u

typedef struct {
    uint8_t type, stream;
    uint16_t len;
    const uint8_t *data; /* 4-byte aligned; valid during the callback */
} wp_msg_t;
typedef void (*wp_msg_cb_t)(const wp_msg_t *msg, void *ctx);

typedef struct {
    _Alignas(4) uint8_t buf[WP_HEAD + WP_MAX_DATA];
    size_t have;
    uint32_t skipped; /* bytes that belonged to no message */
} wp_parser_t;

uint16_t wp_crc16(const uint8_t *p, size_t n);
void wp_feed(wp_parser_t *p, const uint8_t *in, size_t n, wp_msg_cb_t cb, void *ctx);

uint16_t wp_rd16(const uint8_t *p);
uint32_t wp_rd32(const uint8_t *p);

typedef struct {
    uint32_t duration_ms, position_ms;
    const char *title, *artist, *album; /* point into the message */
} wp_track_t;
bool wp_track(const wp_msg_t *msg, wp_track_t *out);

/* `s` as the inside of a JSON string: quotes, backslashes and control characters escaped, bytes that are no UTF-8
 * replaced by U+FFFD (names come from other devices). Always ends with a zero; what does not fit is left out whole. */
size_t wp_json_text(char *out, size_t cap, const char *s);

/* The sound that waits on the board. The caller locks. */
typedef struct {
    uint8_t *buf;
    size_t size;       /* bytes, a multiple of 4 */
    size_t head, fill;
    uint32_t taken;    /* bytes of this stream that have left */
    uint32_t rate;
    uint8_t channels, stream;
    bool open, ended;  /* a stream was started; its 'E' has come */
    uint32_t overrun;  /* bytes the page sent beyond its credit */
} wp_sound_t;
bool wp_sound_new(wp_sound_t *s, const wp_msg_t *msg);
void wp_sound_put(wp_sound_t *s, const wp_msg_t *msg);
size_t wp_sound_take(wp_sound_t *s, void *to, size_t room); /* whole frames */
