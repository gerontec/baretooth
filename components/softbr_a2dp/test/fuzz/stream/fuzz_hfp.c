/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for src/hfp.c (HFP 1.8 and HSP 1.2 AT command and result parser/state machine).
 *
 * Caller contract (from voice_link.c and softbr_voice.c):
 * - Single-threaded: hfp_init is called first with a valid hfp_role_t (0..3), optional hfp_set_codecs,
 *   then hfp_connected, hfp_input, hfp_tick, hfp_audio_state, hfp_disconnected and local call/volume/audio APIs.
 * - hfp_input receives arbitrary bytes from RFCOMM on_data, split at any byte boundary across packets.
 * - Local string arguments (number, cmd) are NUL-terminated C strings.
 * - Each peer chunk is copied into a heap buffer of exact length before hfp_input so ASan catches
 *   any read past the end.
 * After every step the calls' states must fit together (invariants).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hfp.h"

#define MAX_STEPS 256u
#define MAX_CHUNK 512u

typedef struct {
    const uint8_t *p;
    size_t         n;
    size_t         off;
} reader_t;

static bool rd_u8(reader_t *r, uint8_t *out)
{
    if (r->off >= r->n) {
        return false;
    }
    *out = r->p[r->off++];
    return true;
}

static bool rd_u16(reader_t *r, uint16_t *out)
{
    if (r->off + 2u > r->n) {
        return false;
    }
    *out = (uint16_t)((uint16_t)r->p[r->off] | ((uint16_t)r->p[r->off + 1u] << 8));
    r->off += 2u;
    return true;
}

static bool rd_bytes(reader_t *r, uint8_t *dst, size_t len)
{
    if (r->off + len > r->n) {
        return false;
    }
    if (len > 0u) {
        memcpy(dst, &r->p[r->off], len);
        r->off += len;
    }
    return true;
}

typedef struct {
    uint32_t tx_bytes;
    uint32_t events;
    uint32_t audio_calls;
} hfp_ctx_t;

static void cb_send(void *ctx, const uint8_t *p, size_t len)
{
    hfp_ctx_t *c = (hfp_ctx_t *)ctx;
    if (len > 0u && p != NULL) {
        volatile uint8_t touch = (uint8_t)(p[0] ^ p[len - 1u]);
        (void)touch;
    }
    c->tx_bytes += (uint32_t)len;
}

static void check(bool ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "broken: %s\n", what);
        abort();
    }
}

static void invariants(const hfp_t *h)
{
    check(h->call <= (SOFTBR_WITH_CALL_OPTIONS != 0 ? HFP_CALL_ON_HOLD : HFP_CALL_ACTIVE), "the call's state");
    check(h->q_n <= HFP_QUEUE && h->q_head < HFP_QUEUE, "the queue");
    check(memchr(h->number, 0, sizeof(h->number)) != NULL, "the number's end");
#if SOFTBR_WITH_CALL_OPTIONS
    check(h->other <= HFP_OTHER_JOINED, "the other call's state");
    check(h->other != HFP_OTHER_WAITING || h->call == HFP_CALL_ACTIVE, "a call waits only next to an active one");
    check(h->other != HFP_OTHER_JOINED || h->call == HFP_CALL_ACTIVE, "joined to nothing");
    check(memchr(h->other_number, 0, sizeof(h->other_number)) != NULL, "the other number's end");
    check(h->vr_state <= 7u, "what voice recognition does");
    check(h->tag_ticks <= HFP_TAG_TICKS, "the time for a voice tag's number");
#endif
}

static void cb_event(void *ctx, hfp_event_t ev, int value, const char *text)
{
    hfp_ctx_t *c = (hfp_ctx_t *)ctx;
    check(ev > 0 && ev < HFP_EV_COUNT, "an event that exists");
    check(ev != HFP_EV_BATTERY || (value >= 0 && value <= 100), "a battery level");
    check(ev != HFP_EV_VR || (value >= 0 && value <= 2), "voice recognition on, off or ready");
    check(ev != HFP_EV_VR_STATE || (value >= 0 && value <= 7), "what voice recognition does");
    check(ev != HFP_EV_VR_TEXT || (((unsigned)value >> 8 & 0xFFu) <= 3u && (value & 0xFF) >= 1 && (value & 0xFF) <= 3 &&
                                   strlen(text) < HFP_LINE_MAX), "a text of voice recognition");
    check(ev != HFP_EV_SAFETY || value == 0 || value == 1, "the safety mode");
    check(ev != HFP_EV_VOICE_TAG || text == NULL || strlen(text) < 36u, "a voice tag's number");
    check(ev != HFP_EV_CHLD || (value >= 0 && value <= HFP_CHLD_PRIVATE_OTHER), "a request for two calls");
    if (text != NULL) {
        volatile size_t l = strlen(text);
        (void)l;
    }
    c->events++;
}

static void cb_audio(void *ctx, bool up, uint8_t codec)
{
    hfp_ctx_t *c = (hfp_ctx_t *)ctx;
    (void)up;
    (void)codec;
    c->audio_calls++;
}

static void feed_exact(hfp_t *h, const uint8_t *buf, size_t len)
{
    if (len == 0u) {
        uint8_t *z = (uint8_t *)malloc(1u);
        if (z) {
            hfp_input(h, z, 0u);
            free(z);
        }
        return;
    }
    uint8_t *heap = (uint8_t *)malloc(len);
    if (!heap) {
        return;
    }
    memcpy(heap, buf, len);
    hfp_input(h, heap, len);
    free(heap);
}

static void feed_str(hfp_t *h, const char *s)
{
    feed_exact(h, (const uint8_t *)s, strlen(s));
}

/* options: the peer has three-way calling, voice recognition and HF indicators; status: and tells what the recognition
 * does */
static void reach_slc(hfp_t *h, bool options, bool status)
{
    hfp_connected(h);
    if (h->role == HFP_ROLE_AG) {
        feed_str(h, !options ? "AT+BRSF=180\r" : status ? "AT+BRSF=3583\r" : "AT+BRSF=511\r");
        feed_str(h, "AT+BAC=1,2\rAT+CIND=?\rAT+CIND?\rAT+CMER=3,0,0,1\r");
        if (options) {
            feed_str(h, "AT+CHLD=?\rAT+BIND=2\rAT+BIND=?\rAT+BIND?\rAT+CLIP=1\rAT+CCWA=1\rAT+CMEE=1\r");
        }
    } else if (h->role == HFP_ROLE_HF) {
        feed_str(h, !options ? "\r\n+BRSF: 864\r\n\r\nOK\r\n" : status ? "\r\n+BRSF: 14319\r\n\r\nOK\r\n" :
                    "\r\n+BRSF: 2031\r\n\r\nOK\r\n");
        feed_str(h, "\r\nOK\r\n");
        feed_str(h, "\r\n+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3)),"
                    "(\"callheld\",(0-2)),(\"signal\",(0-5)),(\"roam\",(0,1)),(\"battchg\",(0-5))\r\n\r\nOK\r\n");
        feed_str(h, "\r\n+CIND: 1,0,0,0,5,0,5\r\n\r\nOK\r\n");
        feed_str(h, "\r\nOK\r\n");
        if (options) {
            feed_str(h, "\r\n+CHLD: (0,1,2,3)\r\n\r\nOK\r\n\r\nOK\r\n\r\n+BIND: (1,2)\r\n\r\nOK\r\n");
            feed_str(h, "\r\n+BIND: 1,1\r\n\r\n+BIND: 2,1\r\n\r\nOK\r\n");
        }
    }
}

static void setup_state(hfp_t *h, hfp_ctx_t *ctx, uint8_t mode)
{
    const hfp_role_t role = (hfp_role_t)(mode & 3u);
    const hfp_ops_t ops = { ctx, cb_send, cb_event, cb_audio };
    hfp_init(h, role, &ops);
    if ((mode & 4u) != 0u) {
        hfp_set_codecs(h, (uint8_t)(1u << HFP_CODEC_CVSD));
    }
#if SOFTBR_WITH_CALL_OPTIONS
    const hfp_options_t o = { .voice_recognition = (mode & 0x40u) != 0u, .vr_status = true,
                              .voice_tags = (mode & 0x40u) != 0u,
                              .in_band_ring = (mode & 0x20u) != 0u,
                              .echo_cancelling = (mode & 0x40u) != 0u,
                              .network = (mode & 0x20u) != 0u ? "a \"network\" with a long name" : NULL };
    hfp_set_options(h, &o);
    (void)hfp_hf_battery(h, 50u);
    (void)hfp_hf_safety(h, true);
#endif
    const uint8_t st = (uint8_t)((mode >> 3) % 6u);
    if (st == 0u) {
        return; /* disconnected */
    }
    if (st == 1u) {
        hfp_connected(h);
        return; /* RFCOMM up, before SLC */
    }
    reach_slc(h, (mode & 0x80u) != 0u, (mode & 0x20u) == 0u);
    if (st == 2u) {
        return; /* SLC up */
    }
    if (st == 3u) {
        if (hfp_is_ag(h)) {
            (void)hfp_ag_incoming(h, "5551234");
        } else {
            feed_str(h, "\r\n+CIEV: 3,1\r\n\r\nRING\r\n\r\n+CLIP: \"5551234\",129\r\n");
        }
        return;
    }
    if (st == 4u) {
        if (hfp_is_ag(h)) {
            (void)hfp_ag_incoming(h, "5551234");
            (void)hfp_ag_answered(h);
            feed_str(h, "AT+BCS=2\r");
            hfp_audio_state(h, true);
        } else {
            feed_str(h, "\r\n+CIEV: 2,1\r\n\r\n+BCS: 2\r\n\r\nOK\r\n");
            hfp_audio_state(h, true);
        }
        return;
    }
    /* st == 5: codec negotiation in progress */
    (void)hfp_audio_connect(h);
}

/* What a peer may say, with a number of the fuzzer's: gets further than noise. */
static const char *const kLines[] = {
    "AT+BRSF=%d", "AT+BAC=%d", "AT+CIND=?", "AT+CMER=3,0,0,1", "AT+CHLD=?", "AT+CHLD=%d", "AT+CCWA=%d", "AT+CLCC",
    "ATA", "AT+CHUP", "ATD%d;", "AT+BLDN", "AT+BCC", "AT+BCS=%d", "AT+VTS=%d", "AT+BVRA=%d", "AT+BIND=1,2", "AT+BIND=?",
    "AT+BIND?", "AT+BIEV=2,%d", "AT+BIA=0,0,0,,1,%d", "AT+VGS=%d", "AT+CKPD=200", "OK", "ERROR", "RING",
    "+CME ERROR: %d", "+BRSF: %d", "+CIND: 1,%d,1,0,5", "+CIEV: 1,%d", "+CIEV: 2,%d", "+CIEV: 3,%d", "+CIEV: 4,%d",
    "+CIEV: 5,%d", "+CLIP: \"%d\",129", "+CCWA: \"%d\",129,1", "+BCS: %d", "+BSIR: %d", "+BVRA: %d", "+BIND: (1,2)",
    "+BIND: 2,%d", "+VGS: %d",
    "+CLCC: 1,0,%d,0,1,\"5551\",129", "+CLCC: 2,1,%d,0,1,\"5552\",145", "+CLCC: %d,0,0,0,0", "+COPS: 0,0,\"%d\"",
    "AT+NREC=%d", "AT+COPS?", "AT+CHLD=1%d", "AT+CHLD=2%d",
    "AT+BVRA=2", "AT+BIEV=1,%d", "+BIND: 1,%d", "+BVRA: 1,%d", "+BVRA: 1,4,%d,1,1,\"a\"", "+BVRA: 1,1,A,%d,3,\"\xC3\xA9",
    "AT+BTRH?", "AT+BTRH=%d", "+BTRH: %d", "AT+BINP=1", "AT+BINP=%d", "+BINP: \"%d\"", "+BINP: %d",
};

static void feed_line(hfp_t *h, uint8_t which, int arg)
{
    char b[64];
    const int n = snprintf(b, sizeof(b) - 1u, kLines[which % (sizeof(kLines) / sizeof(kLines[0]))], arg);
    b[n] = '\r';
    feed_exact(h, (const uint8_t *)b, (size_t)n + 1u);
}

/* The caller's functions for two calls, tones and the like */
static void option(hfp_t *h, uint8_t what, uint8_t arg)
{
#if SOFTBR_WITH_CALL_OPTIONS
    switch (what % 12u) {
    case 0u:
    case 1u:
        (void)hfp_chld(h, (hfp_chld_t)(arg % 9u));
        break;
    case 2u:
        (void)hfp_hf_dtmf(h, (char)arg);
        break;
    case 3u:
        (void)hfp_voice_recognition(h, (arg & 1u) != 0u);
        break;
    case 4u:
        (void)hfp_hf_battery(h, arg);
        break;
    case 6u:
        (void)hfp_ag_vr_state(h, (uint8_t)(arg % 9u));
        break;
    case 7u: {
        char t[HFP_VR_TEXT_MAX + 8u];
        const size_t n = arg % (sizeof(t) - 1u);
        memset(t, arg % 3u == 0u ? '"' : arg % 3u == 1u ? '\r' : 0xE2, n);
        t[n] = '\0';
        (void)hfp_ag_vr_text(h, arg, (uint8_t)(arg % 5u), (uint8_t)(arg % 4u + (arg & 1u)), t);
        break;
    }
    case 8u:
        (void)hfp_hf_safety(h, (arg & 1u) != 0u);
        break;
    case 9u:
        (void)hfp_hold_incoming(h);
        break;
    case 10u:
        (void)hfp_hf_voice_tag(h);
        break;
    case 11u:
        (void)hfp_ag_voice_tag(h, (arg & 1u) != 0u ? "+65 5550123 (a number of more digits than fit)" : NULL);
        break;
    default:
        (void)hfp_ag_indicator(h, (hfp_ind_t)(arg % 5u), (uint8_t)(arg >> 4));
        break;
    }
#else
    (void)h;
    (void)what;
    (void)arg;
#endif
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!data || size < 1u) {
        return 0;
    }
    reader_t rd = { data, size, 0u };
    uint8_t mode = 0u;
    (void)rd_u8(&rd, &mode);

    hfp_t h;
    hfp_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    setup_state(&h, &ctx, mode);

    for (unsigned step = 0u; step < MAX_STEPS && rd.off < rd.n; step++) {
        uint8_t op = 0u;
        if (!rd_u8(&rd, &op)) {
            break;
        }
        invariants(&h);
        switch (op % 12u) {
        case 0u: {
            /* Short peer chunk (0..255 bytes) for arbitrary AT line splitting. */
            uint8_t len = 0u;
            if (!rd_u8(&rd, &len)) {
                return 0;
            }
            if (rd.off + len > rd.n) {
                len = (uint8_t)(rd.n - rd.off);
            }
            uint8_t buf[256];
            if (!rd_bytes(&rd, buf, len)) {
                return 0;
            }
            feed_exact(&h, buf, len);
            break;
        }
        case 1u: {
            /* Longer peer chunk (up to 512 bytes) to cover HFP_LINE_MAX overflow. */
            uint16_t len = 0u;
            if (!rd_u16(&rd, &len)) {
                return 0;
            }
            if (len > MAX_CHUNK) {
                len = MAX_CHUNK;
            }
            if (rd.off + len > rd.n) {
                len = (uint16_t)(rd.n - rd.off);
            }
            uint8_t buf[MAX_CHUNK];
            if (!rd_bytes(&rd, buf, len)) {
                return 0;
            }
            feed_exact(&h, buf, len);
            break;
        }
        case 2u: {
            uint8_t ticks = 0u;
            if (!rd_u8(&rd, &ticks)) {
                return 0;
            }
            const unsigned n = (unsigned)(ticks % 20u) + 1u;
            for (unsigned i = 0u; i < n; i++) {
                hfp_tick(&h);
            }
            break;
        }
        case 3u: {
            uint8_t arg = 0u;
            if (!rd_u8(&rd, &arg)) {
                return 0;
            }
            if ((arg & 1u) != 0u) {
                hfp_connected(&h);
            } else {
                hfp_disconnected(&h);
            }
            break;
        }
        case 4u: {
            uint8_t on = 0u;
            if (!rd_u8(&rd, &on)) {
                return 0;
            }
            hfp_audio_state(&h, (on & 1u) != 0u);
            break;
        }
        case 5u: {
            uint8_t arg = 0u;
            if (!rd_u8(&rd, &arg)) {
                return 0;
            }
            if ((arg & 1u) != 0u) {
                (void)hfp_audio_connect(&h);
            } else {
                (void)hfp_audio_disconnect(&h);
            }
            break;
        }
        case 6u: {
            uint8_t codec = 0u;
            if (!rd_u8(&rd, &codec)) {
                return 0;
            }
            (void)hfp_ag_codec_failed(&h, codec);
            break;
        }
        case 7u: {
            uint8_t arg = 0u;
            if (!rd_u8(&rd, &arg)) {
                return 0;
            }
            const uint8_t gain = (uint8_t)(arg & 0x1Fu);
            if ((arg & 0x80u) != 0u) {
                (void)hfp_set_mic(&h, gain);
            } else {
                (void)hfp_set_speaker(&h, gain);
            }
            break;
        }
        case 8u: {
            uint8_t sub = 0u;
            if (!rd_u8(&rd, &sub)) {
                return 0;
            }
            switch (sub % 5u) {
            case 0u: {
                uint8_t nlen = 0u;
                if (!rd_u8(&rd, &nlen)) {
                    return 0;
                }
                if (nlen > 31u) {
                    nlen = 31u;
                }
                if (rd.off + nlen > rd.n) {
                    nlen = (uint8_t)(rd.n - rd.off);
                }
                char num[32];
                if (!rd_bytes(&rd, (uint8_t *)num, nlen)) {
                    return 0;
                }
                num[nlen] = '\0';
                (void)hfp_ag_incoming(&h, (sub & 0x80u) ? NULL : num);
                break;
            }
            case 1u:
                (void)hfp_ag_outgoing(&h);
                break;
            case 2u:
                (void)hfp_ag_alerting(&h);
                break;
            case 3u:
                (void)hfp_ag_answered(&h);
                break;
            default:
                (void)hfp_ag_ended(&h);
                break;
            }
            break;
        }
        case 9u: {
            uint8_t sub = 0u;
            if (!rd_u8(&rd, &sub)) {
                return 0;
            }
            switch (sub % 6u) {
            case 0u:
                (void)hfp_hf_answer(&h);
                break;
            case 1u:
                (void)hfp_hf_hangup(&h);
                break;
            case 2u: {
                uint8_t nlen = 0u;
                if (!rd_u8(&rd, &nlen)) {
                    return 0;
                }
                if (nlen > 31u) {
                    nlen = 31u;
                }
                if (rd.off + nlen > rd.n) {
                    nlen = (uint8_t)(rd.n - rd.off);
                }
                char num[32];
                if (!rd_bytes(&rd, (uint8_t *)num, nlen)) {
                    return 0;
                }
                num[nlen] = '\0';
                (void)hfp_hf_dial(&h, num);
                break;
            }
            case 3u:
                (void)hfp_hf_dial(&h, NULL);
                break;
            case 4u:
                (void)hfp_hs_button(&h);
                break;
            default: {
                uint8_t clen = 0u;
                if (!rd_u8(&rd, &clen)) {
                    return 0;
                }
                if (clen > 47u) {
                    clen = 47u;
                }
                if (rd.off + clen > rd.n) {
                    clen = (uint8_t)(rd.n - rd.off);
                }
                char cmd[48];
                if (!rd_bytes(&rd, (uint8_t *)cmd, clen)) {
                    return 0;
                }
                cmd[clen] = '\0';
                (void)hfp_send_command(&h, cmd);
                break;
            }
            }
            break;
        }
        case 10u: {
            uint8_t which = 0u, arg = 0u;
            if (!rd_u8(&rd, &which) || !rd_u8(&rd, &arg)) {
                return 0;
            }
            feed_line(&h, which, (int8_t)arg);
            break;
        }
        case 11u: {
            uint8_t what = 0u, arg = 0u;
            if (!rd_u8(&rd, &what) || !rd_u8(&rd, &arg)) {
                return 0;
            }
            option(&h, what, arg);
            break;
        }
        default:
            break;
        }
    }
    invariants(&h);
    return 0;
}
