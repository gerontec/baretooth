/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/* The messages between the web page and the board. `test_web_proto <file>` instead reads what web/test wrote with
 * web/src/proto.js and prints each message, so that both ends are held against each other. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../main/web_proto.h"

#define CHECK(x) do { if (!(x)) { printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

typedef struct {
    int n;
    uint8_t type[64], stream[64], first[64];
    uint16_t len[64];
} seen_t;

static void see(const wp_msg_t *m, void *ctx)
{
    seen_t *s = ctx;
    CHECK(((uintptr_t)m->data & 3u) == 0u);
    CHECK(s->n < 64);
    s->type[s->n] = m->type;
    s->stream[s->n] = m->stream;
    s->len[s->n] = m->len;
    s->first[s->n++] = m->len ? m->data[0] : 0;
}

static size_t put(uint8_t *to, char type, uint8_t stream, const void *data, uint16_t len)
{
    to[0] = 'B', to[1] = 'T', to[2] = (uint8_t)type, to[3] = stream, to[4] = (uint8_t)len, to[5] = (uint8_t)(len >> 8);
    const uint16_t c = wp_crc16(to, 6);
    to[6] = (uint8_t)c, to[7] = (uint8_t)(c >> 8);
    if (len) {
        memcpy(to + WP_HEAD, data, len);
    }
    return WP_HEAD + len;
}

static void test_parser(void)
{
    CHECK(wp_crc16((const uint8_t *)"123456789", 9) == 0x29B1u); /* the check value of CRC-16/CCITT-FALSE */
    static uint8_t w[8192], snd[WP_MAX_DATA];
    memset(snd, 'B', sizeof snd); /* looks like the start of a message all the time */
    size_t n = 0;
    n += put(w + n, 'H', 0, "\1\2\3\4", 4);
    memcpy(w + n, "noise BTBB", 10), n += 10;
    n += put(w + n, 'A', 7, snd, WP_MAX_DATA);
    n += put(w + n, 'P', 0, NULL, 0);
    uint8_t bad[WP_HEAD + 4];
    put(bad, 'V', 0, "\5", 1);
    bad[4] ^= 2; /* a header that is not right */
    memcpy(w + n, bad, WP_HEAD + 1), n += WP_HEAD + 1;
    n += put(w + n, 'E', 7, NULL, 0);
    for (size_t step = 1; step <= n; step += step < 40 ? 1 : 97) {
        static wp_parser_t p;
        memset(&p, 0, sizeof p);
        seen_t s = {0};
        for (size_t i = 0; i < n; i += step) {
            wp_feed(&p, w + i, n - i < step ? n - i : step, see, &s);
        }
        CHECK(s.n == 4);
        CHECK(memcmp(s.type, "HAPE", 4) == 0);
        CHECK(s.len[1] == WP_MAX_DATA && s.stream[1] == 7 && s.first[1] == 'B');
        CHECK(p.skipped == 10 + WP_HEAD + 1);
    }
}

static void none(const wp_msg_t *m, void *ctx)
{
    (void)ctx;
    CHECK(m->len <= WP_MAX_DATA);
    wp_track_t t;
    if (wp_track(m, &t)) {
        CHECK(strlen(t.title) + strlen(t.artist) + strlen(t.album) + 11u <= m->len);
    }
}

static void test_noise(void)
{
    static wp_parser_t p;
    srand(1);
    for (int i = 0; i < 200000; i++) {
        uint8_t b[24];
        size_t n = (size_t)(rand() % 24);
        for (size_t k = 0; k < n; k++) {
            b[k] = (uint8_t)(rand() % 4 ? "BTAI\0\0\10"[rand() % 7] : rand());
        }
        if (rand() % 3 == 0) {
            uint8_t d[8];
            memset(d, rand() % 2, sizeof d);
            n = put(b, rand() % 2 ? 'I' : 'A', 1, d, (uint16_t)(rand() % 9));
        }
        wp_feed(&p, b, n, none, NULL);
    }
}

static void test_track(void)
{
    wp_track_t t;
    const uint8_t d[] = {1, 0, 0, 0, 2, 0, 0, 0, 'a', 0, 0, 'c', 'd', 0};
    CHECK(wp_track(&(wp_msg_t){'I', 0, sizeof d, d}, &t));
    CHECK(t.duration_ms == 1 && t.position_ms == 2);
    CHECK(!strcmp(t.title, "a") && !strcmp(t.artist, "") && !strcmp(t.album, "cd"));
    CHECK(!wp_track(&(wp_msg_t){'I', 0, sizeof d - 1, d}, &t)); /* no zero at the end */
    CHECK(!wp_track(&(wp_msg_t){'I', 0, 11, d}, &t) || t.album[0] == 0);
    const uint8_t two[] = {0, 0, 0, 0, 0, 0, 0, 0, 'a', 'b', 0};
    CHECK(!wp_track(&(wp_msg_t){'I', 0, sizeof two, two}, &t));
}

static void test_json(void)
{
    char o[64];
    wp_json_text(o, sizeof o, "a\"b\\c\n\x7f");
    CHECK(!strcmp(o, "a\\\"b\\\\c\\u000a\\u007f"));
    wp_json_text(o, sizeof o, "caf\xC3\xA9 \xF0\x9F\x8E\xA7");
    CHECK(!strcmp(o, "caf\xC3\xA9 \xF0\x9F\x8E\xA7"));
    wp_json_text(o, sizeof o, "\xC3(\xED\xA0\x80\xFFz"); /* cut short, a surrogate, no UTF-8 at all */
    CHECK(!strcmp(o, "\xEF\xBF\xBD(\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBDz"));
    wp_json_text(o, sizeof o, "\xE2\x82"); /* the name ends in the middle of a character */
    CHECK(!strcmp(o, "\xEF\xBF\xBD\xEF\xBF\xBD"));
    char s[5];
    CHECK(wp_json_text(s, sizeof s, "abc\xC3\xA9") == 3); /* the last one does not fit */
    CHECK(wp_json_text(s, sizeof s, "ab\n") == 2);
    CHECK(wp_json_text(s, 0, "x") == 0);
}

static void test_sound(void)
{
    static uint8_t ring[4096];
    wp_sound_t s = {.buf = ring, .size = sizeof ring};
    const uint8_t start[] = {0x44, 0xAC, 0, 0, 2};
    int16_t in[512], out[512];
    wp_msg_t m = {'A', 3, sizeof in, (const uint8_t *)in};
    wp_sound_put(&s, &m);
    CHECK(s.fill == 0); /* no stream yet */
    CHECK(wp_sound_new(&s, &(wp_msg_t){'N', 3, 5, start}) && s.rate == 44100 && s.channels == 2);
    CHECK(!wp_sound_new(&s, &(wp_msg_t){'N', 3, 4, start}));
    const uint8_t bad[] = {0x44, 0xAC, 0, 0, 3};
    CHECK(!wp_sound_new(&s, &(wp_msg_t){'N', 3, 5, bad}));
    int16_t w = 0, r = 0;
    uint32_t sent = 0;
    srand(2);
    for (int i = 0; i < 20000; i++) {
        const uint16_t len = (uint16_t)(4 * (1 + rand() % 256));
        if (sent - s.taken + len <= s.size) { /* as the page counts */
            for (int k = 0; k < len / 2; k++) {
                in[k] = w++;
            }
            m.len = len;
            wp_sound_put(&s, &m);
            sent += len;
        }
        const size_t n = wp_sound_take(&s, out, (size_t)(rand() % 1025));
        CHECK(n % 4 == 0);
        for (size_t k = 0; k < n / 2; k++) {
            CHECK(out[k] == r++);
        }
    }
    CHECK(s.overrun == 0 && sent - s.taken == s.fill);
    m.stream = 2;
    m.len = 4;
    const size_t before = s.fill;
    wp_sound_put(&s, &m);
    CHECK(s.fill == before); /* late sound of the last stream */
    m.stream = 3;
    m.len = 6;
    wp_sound_put(&s, &m);
    CHECK(s.fill == before); /* half a frame */
    m.len = 1024;
    for (int i = 0; i < 5; i++) {
        wp_sound_put(&s, &m);
    }
    CHECK(s.fill <= s.size && s.overrun > 0);
    CHECK(wp_sound_new(&s, &(wp_msg_t){'N', 4, 5, start}) && s.fill == 0 && s.taken == 0 && s.stream == 4);
}

static void show(const wp_msg_t *m, void *ctx)
{
    (void)ctx;
    printf("%c %u %u ", m->type, m->stream, m->len);
    for (unsigned i = 0; i < m->len && i < 48u; i++) {
        printf("%02x", m->data[i]);
    }
    printf("\n");
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        FILE *f = fopen(argv[1], "rb");
        assert(f);
        static wp_parser_t p;
        uint8_t b[333];
        size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0) {
            wp_feed(&p, b, n, show, NULL);
        }
        printf("skipped %u\n", (unsigned)p.skipped);
        fclose(f);
        return 0;
    }
    test_parser();
    test_noise();
    test_track();
    test_json();
    test_sound();
    printf("web_proto: all passed\n");
    return 0;
}
