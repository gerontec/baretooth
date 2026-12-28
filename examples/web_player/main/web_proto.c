/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
#include "web_proto.h"

#include <string.h>

uint16_t wp_rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

uint32_t wp_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint16_t wp_crc16(const uint8_t *p, size_t n)
{
    uint16_t c = 0xFFFFu;
    while (n--) {
        c ^= (uint16_t)(*p++ << 8);
        for (int i = 0; i < 8; i++) {
            c = (uint16_t)((c & 0x8000u) ? (c << 1) ^ 0x1021u : c << 1);
        }
    }
    return c;
}

/* The bytes at the front cannot start a message: drops one at least, up to the next that can. */
static void skip(wp_parser_t *p)
{
    size_t i = 1;
    while (i < p->have && p->buf[i] != 'B') {
        i++;
    }
    p->skipped += (uint32_t)i;
    p->have -= i;
    memmove(p->buf, p->buf + i, p->have);
}

static bool head_ok(const uint8_t *b)
{
    return b[0] == 'B' && b[1] == 'T' && wp_rd16(b + 4) <= WP_MAX_DATA && wp_crc16(b, 6) == wp_rd16(b + 6);
}

void wp_feed(wp_parser_t *p, const uint8_t *in, size_t n, wp_msg_cb_t cb, void *ctx)
{
    while (n > 0) {
        const size_t want = p->have < WP_HEAD ? WP_HEAD : WP_HEAD + wp_rd16(p->buf + 4);
        const size_t k = n < want - p->have ? n : want - p->have;
        memcpy(p->buf + p->have, in, k);
        p->have += k;
        in += k;
        n -= k;
        while (p->have >= WP_HEAD && !head_ok(p->buf)) {
            skip(p);
        }
        if (p->have >= WP_HEAD && p->have == WP_HEAD + wp_rd16(p->buf + 4)) {
            const wp_msg_t m = {p->buf[2], p->buf[3], wp_rd16(p->buf + 4), p->buf + WP_HEAD};
            p->have = 0;
            cb(&m, ctx);
        }
    }
}

bool wp_track(const wp_msg_t *msg, wp_track_t *out)
{
    if (msg->len < 11u || msg->data[msg->len - 1u] != 0u) {
        return false;
    }
    const char *t[3], *p = (const char *)msg->data + 8, *end = (const char *)msg->data + msg->len;
    for (int i = 0; i < 3; i++) {
        if (p >= end) {
            return false;
        }
        t[i] = p;
        p += strlen(p) + 1; /* the last byte is a zero */
    }
    *out = (wp_track_t){wp_rd32(msg->data), wp_rd32(msg->data + 4), t[0], t[1], t[2]};
    return true;
}

/* Length of the UTF-8 character at `s`, 0 if it is none. */
static size_t utf8_len(const uint8_t *s)
{
    const uint8_t a = s[0];
    if (a < 0x80u) {
        return 1;
    }
    const size_t n = a >= 0xC2u && a <= 0xDFu ? 2 : a >= 0xE0u && a <= 0xEFu ? 3 : a >= 0xF0u && a <= 0xF4u ? 4 : 0;
    for (size_t i = 1; i < n; i++) {
        if ((s[i] & 0xC0u) != 0x80u) {
            return 0;
        }
    }
    if ((a == 0xE0u && s[1] < 0xA0u) || (a == 0xEDu && s[1] > 0x9Fu) || (a == 0xF0u && s[1] < 0x90u) ||
        (a == 0xF4u && s[1] > 0x8Fu)) {
        return 0; /* overlong, a surrogate, or beyond U+10FFFF */
    }
    return n;
}

size_t wp_json_text(char *out, size_t cap, const char *s)
{
    static const char hex[] = "0123456789abcdef";
    const uint8_t *p = (const uint8_t *)s;
    size_t at = 0;
    if (cap == 0) {
        return 0;
    }
    while (*p) {
        char e[7];
        size_t len = utf8_len(p), step = len;
        const char *from = (const char *)p;
        if (len == 0) {
            from = "\xEF\xBF\xBD";
            len = 3;
            step = 1;
        } else if (*p == '"' || *p == '\\') {
            e[0] = '\\';
            e[1] = (char)*p;
            from = e;
            len = 2;
        } else if (*p < 0x20u || *p == 0x7Fu) {
            memcpy(e, "\\u00", 4);
            e[4] = hex[*p >> 4];
            e[5] = hex[*p & 15u];
            from = e;
            len = 6;
        }
        if (at + len >= cap) {
            break;
        }
        memcpy(out + at, from, len);
        at += len;
        p += step;
    }
    out[at] = '\0';
    return at;
}

bool wp_sound_new(wp_sound_t *s, const wp_msg_t *msg)
{
    if (msg->len != 5u) {
        return false;
    }
    const uint32_t rate = wp_rd32(msg->data);
    const uint8_t ch = msg->data[4];
    if (rate < 8000u || rate > 96000u || (ch != 1u && ch != 2u)) {
        return false;
    }
    s->head = s->fill = 0;
    s->taken = 0;
    s->rate = rate;
    s->channels = ch;
    s->stream = msg->stream;
    s->open = true;
    s->ended = false;
    return true;
}

void wp_sound_put(wp_sound_t *s, const wp_msg_t *msg)
{
    if (!s->open || s->ended || msg->stream != s->stream || msg->len % (2u * s->channels) != 0u) {
        return;
    }
    if (msg->len > s->size - s->fill) {
        s->overrun += msg->len;
        return;
    }
    size_t at = s->head + s->fill;
    at -= at >= s->size ? s->size : 0;
    const size_t first = msg->len < s->size - at ? msg->len : s->size - at;
    memcpy(s->buf + at, msg->data, first);
    memcpy(s->buf, msg->data + first, msg->len - first);
    s->fill += msg->len;
}

size_t wp_sound_take(wp_sound_t *s, void *to, size_t room)
{
    size_t n = s->fill < room ? s->fill : room;
    n -= n % (2u * (s->channels ? s->channels : 1u));
    const size_t first = n < s->size - s->head ? n : s->size - s->head;
    memcpy(to, s->buf + s->head, first);
    memcpy((uint8_t *)to + first, s->buf, n - first);
    s->head += n;
    s->head -= s->head >= s->size ? s->size : 0;
    s->fill -= n;
    s->taken += (uint32_t)n;
    return n;
}
