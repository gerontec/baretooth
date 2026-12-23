/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * RFCOMM (rfcomm.c) and the HFP/HSP AT state machines (hfp.c) on their own: two RFCOMM ends over an in-memory
 * channel, frames from a scripted peer as other stacks send them, and AT lines from a scripted peer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hfp.h"
#include "rfcomm.h"

static int g_fail;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL [%s:%d] ", __FILE__, __LINE__);                                                               \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
            g_fail++;                                                                                                  \
        }                                                                                                              \
    } while (0)

/* ==== An in-memory channel between two RFCOMM ends ==== */

#define QMAX 4096
typedef struct {
    uint8_t  f[QMAX][160];
    uint16_t n[QMAX];
    int      to[QMAX];
    int      head, len;
    unsigned drop_every; /* > 0: every n-th frame is damaged (one bit flipped) */
    unsigned count;
} wire_t;

typedef struct {
    rfcomm_t r;
    int      id;
    wire_t  *w;
    bool     raw;      /* frames go to the raw list (a scripted peer) */
    uint8_t  rawf[64][160];
    uint16_t rawn[64];
    int      raw_n;
    int      opens, open_fail, closes, sessions_up, sessions_down;
    uint8_t  open_dlci;
    uint8_t  data[8192];
    size_t   data_n;
    bool     accept_all;
    bool     blocked;  /* the L2CAP below has no room */
} end_t;

static end_t E[2];

static bool w_send(void *ctx, const uint8_t *f, uint16_t n)
{
    end_t *e = ctx;
    if (e->blocked) {
        return false;
    }
    if (e->raw) {
        if (e->raw_n < 64 && n <= 160) {
            memcpy(e->rawf[e->raw_n], f, n);
            e->rawn[e->raw_n++] = n;
        }
        return true;
    }
    wire_t *w = e->w;
    if (w->len >= QMAX || n > 160) {
        return false;
    }
    const int at = (w->head + w->len) % QMAX;
    memcpy(w->f[at], f, n);
    w->n[at]  = n;
    w->to[at] = 1 - e->id;
    w->len++;
    return true;
}
static bool w_accept(void *ctx, uint8_t ch)
{
    end_t *e = ctx;
    return e->accept_all || ch == 1u;
}
static void w_open(void *ctx, uint8_t dlci, bool ok)
{
    end_t *e = ctx;
    if (ok) {
        e->opens++;
        e->open_dlci = dlci;
    } else {
        e->open_fail++;
    }
}
static void w_close(void *ctx, uint8_t dlci)
{
    (void)dlci;
    ((end_t *)ctx)->closes++;
}
static void w_data(void *ctx, uint8_t dlci, const uint8_t *p, uint16_t n)
{
    (void)dlci;
    end_t *e = ctx;
    if (e->data_n + n <= sizeof(e->data)) {
        memcpy(&e->data[e->data_n], p, n);
        e->data_n += n;
    }
}
static void w_session(void *ctx, bool up)
{
    end_t *e = ctx;
    if (up) {
        e->sessions_up++;
    } else {
        e->sessions_down++;
    }
}

static void pump(wire_t *w)
{
    int guard = 0;
    while (w->len > 0 && guard++ < 100000) {
        const int at = w->head;
        w->head = (w->head + 1) % QMAX;
        w->len--;
        uint8_t f[160];
        uint16_t n = w->n[at];
        memcpy(f, w->f[at], n);
        w->count++;
        if (w->drop_every && w->count % w->drop_every == 0u) {
            f[1] ^= 0x04u; /* the control field: the FCS of every frame covers it */
        }
        rfcomm_input(&E[w->to[at]].r, f, n);
    }
}

static void ends_init(wire_t *w, uint16_t mtu)
{
    memset(w, 0, sizeof(*w));
    for (int i = 0; i < 2; i++) {
        memset(&E[i], 0, sizeof(E[i]));
        E[i].id = i;
        E[i].w  = w;
        const rfcomm_ops_t ops = { &E[i], w_send, w_accept, w_open, w_close, w_data, w_session };
        rfcomm_init(&E[i].r, &ops);
    }
    rfcomm_l2cap_open(&E[0].r, true, mtu);
    rfcomm_l2cap_open(&E[1].r, false, mtu);
}

/* ==== FCS, against frames of the specification and of other stacks ==== */

static void test_fcs(void)
{
    /* SABM and UA on DLCI 0, DISC on DLCI 0, and UIH on DLCI 0 both ways (address and control only) */
    const uint8_t sabm[] = { 0x03, 0x3F, 0x01 }, ua[] = { 0x03, 0x73, 0x01 }, disc[] = { 0x03, 0x53, 0x01 };
    const uint8_t uih_i[] = { 0x03, 0xEF }, uih_r[] = { 0x01, 0xEF };
    CHECK(rfcomm_fcs(sabm, 3) == 0x1C, "SABM FCS %02X", rfcomm_fcs(sabm, 3));
    CHECK(rfcomm_fcs(ua, 3) == 0xD7, "UA FCS %02X", rfcomm_fcs(ua, 3));
    CHECK(rfcomm_fcs(disc, 3) == 0xFD, "DISC FCS %02X", rfcomm_fcs(disc, 3));
    CHECK(rfcomm_fcs(uih_i, 2) == 0x70, "UIH FCS %02X", rfcomm_fcs(uih_i, 2));
    CHECK(rfcomm_fcs(uih_r, 2) == 0xAA, "UIH FCS %02X", rfcomm_fcs(uih_r, 2));
    /* the receiver's check over the frame and its FCS (TS 07.10 5.2.1.6) */
    uint8_t chk[4] = { 0x03, 0x3F, 0x01, 0x1C };
    uint8_t crc = 0xFF;
    for (int i = 0; i < 4; i++) {
        crc ^= chk[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1) ? (uint8_t)((crc >> 1) ^ 0xE0) : (uint8_t)(crc >> 1);
        }
    }
    CHECK(crc == 0xCF, "check value %02X", crc);
    printf("RFCOMM FCS: SABM 1C, UA D7, DISC FD, UIH 70/AA, check value CF\n");
}

/* ==== Two ends of ours ==== */

static void test_open_and_data(uint16_t mtu, unsigned damage)
{
    wire_t *w = calloc(1, sizeof(*w));
    ends_init(w, mtu);
    CHECK(rfcomm_connect(&E[0].r, 1), "connect");
    pump(w);
    for (int t = 0; t < 200 && E[0].opens == 0; t++) {
        rfcomm_tick(&E[0].r);
        rfcomm_tick(&E[1].r);
        pump(w);
    }
    CHECK(E[0].opens == 1 && E[1].opens == 1, "open %d %d (fail %d)", E[0].opens, E[1].opens, E[0].open_fail);
    CHECK(E[0].open_dlci == 2 && E[1].open_dlci == 2, "DLCI %u %u", E[0].open_dlci, E[1].open_dlci);
    CHECK(E[0].sessions_up == 1 && E[1].sessions_up == 1, "sessions");
    const rfcomm_dlc_t *d = &E[0].r.dlc[0];
    CHECK(d->credit_flow, "credit flow agreed");
    w->drop_every = damage; /* from here on, after the DLC opened */
    if (mtu < 127u + 6u) {
        CHECK(d->n1 == mtu - 6u, "N1 %u for MTU %u", d->n1, mtu);
    }
    /* 6000 bytes both ways, in pieces, the queue refilled as it drains; credits never below zero */
    uint8_t src[6000];
    for (size_t i = 0; i < sizeof(src); i++) {
        src[i] = (uint8_t)(i * 7u + (i >> 8));
    }
    size_t sent0 = 0, sent1 = 0;
    for (int round = 0; round < 4000 && (sent0 < sizeof(src) || sent1 < sizeof(src)); round++) {
        sent0 += rfcomm_write(&E[0].r, 2, &src[sent0], sizeof(src) - sent0 < 97 ? sizeof(src) - sent0 : 97);
        sent1 += rfcomm_write(&E[1].r, 2, &src[sent1], sizeof(src) - sent1 < 61 ? sizeof(src) - sent1 : 61);
        pump(w);
        if (round % 8 == 0) {
            rfcomm_tick(&E[0].r);
            rfcomm_tick(&E[1].r);
            pump(w);
        }
    }
    if (damage == 0u) {
        CHECK(E[1].data_n == sizeof(src) && memcmp(E[1].data, src, sizeof(src)) == 0, "data 0->1 %zu", E[1].data_n);
        CHECK(E[0].data_n == sizeof(src) && memcmp(E[0].data, src, sizeof(src)) == 0, "data 1->0 %zu", E[0].data_n);
        CHECK(E[0].r.fcs_errors == 0 && E[1].r.fcs_errors == 0, "no FCS errors");
    } else {
        /* RFCOMM has no retransmission: a damaged frame is dropped (L2CAP below is reliable on a real link) */
        const uint32_t bad = E[0].r.fcs_errors + E[1].r.fcs_errors + E[0].r.bad_frames + E[1].r.bad_frames;
        CHECK(bad > 0, "damaged frames dropped: %u", bad); /* FCS or, with the P/F bit changed, the length */
    }
    printf("RFCOMM MTU %u%s: open, PN credits, N1 %u, 6000 bytes each way%s\n", mtu, damage ? " with damage" : "",
           d->n1, damage ? " (damaged frames dropped)" : " intact");

    /* close: DISC/UA on the DLC, then the session */
    rfcomm_disconnect(&E[0].r, 2);
    pump(w);
    CHECK(E[0].closes == 1 && E[1].closes == 1, "closes %d %d", E[0].closes, E[1].closes);
    rfcomm_close_session(&E[0].r);
    pump(w);
    CHECK(E[0].sessions_down == 1 && E[1].sessions_down == 1, "sessions down %d %d", E[0].sessions_down,
          E[1].sessions_down);
    free(w);
}

static void test_refuse_and_timeout(void)
{
    wire_t *w = calloc(1, sizeof(*w));
    ends_init(w, 672);
    CHECK(rfcomm_connect(&E[0].r, 5), "connect"); /* channel 5: not accepted */
    pump(w);
    CHECK(E[0].open_fail == 1 && E[0].opens == 0, "refused: fail %d", E[0].open_fail);
    /* a peer that never answers: T1 ends the attempt */
    E[1].r.l2cap_up = false;
    rfcomm_l2cap_closed(&E[0].r);
    rfcomm_l2cap_open(&E[0].r, true, 672);
    E[0].open_fail = 0;
    CHECK(rfcomm_connect(&E[0].r, 1), "connect 2");
    w->len = 0;
    for (int t = 0; t < (int)RFCOMM_T1_TICKS + 2; t++) {
        rfcomm_tick(&E[0].r);
        w->len = 0;
    }
    CHECK(E[0].open_fail == 1, "timeout: fail %d", E[0].open_fail);
    printf("RFCOMM: DM for a channel not served, T1 for a silent peer\n");
    free(w);
}

/* Both ends start the multiplexer at the same moment. */
static void test_mux_collision(void)
{
    wire_t *w = calloc(1, sizeof(*w));
    ends_init(w, 672);
    E[0].accept_all = E[1].accept_all = true;
    CHECK(rfcomm_connect(&E[0].r, 1), "connect 0");
    CHECK(rfcomm_connect(&E[1].r, 2), "connect 1");
    pump(w);
    for (int t = 0; t < 20; t++) {
        rfcomm_tick(&E[0].r);
        rfcomm_tick(&E[1].r);
        pump(w);
    }
    CHECK(E[0].r.initiator && !E[1].r.initiator, "one initiator: %d %d", E[0].r.initiator, E[1].r.initiator);
    CHECK(E[0].opens == 2 && E[1].opens == 2, "both DLCs open: %d %d", E[0].opens, E[1].opens);
    printf("RFCOMM: both ends start the session: one initiator (the L2CAP channel's owner), both DLCs open\n");
    free(w);
}

/* ==== A scripted peer, as other stacks behave ==== */

static uint16_t frame(uint8_t *f, uint8_t addr, uint8_t ctl, int credits, const void *info, uint16_t n)
{
    uint16_t at = 0;
    f[at++] = addr;
    f[at++] = ctl;
    f[at++] = (uint8_t)((n << 1) | 1u);
    const uint16_t fcs_n = ((ctl & 0xEF) == 0xEF) ? 2 : 3;
    if (credits >= 0) {
        f[at++] = (uint8_t)credits;
    }
    memcpy(&f[at], info, n);
    at = (uint16_t)(at + n);
    f[at] = rfcomm_fcs(f, fcs_n);
    return (uint16_t)(at + 1);
}

static bool raw_has(const end_t *e, uint8_t addr, uint8_t ctl)
{
    for (int i = 0; i < e->raw_n; i++) {
        if (e->rawf[i][0] == addr && e->rawf[i][1] == ctl) {
            return true;
        }
    }
    return false;
}

static bool raw_has_mcc(const end_t *e, uint8_t type)
{
    for (int i = 0; i < e->raw_n; i++) {
        if ((e->rawf[i][1] & 0xEF) == 0xEF && (e->rawf[i][0] >> 2) == 0 && e->rawf[i][3] == type) {
            return true;
        }
    }
    return false;
}

static void test_scripted_peer(void)
{
    /* We are the responder; the peer opens the session and DLCI 2 without PN (no credits) and sends no MSC. */
    memset(&E[0], 0, sizeof(E[0]));
    E[0].raw = true;
    E[0].accept_all = true;
    const rfcomm_ops_t ops = { &E[0], w_send, w_accept, w_open, w_close, w_data, w_session };
    rfcomm_init(&E[0].r, &ops);
    rfcomm_l2cap_open(&E[0].r, false, 672);
    uint8_t f[64];
    uint16_t n = frame(f, 0x03, 0x3F, -1, "", 0);
    rfcomm_input(&E[0].r, f, n);
    CHECK(raw_has(&E[0], 0x03, 0x73), "UA to the session's SABM");
    n = frame(f, 0x0B, 0x3F, -1, "", 0); /* SABM DLCI 2 (an initiator's command: C/R 1) */
    rfcomm_input(&E[0].r, f, n);
    CHECK(raw_has(&E[0], 0x0B, 0x73), "UA to the DLC's SABM");
    CHECK(raw_has_mcc(&E[0], 0xE3), "our MSC command");
    CHECK(E[0].opens == 0, "not open before the peer's MSC or the timer");
    /* data without credits (no PN: TS 07.10 defaults) */
    /* a UIH with the C/R bit of a command and one with the wrong bit: both taken (some stacks get it wrong) */
    n = frame(f, 0x09, 0xEF, -1, "AT\r", 3);
    rfcomm_input(&E[0].r, f, n);
    n = frame(f, 0x0B, 0xEF, -1, "AT\r", 3);
    rfcomm_input(&E[0].r, f, n);
    CHECK(E[0].opens == 1 && E[0].data_n == 6, "open on data, data %zu", E[0].data_n);
    /* unknown multiplexer command: NSC; RPN request: an answer; Test: echoed; FCoff/FCon */
    const uint8_t unk[] = { 0xFF, 0x01 }, rpn[] = { 0x93, 0x03, 0x0B }, tst[] = { 0x23, 0x05, 'h', 'i' },
                  fcoff[] = { 0x63, 0x01 }, fcon[] = { 0xA3, 0x01 }, rls[] = { 0x53, 0x05, 0x0B, 0x00 };
    E[0].raw_n = 0;
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0xEF, -1, unk, sizeof(unk)));
    CHECK(raw_has_mcc(&E[0], 0x11), "NSC for an unknown command");
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0xEF, -1, rpn, sizeof(rpn)));
    CHECK(raw_has_mcc(&E[0], 0x91), "RPN answer");
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0xEF, -1, tst, sizeof(tst)));
    CHECK(raw_has_mcc(&E[0], 0x21), "Test answer");
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0xEF, -1, rls, sizeof(rls)));
    CHECK(raw_has_mcc(&E[0], 0x51), "RLS answer");
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0xEF, -1, fcoff, sizeof(fcoff)));
    E[0].raw_n = 0;
    CHECK(rfcomm_write(&E[0].r, 2, (const uint8_t *)"OK", 2) == 2, "queued");
    CHECK(E[0].raw_n == 0, "nothing sent while flow is off");
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0xEF, -1, fcon, sizeof(fcon)));
    CHECK(raw_has(&E[0], 0x09, 0xEF), "sent after FCon");
    /* a frame with a bad FCS, a short frame, a frame for a DLCI not open (DM) */
    const uint32_t before = E[0].r.fcs_errors;
    n = frame(f, 0x0B, 0xEF, -1, "x", 1);
    f[n - 1] ^= 0x55;
    rfcomm_input(&E[0].r, f, n);
    CHECK(E[0].r.fcs_errors == before + 1, "FCS error counted");
    rfcomm_input(&E[0].r, f, 2);
    E[0].raw_n = 0;
    rfcomm_input(&E[0].r, f, frame(f, 0x1B, 0xEF, -1, "x", 1)); /* DLCI 6 */
    CHECK(raw_has(&E[0], 0x1B, 0x0F), "DM for a DLCI not open");
    /* DISC of the DLC and of the session */
    rfcomm_input(&E[0].r, f, frame(f, 0x0B, 0x53, -1, "", 0));
    CHECK(E[0].closes == 1, "closed by DISC");
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0x53, -1, "", 0));
    CHECK(E[0].sessions_down == 1, "session down");
    printf("RFCOMM against a scripted peer: no PN, no MSC, NSC/RPN/RLS/Test/FCoff/FCon, FCS, DM, DISC\n");

    /* credit flow from a peer that gives 0 credits at first, then some with a UIH */
    memset(&E[0], 0, sizeof(E[0]));
    E[0].raw = true;
    E[0].accept_all = true;
    rfcomm_init(&E[0].r, &ops);
    rfcomm_l2cap_open(&E[0].r, false, 672);
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0x3F, -1, "", 0));
    const uint8_t pn[] = { 0x83, 0x11, 0x02, 0xF0, 0x00, 0x00, 0x7F, 0x00, 0x00, 0x00 };
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0xEF, -1, pn, sizeof(pn)));
    CHECK(raw_has_mcc(&E[0], 0x81), "PN answer");
    rfcomm_input(&E[0].r, f, frame(f, 0x0B, 0x3F, -1, "", 0));
    const uint8_t msc[] = { 0xE3, 0x05, 0x0B, 0x8D };
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0xEF, -1, msc, sizeof(msc)));
    CHECK(E[0].opens == 1, "open after MSC");
    E[0].raw_n = 0;
    rfcomm_write(&E[0].r, 2, (const uint8_t *)"RING", 4);
    bool data_sent = false;
    for (int i = 0; i < E[0].raw_n; i++) {
        data_sent = data_sent || (E[0].rawf[i][0] == 0x09 && E[0].rawf[i][2] > 1);
    }
    CHECK(!data_sent, "no data without credits");
    rfcomm_input(&E[0].r, f, frame(f, 0x0B, 0xFF, 3, "", 0)); /* UIH, P/F: 3 credits */
    data_sent = false;
    for (int i = 0; i < E[0].raw_n; i++) {
        data_sent = data_sent || (E[0].rawf[i][0] == 0x09 && (E[0].rawf[i][2] >> 1) == 4);
    }
    CHECK(data_sent, "data once credits came");
    printf("RFCOMM credits: nothing sent with 0 credits, sent when the peer gave 3\n");
}

/* ==== HFP and HSP: two of ours, the bytes passed straight ==== */

#define OPTIONS (SOFTBR_WITH_CALL_OPTIONS != 0)

typedef struct {
    hfp_t h;
    char  states[256]; /* the calls' events in order: cN the call's state, oN the other one's */
    int   other;
    char  out[16384];
    size_t out_n;
    int   ev[32];
    int   last_value[32];
    char  last_text[64];
    int   audio_up, audio_down;
    uint8_t audio_codec;
    bool  mute; /* sends nothing (a dead peer) */
} hp_t;

static hp_t H[2];
static char g_pipe[2][8192];
static size_t g_pipe_n[2];

static void h_send(void *ctx, const uint8_t *p, size_t n)
{
    hp_t *x = ctx;
    if (x->mute) {
        return;
    }
    if (x->out_n + n < sizeof(x->out)) {
        memcpy(&x->out[x->out_n], p, n);
        x->out_n += n;
        x->out[x->out_n] = '\0';
    }
    const int to = x->other;
    if (to >= 0 && g_pipe_n[to] + n < sizeof(g_pipe[to])) {
        memcpy(&g_pipe[to][g_pipe_n[to]], p, n);
        g_pipe_n[to] += n;
    }
}
static void h_event(void *ctx, hfp_event_t e, int value, const char *text)
{
    hp_t *x = ctx;
    x->ev[e]++;
    x->last_value[e] = value;
    if (e == HFP_EV_CALL || e == HFP_EV_OTHER) {
        const size_t n = strlen(x->states);
        snprintf(&x->states[n], sizeof(x->states) - n, "%c%d ", e == HFP_EV_CALL ? 'c' : 'o', value);
    }
    if (text[0]) {
        snprintf(x->last_text, sizeof(x->last_text), "%s", text);
    }
}
static void h_audio(void *ctx, bool up, uint8_t codec)
{
    hp_t *x = ctx;
    if (up) {
        x->audio_up++;
        x->audio_codec = codec;
    } else {
        x->audio_down++;
    }
}

static void hp_pump(void)
{
    for (int g = 0; g < 1000; g++) {
        bool any = false;
        for (int i = 0; i < 2; i++) {
            if (g_pipe_n[i] > 0) {
                char b[8192];
                const size_t n = g_pipe_n[i];
                memcpy(b, g_pipe[i], n);
                g_pipe_n[i] = 0;
                hfp_input(&H[i].h, (const uint8_t *)b, n);
                any = true;
            }
        }
        if (!any) {
            return;
        }
    }
}

static void hp_init(hfp_role_t r0, hfp_role_t r1)
{
    memset(H, 0, sizeof(H));
    g_pipe_n[0] = g_pipe_n[1] = 0;
    const hfp_ops_t o0 = { &H[0], h_send, h_event, h_audio }, o1 = { &H[1], h_send, h_event, h_audio };
    hfp_init(&H[0].h, r0, &o0);
    hfp_init(&H[1].h, r1, &o1);
    H[0].other = 1;
    H[1].other = 0;
}

static void hp_ticks(int n)
{
    for (int i = 0; i < n; i++) {
        hfp_tick(&H[0].h);
        hfp_tick(&H[1].h);
        hp_pump();
    }
}

/* voice2: the AG could not set the audio up with mSBC (no eSCO from the peer or the link): codec negotiation again,
 * CVSD; a failure with CVSD has nothing after it */
static void test_hfp_msbc_fallback(void)
{
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    hfp_connected(&H[0].h);
    hfp_connected(&H[1].h);
    hp_pump();
    hp_t *ag = &H[0], *hf = &H[1];
    CHECK(hfp_audio_connect(&ag->h), "AG audio request");
    hp_pump();
    CHECK(ag->audio_up == 1 && ag->audio_codec == HFP_CODEC_MSBC, "mSBC first: %d %u", ag->audio_up, ag->audio_codec);
    CHECK(hfp_ag_codec_failed(&ag->h, HFP_CODEC_MSBC), "mSBC failed: again");
    hp_pump();
    CHECK(strstr(ag->out, "+BCS: 1\r\n") != NULL && strstr(hf->out, "AT+BCS=1\r") != NULL, "+BCS: 1, AT+BCS=1");
    CHECK(ag->audio_up == 2 && ag->audio_codec == HFP_CODEC_CVSD && hf->h.codec == HFP_CODEC_CVSD,
          "CVSD next: %d %u %u", ag->audio_up, ag->audio_codec, hf->h.codec);
    CHECK(!hfp_ag_codec_failed(&ag->h, HFP_CODEC_CVSD), "nothing after CVSD");
    CHECK(hfp_audio_connect(&hf->h), "HF audio request");
    hp_pump();
    CHECK(ag->audio_up == 3 && ag->audio_codec == HFP_CODEC_CVSD, "mSBC left out for the SLC: %u", ag->audio_codec);
    hfp_disconnected(&H[0].h);
    hfp_disconnected(&H[1].h);
    hfp_connected(&H[0].h);
    hfp_connected(&H[1].h);
    hp_pump();
    CHECK(hfp_audio_connect(&ag->h), "AG audio request on a new SLC");
    hp_pump();
    CHECK(ag->audio_codec == HFP_CODEC_MSBC, "mSBC again on a new SLC: %u", ag->audio_codec);
    printf("HFP AG: mSBC refused, CVSD next (+BCS: 1), mSBC left out until the next SLC\n");
}

static void test_hfp_pair(bool msbc_both)
{
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    if (!msbc_both) {
        hfp_set_codecs(&H[1].h, 1u << HFP_CODEC_CVSD);
    }
    hfp_connected(&H[0].h);
    hfp_connected(&H[1].h);
    hp_pump();
    hp_t *ag = &H[0], *hf = &H[1];
    CHECK(ag->h.slc && hf->h.slc, "SLC up: AG %d HF %d", ag->h.slc, hf->h.slc);
    CHECK(ag->ev[HFP_EV_CONNECTED] == 1 && hf->ev[HFP_EV_CONNECTED] == 1, "connected events");
    CHECK(strstr(hf->out, OPTIONS ? "AT+BRSF=446\r" : "AT+BRSF=180\r") &&
          strstr(ag->out, OPTIONS ? "+BRSF: 1889\r\n" : "+BRSF: 864\r\n"), "BRSF exchange");
    CHECK(strstr(hf->out, msbc_both ? "AT+BAC=1,2\r" : "AT+BAC=1\r") != NULL, "BAC");
    CHECK(strstr(hf->out, "AT+CIND=?\r") && strstr(hf->out, "AT+CIND?\r") && strstr(hf->out, "AT+CMER=3,0,0,1\r"),
          "CIND, CMER");
    CHECK(hf->h.ind.call == 2 && hf->h.ind.callsetup == 3 && hf->h.ind.battchg == 7, "indicator map %u %u %u",
          hf->h.ind.call, hf->h.ind.callsetup, hf->h.ind.battchg);
    CHECK((strstr(hf->out, "AT+CHLD=?\r") != NULL) == OPTIONS, "CHLD only with three-way calling");
    CHECK(ag->h.cmee && ag->h.clip, "CMEE and CLIP set");
    CHECK(ag->ev[HFP_EV_SPK_GAIN] == 1 && ag->last_value[HFP_EV_SPK_GAIN] == 12, "HF's speaker gain at the AG");

    /* the HF asks for audio: codec negotiation, then the AG sets it up */
    CHECK(hfp_audio_connect(&hf->h), "HF audio request");
    hp_pump();
    const uint8_t want = msbc_both ? HFP_CODEC_MSBC : HFP_CODEC_CVSD;
    CHECK(strstr(hf->out, "AT+BCC\r") != NULL, "BCC");
    CHECK(ag->audio_up == 1 && ag->audio_codec == want, "AG audio up %d codec %u", ag->audio_up, ag->audio_codec);
    CHECK(hf->h.codec == want && hf->ev[HFP_EV_CODEC] == 1, "HF codec %u", hf->h.codec);
    hfp_audio_state(&ag->h, true);
    hfp_audio_state(&hf->h, true);

    /* an incoming call: RING with the number, answered by the HF; then ended by the HF */
    hfp_audio_state(&ag->h, false);
    hfp_audio_state(&hf->h, false);
    CHECK(hfp_ag_incoming(&ag->h, "5551234"), "incoming");
    hp_pump();
    CHECK(hf->ev[HFP_EV_RING] == 1 && hf->ev[HFP_EV_CLIP] == 1 && strcmp(hf->h.number, "5551234") == 0, "RING, CLIP");
    CHECK(hf->h.call == HFP_CALL_INCOMING, "HF sees the call setup %u", hf->h.call);
    hp_ticks(HFP_RING_TICKS);
    CHECK(hf->ev[HFP_EV_RING] == 2, "RING again %d", hf->ev[HFP_EV_RING]);
    CHECK(hfp_hf_answer(&hf->h), "answer");
    hp_pump();
    CHECK(ag->ev[HFP_EV_ANSWER] == 1 && ag->h.call == HFP_CALL_ACTIVE && hf->h.call == HFP_CALL_ACTIVE,
          "answered: %u %u", ag->h.call, hf->h.call);
    CHECK(ag->audio_up == 2, "audio for the call");
    hfp_audio_state(&ag->h, true);
    CHECK(hfp_set_speaker(&ag->h, 9), "AG volume");
    CHECK(hfp_set_mic(&hf->h, 7), "HF mic");
    hp_pump();
    CHECK(hf->last_value[HFP_EV_SPK_GAIN] == 9 && ag->last_value[HFP_EV_MIC_GAIN] == 7, "volumes");
    CHECK(hfp_hf_hangup(&hf->h), "hangup");
    hp_pump();
    CHECK(ag->ev[HFP_EV_HANGUP] == 1 && ag->h.call == HFP_CALL_IDLE && hf->h.call == HFP_CALL_IDLE, "ended");
    CHECK(ag->audio_down == 1, "audio released");
    hfp_audio_state(&ag->h, false);

    /* an outgoing call from the HF; the AG reports alerting, then the far end answers, then the AG ends it */
    CHECK(hfp_hf_dial(&hf->h, "123"), "dial");
    hp_pump();
    CHECK(ag->ev[HFP_EV_DIAL] == 1 && strcmp(ag->last_text, "123") == 0 && hf->h.call == HFP_CALL_DIALING,
          "dialing: %s %u", ag->last_text, hf->h.call);
    CHECK(hfp_ag_alerting(&ag->h) && hfp_ag_answered(&ag->h), "alerting, answered");
    hp_pump();
    CHECK(hf->h.call == HFP_CALL_ACTIVE, "active %u", hf->h.call);
    CHECK(hfp_ag_ended(&ag->h), "ended by the AG");
    hp_pump();
    CHECK(hf->h.call == HFP_CALL_IDLE && hf->ev[HFP_EV_CALL] >= 5, "idle, call events %d", hf->ev[HFP_EV_CALL]);

    /* commands the AG does not know: ERROR, and the HF goes on */
    CHECK(hfp_send_command(&hf->h, "AT+NREC=0"), "NREC");
    CHECK(hfp_send_command(&hf->h, "AT+XAPL=0000-0000-0100,7"), "vendor");
    CHECK(hfp_send_command(&hf->h, OPTIONS ? "AT+CHLD=1x" : "AT+CHLD=?"), "CHLD");
    hp_pump();
    CHECK(hf->ev[HFP_EV_RESULT] == 3 && hf->last_value[HFP_EV_RESULT] == 1 && ag->h.unknown == 2 + !OPTIONS,
          "three ERRORs: %d results, %u unknown", hf->ev[HFP_EV_RESULT], ag->h.unknown);
    printf("HFP AG <-> HF (%s): SLC, codec %s, audio, RING/CLIP/ATA, VGS/VGM, CHUP, ATD, +CIEV, ERROR for the unknown\n",
           msbc_both ? "both mSBC" : "HF CVSD only", want == HFP_CODEC_MSBC ? "mSBC" : "CVSD");
}

#if SOFTBR_WITH_CALL_OPTIONS
/* What the calls' events were since the last look, on both sides */
static bool states(int i, const char *want)
{
    const bool ok = strcmp(H[i].states, want) == 0;
    if (!ok) {
        printf("  %s: \"%s\", not \"%s\"\n", i ? "HF" : "AG", H[i].states, want);
    }
    H[i].states[0] = '\0';
    return ok;
}
static bool both(const char *ag, const char *hf)
{
    hp_pump();
    const bool a = states(0, ag), b = states(1, hf);
    return a && b;
}
/* What the AG has sent since the last look */
static char *since(int i)
{
    static char b[16384];
    static size_t at[2];
    if (H[i].out_n < at[i]) {
        at[i] = 0u;
    }
    snprintf(b, sizeof(b), "%s", &H[i].out[at[i]]);
    at[i] = H[i].out_n;
    return b;
}

static void options_up(bool vr, bool ring)
{
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    hfp_ag_set_options(&H[0].h, vr, ring);
    hfp_connected(&H[0].h);
    hfp_connected(&H[1].h);
    hp_pump();
    (void)since(0);
    (void)since(1);
}

/* Two calls between two of ours: waiting, held, swapped, joined, a second one dialled (HFP 1.8 4.22). */
static void test_two_calls(void)
{
    options_up(false, false);
    hfp_t *ag = &H[0].h, *hf = &H[1].h;
    CHECK(ag->slc && hf->slc && ag->ccwa && strstr(H[1].out, "AT+BIND=2\r") && strstr(H[1].out, "AT+BIND?\r"),
          "SLC with CHLD and BIND");
    CHECK(!hfp_chld(ag, HFP_CHLD_SWAP) && !hfp_chld(ag, HFP_CHLD_END_CURRENT) && !hfp_chld(ag, HFP_CHLD_END_OTHER) &&
          !hfp_chld(ag, HFP_CHLD_JOIN), "nothing to do without a call");
    CHECK(hfp_ag_incoming(ag, "111") && hfp_ag_answered(ag) && both("c1 c4 ", "c1 c4 "), "the first call");
    hfp_audio_state(ag, true);
    (void)since(0);

    /* a second one waits: refused */
    CHECK(hfp_ag_incoming(ag, "+222") && both("o1 ", "o1 "), "it waits");
    char *s = since(0);
    CHECK(strstr(s, "+CCWA: \"+222\",145\r\n") && strstr(s, "+CIEV: 3,1\r\n") && !strstr(s, "RING"), "CCWA: %s", s);
    CHECK(strcmp(H[1].last_text, "+222") == 0 && strcmp(hf->other_number, "+222") == 0, "its number at the HF");
    CHECK(!hfp_ag_incoming(ag, "333"), "no third call");
    CHECK(hfp_send_command(hf, "AT+CLCC"), "CLCC");
    hp_pump();
    s = since(0);
    CHECK(strstr(s, "+CLCC: 1,1,0,0,0,\"111\",129\r\n") && strstr(s, "+CLCC: 2,1,5,0,0,\"+222\",145\r\n"), "CLCC: %s", s);
    CHECK(hfp_chld(hf, HFP_CHLD_END_OTHER) && both("o0 ", "o0 ") && H[0].last_value[HFP_EV_CHLD] == 0 &&
          H[0].ev[HFP_EV_CHLD] == 1, "refused");
    CHECK(hf->call == HFP_CALL_ACTIVE && H[0].audio_down == 0, "the first call goes on");

    /* again: taken with the answer button, the first one held; swapped, joined, both ended */
    CHECK(hfp_ag_incoming(ag, "222") && both("o1 ", "o1 "), "it waits again");
    (void)since(0);
    CHECK(hfp_hf_answer(hf) && both("o2 ", "o2 ") && strcmp(ag->number, "222") == 0 && strcmp(ag->other_number, "111") == 0,
          "taken, the first on hold: %s %s", ag->number, ag->other_number);
    s = since(0);
    const char *held = strstr(s, "+CIEV: 4,1\r\n"), *setup = strstr(s, "+CIEV: 3,0\r\n");
    CHECK(held && setup && held < setup && !strstr(s, "+CIEV: 2,"), "held, then the end of the set-up: %s", s);
    CHECK(strcmp(hf->number, "222") == 0 && strcmp(hf->other_number, "111") == 0, "the HF's numbers: %s %s", hf->number,
          hf->other_number);
    CHECK(hfp_chld(hf, HFP_CHLD_SWAP) && both("o2 ", "o2 ") && strcmp(ag->number, "111") == 0, "swapped");
    CHECK(strcmp(hf->number, "111") == 0 && strcmp(H[1].last_text, "222") == 0, "the HF's numbers: %s %s", hf->number,
          H[1].last_text);
    s = since(0);
    CHECK(strstr(s, "+CIEV: 4,1\r\n") != NULL, "a swap is told: %s", s);
    CHECK(hfp_send_command(hf, "AT+CLCC"), "CLCC");
    hp_pump();
    s = since(0);
    CHECK(strstr(s, "+CLCC: 1,1,0,0,0,\"111\"") && strstr(s, "+CLCC: 2,1,1,0,0,\"222\""), "CLCC with one held: %s", s);
    CHECK(hfp_chld(hf, HFP_CHLD_JOIN) && both("o3 ", "o0 ") && !hfp_chld(ag, HFP_CHLD_SWAP), "joined");
    CHECK(hfp_hf_hangup(hf) && both("c0 o0 ", "c0 ") && H[0].audio_down == 1, "both ended, audio %d", H[0].audio_down);
    hfp_audio_state(ag, false);

    /* the active call ends while another waits: that one rings */
    CHECK(hfp_ag_incoming(ag, "1") && hfp_ag_answered(ag) && hfp_ag_incoming(ag, "2") && both("c1 c4 o1 ", "c1 c4 o1 "),
          "one waits");
    (void)since(0);
    CHECK(hfp_hf_hangup(hf) && both("c1 o0 ", "c1 o0 ") && strstr(since(0), "RING"), "the waiting one rings");
    CHECK(hfp_hf_answer(hf) && both("c4 ", "c4 ") && strcmp(ag->number, "2") == 0, "and is answered");

    /* a second call dialled: the first on hold; the second is not answered: the first taken back */
    CHECK(hfp_hf_dial(hf, "3") && both("c2 o2 ", "c2 o2 "), "dialled next to it");
    CHECK(H[0].ev[HFP_EV_DIAL] == 1 && strcmp(ag->number, "3") == 0 && strcmp(ag->other_number, "2") == 0, "numbers");
    CHECK(hfp_ag_alerting(ag) && both("c3 ", "c3 "), "alerting");
    CHECK(hfp_ag_ended(ag) && both("c0 ", "") && ag->other == HFP_OTHER_HELD, "not answered");
    hp_ticks(2);
    CHECK(both("", "c0 "), "the HF waits a moment before it says so");
    CHECK(hfp_chld(hf, HFP_CHLD_SWAP) && both("c4 o0 ", "c4 o0 ") && strcmp(ag->number, "2") == 0, "the held one back");
    /* the second one is answered: no moment without a call at the HF */
    CHECK(hfp_ag_outgoing(ag) && hfp_ag_alerting(ag) && hfp_ag_answered(ag) && both("c2 o2 c3 c4 ", "c2 o2 c3 c4 "),
          "dialled by the AG and answered");
    hp_ticks(3);
    CHECK(both("", ""), "and it stays so");
    CHECK(strcmp(hf->other_number, "2") == 0, "the held call's number at the HF: %s", hf->other_number);
    CHECK(hfp_chld(hf, HFP_CHLD_END_CURRENT) && both("o0 ", "o0 ") && ag->call == HFP_CALL_ACTIVE, "back to the first");
    CHECK(strcmp(hf->number, "2") == 0, "and its number: %s", hf->number);
    CHECK(hfp_chld(hf, HFP_CHLD_SWAP) && both("c0 o2 ", ""), "the only call on hold");
    hp_ticks(2);
    CHECK(both("", "c0 o2 "), "told a moment later");
    CHECK(hfp_hf_hangup(hf) && both("o0 ", "o0 "), "a held call hung up");
    CHECK(!ag->call && !ag->other && !hf->call && !hf->other, "no calls left");
    printf("HFP two calls: waiting (+CCWA), refused, taken, swapped, joined, ended; a second one dialled, failed, "
           "answered\n");
}

/* Tones, voice recognition, the in-band ring, battery and indicators, errors with their numbers. */
static void test_call_options(void)
{
    options_up(true, true);
    hfp_t *ag = &H[0].h, *hf = &H[1].h;
    CHECK(!hfp_hf_dtmf(hf, '5'), "no tone without a call");
    /* the ring tone over the audio connection: it goes up with the first ring */
    CHECK(hfp_ag_incoming(ag, "1"), "incoming");
    hp_pump();
    CHECK(H[0].audio_up == 1 && H[1].last_value[HFP_EV_RING] == 1, "in-band ring: audio %d, ring %d", H[0].audio_up,
          H[1].last_value[HFP_EV_RING]);
    hfp_audio_state(ag, true);
    CHECK(hfp_hf_answer(hf), "answer");
    hp_pump();
    CHECK(H[0].audio_up == 1, "the same audio for the call");
    const char *tones = "159*0#ad";
    for (const char *t = tones; *t; t++) {
        CHECK(hfp_hf_dtmf(hf, *t), "tone %c", *t);
        hp_pump();
        CHECK(H[0].last_value[HFP_EV_DTMF] == (*t >= 'a' ? *t - 32 : *t), "tone %c arrives as %c", *t,
              H[0].last_value[HFP_EV_DTMF]);
    }
    CHECK(!hfp_hf_dtmf(hf, 'x') && !hfp_hf_dtmf(hf, '\r'), "not a tone");
    CHECK(!hfp_voice_recognition(ag, true), "no voice recognition during a call");
    CHECK(hfp_voice_recognition(hf, true), "the HF asks all the same");
    hp_pump();
    CHECK(H[1].ev[HFP_EV_VR] == 0 && !hf->vr && strstr(since(0), "+CME ERROR: 3\r\n"), "refused with a reason");
    CHECK(hfp_hf_hangup(hf), "hangup");
    hp_pump();
    hfp_audio_state(ag, false);

    /* audio that is up is not asked for again */
    CHECK(hfp_ag_incoming(ag, "1") && hfp_ag_answered(ag), "a call");
    hfp_audio_state(ag, true);
    hp_pump();
    (void)since(0);
    CHECK(hfp_audio_connect(ag) && !strstr(since(0), "+BCS"), "audio up already");
    CHECK(hfp_ag_ended(ag), "ended");
    hp_pump();
    hfp_audio_state(ag, false);
    H[0].audio_up = 1;
    H[0].audio_down = 1;

    /* voice recognition by the HF, ended by the AG; by the AG, ended with the audio */
    CHECK(hfp_voice_recognition(hf, true), "on");
    hp_pump();
    CHECK(H[0].last_value[HFP_EV_VR] == 1 && H[1].last_value[HFP_EV_VR] == 1 && H[0].audio_up == 2, "on with audio");
    hfp_audio_state(ag, true);
    CHECK(hfp_voice_recognition(ag, false), "off");
    hp_pump();
    CHECK(H[1].last_value[HFP_EV_VR] == 0 && H[0].audio_down == 2, "off, audio released %d", H[0].audio_down);
    hfp_audio_state(ag, false);
    CHECK(hfp_voice_recognition(ag, true), "on by the AG");
    hp_pump();
    CHECK(hf->vr && H[0].audio_up == 3, "at the HF, with audio");
    hfp_audio_state(ag, true);
    hfp_audio_state(ag, false);
    hp_pump();
    CHECK(!ag->vr && !hf->vr && H[0].ev[HFP_EV_VR] == 4 && H[1].ev[HFP_EV_VR] == 4, "ends with the audio: %d %d",
          H[0].ev[HFP_EV_VR], H[1].ev[HFP_EV_VR]);

    /* the battery both ways, signal and roaming; AT+BIA leaves some out */
    CHECK(H[0].ev[HFP_EV_BATTERY] == 0 && hfp_hf_battery(hf, 75), "battery");
    hp_pump();
    CHECK(H[0].last_value[HFP_EV_BATTERY] == 75 && hfp_hf_battery(hf, 75), "75 %%");
    hp_pump();
    CHECK(H[0].ev[HFP_EV_BATTERY] == 1 && !hfp_hf_battery(hf, 101), "told once");
    CHECK(H[1].ev[HFP_EV_IND] == 4 && hfp_ag_indicator(ag, HFP_IND_BATTERY, 2), "four at the start: %d", H[1].ev[HFP_EV_IND]);
    hp_pump();
    CHECK(H[1].last_value[HFP_EV_IND] == ((HFP_IND_BATTERY << 8) | 2) && !hfp_ag_indicator(ag, HFP_IND_SIGNAL, 6), "battery 2");
    CHECK(hfp_send_command(hf, "AT+BIA=1,0,0,0,0,,1"), "BIA");
    hp_pump();
    CHECK(hfp_ag_indicator(ag, HFP_IND_SIGNAL, 1) && hfp_ag_indicator(ag, HFP_IND_ROAM, 1) && hfp_ag_incoming(ag, "1"), "changes");
    hp_pump();
    CHECK(H[1].last_value[HFP_EV_IND] == ((HFP_IND_ROAM << 8) | 1) && hf->call == HFP_CALL_INCOMING,
          "no signal, but roaming and the call: %x", H[1].last_value[HFP_EV_IND]);
    CHECK(hfp_ag_ended(ag), "ended");
    hp_pump();

    /* a new connection: the settings stay, the battery is told again */
    hfp_disconnected(ag);
    hfp_disconnected(hf);
    hfp_connected(ag);
    hfp_connected(hf);
    hp_pump();
    CHECK(H[0].ev[HFP_EV_BATTERY] == 2 && ag->in_band && hf->in_band && ag->inds[HFP_IND_BATTERY] == 2u && ag->ind_off == 0u,
          "kept for the next connection");
    (void)since(0);
    static const char *const bad[] = { "AT+CHLD=4", "AT+CHLD=0", "AT+VTS=1", "AT+BIEV=1,1", "AT+BIEV=2,101", "AT+BVRA=2" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(hfp_send_command(hf, bad[i]), "%s", bad[i]);
        hp_pump();
        CHECK(H[1].last_value[HFP_EV_RESULT] == 1 && strstr(since(0), "+CME ERROR: "), "%s refused", bad[i]);
    }
    /* without the features the AG says no, and an HF that has them does not ask */
    options_up(false, false);
    CHECK(!hfp_voice_recognition(hf, true) && !hf->in_band, "no voice recognition here");
    CHECK(hfp_send_command(hf, "AT+BVRA=1"), "BVRA");
    hp_pump();
    CHECK(H[1].last_value[HFP_EV_RESULT] == 1, "BVRA refused");
    printf("HFP options: tones, in-band ring, voice recognition by either side, battery, indicators with AT+BIA, "
           "+CME ERROR\n");
}

/* Orders of indicators that other gateways use, and HFs that leave out steps. */
static void test_options_scripted(void)
{
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    H[1].other = -1;
    hfp_connected(&H[1].h);
    hp_t *hf = &H[1];
    static const char *const up[] = { "\r\n+BRSF: 1\r\n\r\nOK\r\n",
                                      "\r\n+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3)),(\"callheld\",(0-2))"
                                      "\r\n\r\nOK\r\n",
                                      "\r\n+CIND: 1,1,1,0\r\n\r\nOK\r\n", "\r\nOK\r\n", "\r\n+CHLD: (0,1,2)\r\n\r\nOK\r\n" };
    for (size_t i = 0; i < sizeof(up) / sizeof(up[0]); i++) {
        hfp_input(&hf->h, (const uint8_t *)up[i], strlen(up[i]));
    }
    CHECK(hf->h.slc && !strstr(hf->out, "AT+BIND") && states(1, "c4 o1 "), "connected while a call waits");
    static const struct { const char *in, *want; } step[] = {
        { "+CIEV: 3,0", "o0 " },                 /* the waiting one gave up */
        { "+CCWA: \"77\",129,1", "" },           /* the notice before the indicator */
        { "+CIEV: 3,1", "o1 " },
        { "+CIEV: 3,0", "o0 " },                 /* taken, the set-up's end before callheld */
        { "+CIEV: 4,1", "o2 " },
        { "+CIEV: 2,0", "c0 " },                 /* all ended in an odd order */
        { "+CIEV: 4,0", "o0 " },
        { "+CIEV: 3,1", "c1 " },                 /* an incoming call: answered, the usual order */
        { "+CIEV: 2,1", "c4 " },
        { "+CIEV: 3,0", "" },
        { "+CIEV: 3,2", "c2 " },                 /* a second one dialled, callheld late */
        { "+CIEV: 4,2", "o2 " },
        { "+CIEV: 3,3", "c3 " },
        { "+CIEV: 3,0", "" },                    /* answered: a moment that looks like no active call */
        { "+CIEV: 4,1", "c4 " },
        { "+CIEV: 4,0", "o0 " },
        { "+CIEV: 4,2", "" },                    /* another gateway: callheld before the set-up */
        { "+CIEV: 3,2", "c2 o2 " },
        { "+CIEV: 9,1", "" },                    /* an indicator nobody named */
        { "+CIEV: 4,7", "o0 " },                 /* a value that does not exist */
    };
    for (size_t i = 0; i < sizeof(step) / sizeof(step[0]); i++) {
        char b[64];
        snprintf(b, sizeof(b), "\r\n%s\r\n", step[i].in);
        hfp_input(&hf->h, (const uint8_t *)b, strlen(b));
        CHECK(states(1, step[i].want), "step %u: %s", (unsigned)i, step[i].in);
    }

    /* an HF that says three-way calling and never sends AT+CHLD=? */
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    H[0].other = -1;
    hfp_connected(&H[0].h);
    const char *few = "AT+BRSF=2\rAT+CIND=?\rAT+CIND?\rAT+CMER=3,0,0,1\r";
    hfp_input(&H[0].h, (const uint8_t *)few, strlen(few));
    CHECK(!H[0].h.slc, "it waits for AT+CHLD=?");
    for (unsigned i = 0; i < HFP_CHLD_TICKS; i++) {
        hfp_tick(&H[0].h);
    }
    CHECK(H[0].h.slc && H[0].ev[HFP_EV_CONNECTED] == 1, "and goes on without");
    printf("HFP options against scripted peers: other orders of +CIEV, no AT+CHLD=?\n");
}
#endif

static void test_hsp_pair(void)
{
    hp_init(HFP_ROLE_HSP_AG, HFP_ROLE_HSP_HS);
    hfp_connected(&H[0].h);
    hfp_connected(&H[1].h);
    hp_pump();
    hp_t *ag = &H[0], *hs = &H[1];
    CHECK(ag->h.slc && hs->h.slc && hs->out_n == 0, "HSP: connected, nothing sent");
    /* the headset's button: audio up; the AG rings: the button answers */
    CHECK(hfp_hs_button(&hs->h), "button");
    hp_pump();
    CHECK(strstr(hs->out, "AT+CKPD=200\r") && ag->ev[HFP_EV_BUTTON] == 1 && ag->audio_up == 1 &&
          ag->audio_codec == HFP_CODEC_CVSD, "CKPD: audio %d", ag->audio_up);
    hfp_audio_state(&ag->h, true);
    CHECK(hfp_hs_button(&hs->h), "button 2");
    hp_pump();
    CHECK(ag->audio_down == 1, "button again: audio released");
    hfp_audio_state(&ag->h, false);
    CHECK(hfp_ag_incoming(&ag->h, NULL), "ring");
    hp_pump();
    CHECK(hs->ev[HFP_EV_RING] == 1, "RING");
    CHECK(hfp_hf_answer(&hs->h), "answer by button");
    hp_pump();
    CHECK(ag->h.call == HFP_CALL_ACTIVE && ag->audio_up == 2, "answered, audio");
    CHECK(hfp_set_speaker(&ag->h, 5), "volume");
    hp_pump();
    CHECK(strstr(ag->out, "+VGS=5") && hs->last_value[HFP_EV_SPK_GAIN] == 5, "HSP +VGS=5");
    CHECK(hfp_send_command(&hs->h, "AT+BRSF=0"), "HFP command to an HSP AG");
    hp_pump();
    CHECK(hs->last_value[HFP_EV_RESULT] == 1, "ERROR");
    /* a gain without a value after a line whose rest is still in the buffer; lower case */
    hs->ev[HFP_EV_SPK_GAIN] = 0;
    hfp_input(&hs->h, (const uint8_t *)"\r\n1234515\r\n+VGS\r\n", 18);
    CHECK(hs->ev[HFP_EV_SPK_GAIN] == 0 && hs->h.spk_gain == 5, "+VGS without a value: %u", hs->h.spk_gain);
    hfp_input(&hs->h, (const uint8_t *)"\r\n+vgs: 7\r\n", 12);
    CHECK(hs->h.spk_gain == 7, "+vgs: 7 is the speaker's");
    printf("HSP AG <-> HS: CKPD=200 sets audio up and releases it, RING answered by the button, +VGS=5, ERROR\n");
}

/* The AG side against scripted HF lines: long lines, garbage, lower case, missing CR, AT alone. */
static void test_ag_robust(void)
{
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    H[0].other = -1;
    hfp_connected(&H[0].h);
    hp_t *ag = &H[0];
    const char *lines[] = { "AT\r", "at+brsf=0\r", "\r\n", "garbage\r", "AT+BAC=2\r", "AT+BAC=1,2,7,99\r",
                            "AT+CIND=?\r", "AT+CIND?\r", "AT+CMER=3,0,0,1\r", "AT+CLCC\r", "AT+COPS?\r",
                            "AT+VGS=99\r", "ATA\r", "AT+BCS=2\r" };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        hfp_input(&ag->h, (const uint8_t *)lines[i], strlen(lines[i]));
    }
    CHECK(ag->h.slc, "SLC after a lower case BRSF");
    CHECK(ag->h.errors_sent == 5, "ERROR for garbage, BAC without CVSD, VGS 99, ATA without a call, BCS unasked: %u",
          ag->h.errors_sent);
    CHECK(ag->h.peer_codecs == ((1u << 1) | (1u << 2) | (1u << 7)), "codecs %02X", ag->h.peer_codecs);
    /* a line longer than the buffer: one ERROR, then the next line works */
    char big[600];
    memset(big, 'A', sizeof(big));
    big[sizeof(big) - 1] = '\r';
    const uint32_t e0 = ag->h.errors_sent;
    hfp_input(&ag->h, (const uint8_t *)big, sizeof(big));
    hfp_input(&ag->h, (const uint8_t *)"AT\r", 3);
    CHECK(ag->h.errors_sent == e0 + 1 && strstr(ag->out + ag->out_n - 8, "OK"), "long line: one ERROR, then OK");
    /* bytes one at a time */
    const char *slow = "AT+CMEE=1\r";
    for (size_t i = 0; i < strlen(slow); i++) {
        hfp_input(&ag->h, (const uint8_t *)&slow[i], 1);
    }
    CHECK(ag->h.cmee, "byte at a time");
    /* random bytes: no crash, no stall */
    uint32_t x = 12345u;
    for (int i = 0; i < 20000; i++) {
        x = x * 1103515245u + 12345u;
        uint8_t b = (uint8_t)(x >> 16);
        hfp_input(&ag->h, &b, 1);
    }
    hfp_input(&ag->h, (const uint8_t *)"\rAT\r", 4);
    CHECK(strstr(ag->out + ag->out_n - 8, "OK") != NULL, "answers after noise");
    printf("HFP AG against scripted lines: lower case, garbage, bad values, a 600-byte line, noise: ERROR, never "
           "stalls (%u ERRORs)\n", ag->h.errors_sent);
}

/* The HF against an AG that answers nothing, and one that does not know BRSF or BAC (an old AG). */
static void test_hf_robust(void)
{
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    H[0].mute = true;
    hfp_connected(&H[1].h);
    hp_pump();
    hp_ticks(6 * HFP_CMD_TICKS);
    CHECK(H[1].h.timeouts >= 5 && H[1].h.slc, "silent AG: %u timeouts, SLC %d", H[1].h.timeouts, H[1].h.slc);
    const unsigned silent_timeouts = H[1].h.timeouts;

    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    H[1].other = -1;
    hfp_connected(&H[1].h);
    hp_t *hf = &H[1];
    const char *answers[] = { "\r\nERROR\r\n", /* BRSF */
                              "\r\n+CIND: (\"call\",(0,1)),(\"callsetup\",(0-3)),(\"service\",(0,1))\r\n\r\nOK\r\n",
                              "\r\n+CIND: 1,0,1\r\n\r\nOK\r\n", "\r\nOK\r\n", "\r\nOK\r\n" };
    for (size_t i = 0; i < sizeof(answers) / sizeof(answers[0]); i++) {
        hfp_input(&hf->h, (const uint8_t *)answers[i], strlen(answers[i]));
    }
    CHECK(hf->h.slc, "SLC with an old AG");
    CHECK(strstr(hf->out, "AT+BAC") == NULL, "no BAC to an AG without codec negotiation");
    CHECK(hf->h.ind.call == 1 && hf->h.ind.callsetup == 2 && hf->h.call == HFP_CALL_ACTIVE, "own indicator order");
    const char *more = "\r\n+CIEV: 1,0\r\n\r\n+XYZ: 1\r\n\r\n+BSIR: 0\r\n";
    hfp_input(&hf->h, (const uint8_t *)more, strlen(more));
    CHECK(hf->h.call == HFP_CALL_IDLE, "CIEV with the AG's order");
    printf("HFP HF: a silent AG (%u timeouts, goes on), an AG without BRSF/BAC, its own indicator order\n",
           silent_timeouts);
}

int main(void)
{
    test_fcs();
    test_open_and_data(672, 0);
    test_open_and_data(48, 0);
    test_open_and_data(672, 37);
    test_refuse_and_timeout();
    test_mux_collision();
    test_scripted_peer();
    test_hfp_pair(true);
    test_hfp_pair(false);
    test_hfp_msbc_fallback();
#if SOFTBR_WITH_CALL_OPTIONS
    test_two_calls();
    test_call_options();
    test_options_scripted();
#endif
    test_hsp_pair();
    test_ag_robust();
    test_hf_robust();
    if (g_fail) {
        printf("%d FAILED\n", g_fail);
        return 1;
    }
    printf("rfcomm/hfp: all passed\n");
    return 0;
}
