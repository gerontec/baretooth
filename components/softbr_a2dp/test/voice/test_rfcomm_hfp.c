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

/* The peer asks for the parameters of the very channel that we are opening, and never answers our own question: the
 * attempt still ends. */
static void test_crossed_pn(void)
{
    memset(&E[0], 0, sizeof(E[0]));
    E[0].raw = true;
    E[0].accept_all = true;
    const rfcomm_ops_t ops = { &E[0], w_send, w_accept, w_open, w_close, w_data, w_session };
    rfcomm_init(&E[0].r, &ops);
    rfcomm_l2cap_open(&E[0].r, true, 672);
    CHECK(rfcomm_connect(&E[0].r, 1), "connect");
    uint8_t f[64];
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0x73, -1, "", 0)); /* UA: the session is up, our PN follows */
    CHECK(raw_has_mcc(&E[0], 0x83), "our PN");
    const uint8_t dlci = E[0].rawf[E[0].raw_n - 1][5];
    const uint8_t pn[] = { 0x83, 0x11, dlci, 0xF0, 0x00, 0x00, 0x30, 0x00, 0x00, 0x07 };
    rfcomm_input(&E[0].r, f, frame(f, 0x01, 0xEF, -1, pn, sizeof(pn)));
    CHECK(raw_has_mcc(&E[0], 0x81), "an answer to its PN");
    for (unsigned t = 0; t < 2u * RFCOMM_T1_TICKS + 2u; t++) {
        rfcomm_tick(&E[0].r);
    }
    CHECK(E[0].open_fail == 1 && E[0].opens == 0, "the attempt ends: failed %d", E[0].open_fail);
    /* the same, but it answers ours too: open as ever */
    rfcomm_l2cap_closed(&E[0].r);
    rfcomm_init(&E[0].r, &ops);
    rfcomm_l2cap_open(&E[0].r, true, 672);
    E[0].open_fail = E[0].raw_n = 0;
    CHECK(rfcomm_connect(&E[0].r, 1), "connect");
    rfcomm_input(&E[0].r, f, frame(f, 0x03, 0x73, -1, "", 0));
    rfcomm_input(&E[0].r, f, frame(f, 0x01, 0xEF, -1, pn, sizeof(pn)));
    const uint8_t rsp[] = { 0x81, 0x11, dlci, 0xE0, 0x00, 0x00, 0x30, 0x00, 0x00, 0x05 };
    rfcomm_input(&E[0].r, f, frame(f, 0x01, 0xEF, -1, rsp, sizeof(rsp)));
    const uint8_t addr = (uint8_t)((dlci << 2) | 0x03u);
    CHECK(raw_has(&E[0], addr, 0x3F), "our SABM");
    rfcomm_input(&E[0].r, f, frame(f, addr, 0x73, -1, "", 0));
    const uint8_t msc[] = { 0xE3, 0x05, addr, 0x8D };
    rfcomm_input(&E[0].r, f, frame(f, 0x01, 0xEF, -1, msc, sizeof(msc)));
    for (unsigned t = 0; t < 2u * RFCOMM_T1_TICKS + 2u; t++) {
        rfcomm_tick(&E[0].r);
    }
    CHECK(E[0].opens == 1 && E[0].open_fail == 0, "open: %d, failed %d", E[0].opens, E[0].open_fail);
    const rfcomm_dlc_t before = E[0].r.dlc[0];
    CHECK(before.dlci == dlci && before.n1 == 0x30u && before.tx_credits == 5u, "N1 %u, credits %u", before.n1,
          before.tx_credits);
    rfcomm_input(&E[0].r, f, frame(f, 0x01, 0xEF, -1, pn, sizeof(pn)));
    CHECK(E[0].r.dlc[0].tx_credits == 5u && E[0].r.dlc[0].state == before.state, "a PN for an open channel leaves it: %u",
          E[0].r.dlc[0].tx_credits);
    printf("RFCOMM: the peer's PN for the channel that we open: ours goes on or runs out\n");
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
    char  vr_text[HFP_LINE_MAX];
    char  tag[64];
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
    if (e == HFP_EV_VOICE_TAG) {
        snprintf(x->tag, sizeof(x->tag), "%s", text);
    } else if (e == HFP_EV_VR_TEXT) {
        snprintf(x->vr_text, sizeof(x->vr_text), "%s", text);
    } else if (text[0]) {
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
    CHECK(strstr(hf->out, OPTIONS ? "AT+BRSF=3582\r" : "AT+BRSF=180\r") &&
          strstr(ag->out, OPTIONS ? "+BRSF: 2017\r\n" : "+BRSF: 864\r\n"), "BRSF exchange");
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
    const hfp_options_t o = { .voice_recognition = vr, .in_band_ring = ring };
    hfp_set_options(&H[0].h, &o);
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
    CHECK(ag->slc && hf->slc && ag->ccwa && strstr(H[1].out, "AT+BIND=1,2\r") && strstr(H[1].out, "AT+BIND?\r"),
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
    CHECK(hfp_chld(hf, HFP_CHLD_JOIN) && both("o3 ", "o3 ") && !hfp_chld(ag, HFP_CHLD_SWAP), "joined");
    CHECK(hfp_hf_hangup(hf) && both("c0 o0 ", "c0 o0 ") && H[0].audio_down == 1, "both ended, audio %d", H[0].audio_down);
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

/* A call and another one joined to it, on both sides */
static void join_two(void)
{
    hfp_t *ag = &H[0].h, *hf = &H[1].h;
    CHECK(hfp_ag_incoming(ag, "111") && hfp_ag_answered(ag) && hfp_ag_incoming(ag, "222"), "two calls");
    hp_pump();
    CHECK(hfp_hf_answer(hf), "taken");
    hp_pump();
    CHECK(hfp_chld(hf, HFP_CHLD_JOIN), "joined");
    hp_pump();
    CHECK(states(0, "c1 c4 o1 o2 o3 ") && states(1, "c1 c4 o1 o2 o3 "), "joined on both sides");
    CHECK(strcmp(hf->number, "222") == 0 && strcmp(hf->other_number, "111") == 0 && hf->idx == 2u && hf->other_idx == 1u,
          "%s (%u) with %s (%u)", hf->number, hf->idx, hf->other_number, hf->other_idx);
    hfp_audio_state(ag, true);
    (void)since(0);
    (void)since(1);
}

/* The list of calls (+CLCC): numbers that the indicators do not bring, joined calls and one of them alone
 * (AT+CHLD=1<idx>, 2<idx>), calls connected with each other. */
static void test_call_list(void)
{
    options_up(false, false);
    hfp_t *ag = &H[0].h, *hf = &H[1].h;
    CHECK((ag->peer_features & HFP_HFF_ECC) && (hf->peer_features & HFP_AGF_ECC), "enhanced call control on both sides");
    CHECK(!hfp_chld(hf, HFP_CHLD_END_ONE) && !hfp_chld(hf, HFP_CHLD_PRIVATE) && !hfp_chld(ag, HFP_CHLD_PRIVATE) &&
          !hfp_chld(ag, HFP_CHLD_CONNECT) && !hfp_chld(ag, HFP_CHLD_END_ONE), "nothing to do without calls");

    /* the current one goes on alone, joined again; then the other one */
    join_two();
    CHECK(hfp_chld(hf, HFP_CHLD_PRIVATE) && both("o2 ", "o2 ") && H[0].last_value[HFP_EV_CHLD] == HFP_CHLD_PRIVATE &&
          strstr(since(1), "AT+CHLD=22\r"), "private with the current one");
    CHECK(strcmp(ag->number, "222") == 0 && strcmp(hf->number, "222") == 0 && strcmp(hf->other_number, "111") == 0,
          "%s, held %s", hf->number, hf->other_number);
    CHECK(!hfp_chld(hf, HFP_CHLD_PRIVATE), "only of joined calls");
    CHECK(hfp_chld(hf, HFP_CHLD_JOIN) && both("o3 ", "o3 "), "joined again");
    (void)since(1);
    CHECK(hfp_chld(hf, HFP_CHLD_PRIVATE_OTHER) && both("o2 ", "o2 ") && strstr(since(1), "AT+CHLD=21\r") &&
          strcmp(ag->number, "111") == 0, "private with the other one");
    CHECK(strcmp(hf->number, "111") == 0 && strcmp(hf->other_number, "222") == 0 && hf->idx == 1u && hf->other_idx == 2u,
          "%s, held %s", hf->number, hf->other_number);
    /* AT+CHLD=2<idx> of the held one swaps, 1<idx> ends it */
    CHECK(hfp_send_command(hf, "AT+CHLD=22") && both("o2 ", "o2 ") && H[0].last_value[HFP_EV_CHLD] == HFP_CHLD_SWAP &&
          strcmp(hf->number, "222") == 0, "swapped by its number");
    CHECK(hfp_send_command(hf, "AT+CHLD=22") && both("", "") && H[1].last_value[HFP_EV_RESULT] == 1, "it is alone already");
    CHECK(hfp_send_command(hf, "AT+CHLD=11") && both("o0 ", "o0 ") && H[0].last_value[HFP_EV_CHLD] == HFP_CHLD_END_OTHER &&
          strcmp(hf->number, "222") == 0, "the held one ended by its number: %s", hf->number);
    CHECK(hfp_hf_hangup(hf) && both("c0 ", "c0 "), "ended");
    hfp_audio_state(ag, false);

    /* one of two joined ones ends: no indicator says so, the HF sees it in the list */
    join_two();
    CHECK(hfp_chld(hf, HFP_CHLD_END_ONE) && both("o0 ", "o0 ") && strstr(since(1), "AT+CHLD=12\r") &&
          H[0].last_value[HFP_EV_CHLD] == HFP_CHLD_END_ONE, "the current one ended");
    CHECK(strcmp(ag->number, "111") == 0 && strcmp(hf->number, "111") == 0 && hf->idx == 1u && H[0].audio_down == 1 &&
          strcmp(H[1].last_text, "111") == 0, "%s goes on, and the caller hears of it", hf->number);
    CHECK(hfp_hf_hangup(hf) && both("c0 ", "c0 "), "ended");
    hfp_audio_state(ag, false);
    join_two();
    CHECK(hfp_chld(hf, HFP_CHLD_END_OTHER) && both("o0 ", "o0 ") && strstr(since(1), "AT+CHLD=11\r") &&
          strcmp(ag->number, "222") == 0 && strcmp(hf->number, "222") == 0, "the other one ended");
    CHECK(hfp_hf_hangup(hf) && both("c0 ", "c0 "), "ended");
    hfp_audio_state(ag, false);
    join_two();
    CHECK(hfp_send_command(hf, "AT+CHLD=0") && both("", "") && H[1].last_value[HFP_EV_RESULT] == 1, "none is held");
    CHECK(hfp_chld(ag, HFP_CHLD_END_ONE) && both("o0 ", ""), "ended on the phone");
    hp_ticks(HFP_LIST_TICKS);
    CHECK(both("", "o0 ") && strcmp(hf->number, "111") == 0, "seen within %u ticks", (unsigned)HFP_LIST_TICKS);
    (void)since(1);
    hp_ticks(3 * (int)HFP_LIST_TICKS);
    CHECK(since(1)[0] == '\0', "no more questions with one call");
    CHECK(hfp_hf_hangup(hf) && both("c0 ", "c0 "), "ended");
    hfp_audio_state(ag, false);

    /* connected with each other: we are out, joined or with one held */
    join_two();
    int down = H[0].audio_down;
    CHECK(hfp_chld(hf, HFP_CHLD_CONNECT) && both("c0 o0 ", "c0 o0 ") && H[0].audio_down == down + 1, "both without us");
    hfp_audio_state(ag, false);
    CHECK(hfp_ag_incoming(ag, "1") && hfp_ag_answered(ag) && hfp_ag_incoming(ag, "2"), "two calls");
    CHECK(!hfp_chld(ag, HFP_CHLD_CONNECT) && hfp_chld(ag, HFP_CHLD_SWAP) && hfp_chld(ag, HFP_CHLD_CONNECT), "one held");
    hp_pump();
    CHECK(!ag->call && !ag->other && !hf->call && !hf->other && hf->number[0] == '\0', "no calls left");
    H[0].states[0] = H[1].states[0] = '\0';

    /* one ends next to a held or a waiting one; numbers that no call has; one that rings next to a held one */
    CHECK(hfp_ag_incoming(ag, "1") && hfp_ag_answered(ag) && hfp_ag_incoming(ag, "2") && both("c1 c4 o1 ", "c1 c4 o1 "), "two");
    CHECK(hfp_chld(ag, HFP_CHLD_END_ONE) && both("c1 o0 ", "c1 o0 ") && strcmp(ag->number, "2") == 0, "the waiting one rings");
    CHECK(hfp_hf_answer(hf) && both("c4 ", "c4 ") && hfp_chld(hf, HFP_CHLD_SWAP), "answered, put on hold");
    hp_ticks(3);
    CHECK(both("c0 o2 ", "c0 o2 ") && hfp_ag_incoming(ag, "3") && both("c1 ", "c1 "), "a third one rings");
    for (int i = 1; i <= 3; i++) {
        char b[32];
        snprintf(b, sizeof(b), "AT+CHLD=1%d", i);
        CHECK(hfp_send_command(hf, b) && both("", "") && H[1].last_value[HFP_EV_RESULT] == 1, "%s while it rings", b);
    }
    CHECK(hfp_hf_answer(hf) && both("c4 ", "c4 ") && strcmp(hf->number, "3") == 0 && strcmp(hf->other_number, "2") == 0,
          "%s, held %s", hf->number, hf->other_number);
    CHECK(hfp_send_command(hf, "AT+CHLD=13") && both("", "") && H[1].last_value[HFP_EV_RESULT] == 1, "there is no call 3");
    CHECK(hfp_chld(ag, HFP_CHLD_END_ONE) && both("c0 ", "c0 "), "the current one ends, the other one stays on hold");
    CHECK(hfp_hf_hangup(hf) && both("o0 ", "o0 "), "and that one too");

    /* a ringing call: the numbers of the list do not refuse it by mistake */
    CHECK(hfp_ag_incoming(ag, "1") && both("c1 ", "c1 "), "rings");
    CHECK(hfp_send_command(hf, "AT+CHLD=11") && both("", "") && H[1].last_value[HFP_EV_RESULT] == 1, "not an active one");
    CHECK(hfp_hf_hangup(hf) && both("c0 ", "c0 "), "refused");
    static const char *const bad[] = { "AT+CHLD=5", "AT+CHLD=10", "AT+CHLD=20", "AT+CHLD=31", "AT+CHLD=111", "AT+CHLD=1x",
                                       "AT+CHLD=01", "AT+CHLD=" };
    CHECK(hfp_ag_incoming(ag, "1") && hfp_ag_answered(ag) && both("c1 c4 ", "c1 c4 "), "a call");
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(hfp_send_command(hf, bad[i]) && both("", "") && H[1].last_value[HFP_EV_RESULT] == 1, "%s refused", bad[i]);
    }

    /* connected during a call: whose it is */
    hfp_disconnected(hf);
    H[1].last_text[0] = H[1].states[0] = '\0';
    H[1].ev[HFP_EV_CLIP] = 0;
    ag->slc = false;
    hfp_connected(hf);
    hp_pump();
    CHECK(states(1, "c4 ") && strcmp(hf->number, "1") == 0 && H[1].ev[HFP_EV_CLIP] == 1, "the number of the call that runs");

    /* a gateway that has no list is not asked */
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    H[0].h.local_features &= (uint16_t)~(HFP_AGF_ECS | HFP_AGF_ECC);
    hfp_connected(&H[0].h);
    hfp_connected(&H[1].h);
    hp_pump();
    CHECK(hfp_ag_incoming(ag, "1") && hfp_ag_answered(ag) && hfp_ag_incoming(ag, "2") && hfp_chld(ag, HFP_CHLD_SWAP), "two");
    hp_pump();
    CHECK(hfp_chld(hf, HFP_CHLD_JOIN), "joined");
    hp_pump();
    hp_ticks(30);
    CHECK(!strstr(H[1].out, "+CLCC") && hf->other == HFP_OTHER_NONE && !hfp_chld(hf, HFP_CHLD_END_ONE), "one call for the HF");
    printf("HFP list of calls: numbers, joined calls, one of them alone or ended (AT+CHLD=1x, 2x), connected (4)\n");
}

/* Echo cancelling and the network's name */
static void test_echo_and_network(void)
{
    for (unsigned m = 0; m < 4u; m++) {
        hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
        const hfp_options_t o0 = { .echo_cancelling = (m & 1u) != 0u, .network = m == 0u ? NULL : "Net \"of\" the\r whole world" };
        const hfp_options_t o1 = { .echo_cancelling = (m & 2u) != 0u, .network = "not an AG's" };
        hfp_set_options(&H[0].h, &o0);
        hfp_set_options(&H[1].h, &o1);
        const hfp_options_t all = { .voice_recognition = true, .vr_status = true, .in_band_ring = true, .echo_cancelling = true };
        const uint16_t f0 = H[0].h.local_features, f1 = H[1].h.local_features;
        hfp_set_options(&H[0].h, &all);
        hfp_set_options(&H[1].h, &all);
        CHECK(H[0].h.local_features == (f0 | HFP_AGF_VR | HFP_AGF_VR_STATE | HFP_AGF_VR_TEXT | HFP_AGF_INBAND_RING |
                                        HFP_AGF_ECNR) &&
              H[1].h.local_features == (f1 | HFP_HFF_ECNR), "all of it");
        hfp_set_options(&H[0].h, &o0);
        hfp_set_options(&H[1].h, &o1);
        CHECK(H[0].h.local_features == f0 && H[1].h.local_features == f1, "and back");
        for (int again = 1; again <= 2; again++) {
            hfp_connected(&H[0].h);
            hfp_connected(&H[1].h);
            hp_pump();
            CHECK(H[0].h.slc && H[1].h.slc && H[1].ev[HFP_EV_NETWORK] == again, "the network, connection %d", again);
            CHECK(strcmp(H[1].last_text, m == 0u ? "Soft-BR" : "Net of the whole") == 0, "\"%s\"", H[1].last_text);
            CHECK(H[0].ev[HFP_EV_ECHO] == (m == 3u ? again : 0) && H[0].last_value[HFP_EV_ECHO] == 0, "echo: %d with %u",
                  H[0].ev[HFP_EV_ECHO], m);
        }
        CHECK(hfp_send_command(&H[1].h, "AT+NREC=1"), "NREC");
        hp_pump();
        CHECK(H[1].last_value[HFP_EV_RESULT] == ((m & 1u) ? 0 : 1) && H[0].last_value[HFP_EV_ECHO] == ((m & 1u) ? 1 : 0),
              "on again, if it has it");
        CHECK(hfp_send_command(&H[1].h, "AT+NREC=2"), "NREC");
        hp_pump();
        CHECK(H[1].last_value[HFP_EV_RESULT] == 1, "no such value");
        const int names = H[1].ev[HFP_EV_NETWORK];
        CHECK(hfp_ag_indicator(&H[0].h, HFP_IND_SERVICE, 0) && hfp_ag_indicator(&H[0].h, HFP_IND_SERVICE, 1) &&
              hfp_ag_indicator(&H[0].h, HFP_IND_SIGNAL, 2), "the network goes and comes");
        hp_pump();
        CHECK(H[1].ev[HFP_EV_NETWORK] == names + 1, "asked for again: %d", H[1].ev[HFP_EV_NETWORK] - names);
    }
    printf("HFP echo cancelling (AT+NREC) with each side having it or not, the network's name (AT+COPS)\n");
}

/* A phone's lists: three calls, odd lines, lists that come too late. */
static void list_in(const char *s)
{
    hfp_input(&H[1].h, (const uint8_t *)s, strlen(s));
}
static void test_list_scripted(void)
{
    options_up(false, false);
    hfp_t *hf = &H[1].h;
    H[1].other = -1; /* the phone is ours to play from here */
    H[1].out_n = 0;
    list_in("\r\n+CIEV: 2,1\r\n");
    CHECK(states(1, "c4 ") && strcmp(H[1].out, "AT+CLCC\r") == 0, "asked: %s", H[1].out);
    /* three joined and one held: the first active one, and the held one */
    list_in("\r\n+CIEV: 4,1\r\n");
    CHECK(states(1, "o2 "), "one held");
    list_in("\r\n+CLCC: 4,0,0,0,1,\"40\",129\r\n\r\n+CLCC: 5,0,0,0,1,\"50\",129\r\n\r\n+CLCC: 6,0,0,0,1,\"60\",129\r\n"
            "\r\n+CLCC: 7,1,1,0,0,\"+70\",145,\"Name\"\r\n\r\nOK\r\n");
    CHECK(strcmp(hf->number, "40") == 0 && hf->idx == 4u && strcmp(hf->other_number, "+70") == 0 && hf->other_idx == 7u &&
          states(1, "o2 "), "%s, held %s", hf->number, hf->other_number);
    /* held ones before the active one, a number that is withheld */
    list_in("\r\n+CLCC: 1,1,1,0,0,\"10\",129\r\n\r\n+CLCC: 2,1,0,0,0\r\n\r\nOK\r\n");
    CHECK(hf->number[0] == '\0' && hf->idx == 2u && strcmp(hf->other_number, "10") == 0 && states(1, "o2 "), "withheld");
    /* a list from before the last indicator changes nothing */
    list_in("\r\n+CIEV: 4,0\r\n");
    CHECK(states(1, "o0 "), "the held one ended");
    list_in("\r\n+CLCC: 9,1,4,0,0,\"99\",129\r\n\r\n+CLCC: 8,1,1,0,0,\"88\",129\r\n\r\nOK\r\n");
    CHECK(hf->number[0] == '\0' && hf->idx == 0u && hf->other_idx == 0u && states(1, ""), "not ours: %s", hf->number);
    CHECK(hfp_send_command(hf, "AT+CLCC"), "asked");
    list_in("\r\n+CLCC: 2,1,0,0,0,\"21\",129\r\n\r\nOK\r\n");
    CHECK(strcmp(hf->number, "21") == 0 && hf->idx == 2u && states(1, ""), "the one that is left: %s", hf->number);
    /* nonsense before the call; no line at all; a line with the number withheld: what we had stays */
    static const char *const lists[] = {
        ("\r\n+CLCC:\r\n\r\n+CLCC: x,0,0,0,0,\"1\",129\r\n\r\n+CLCC: 0,0,0,0,0,\"1\",129\r\n\r\n+CLCC: 10,0,0,0,0,\"1\",129"
        "\r\n\r\n+CLCC: 1,0,7,0,0,\"1\",129\r\n\r\n+CLCC: 1,0,256,0,0,\"1\",129\r\n\r\n+CLCC: 3\r\n\r\n+CLCC: 2,1,0,0,0,\"22\",129\r\n\r\nOK\r\n"),
        "\r\nOK\r\n", "\r\n+CLCC: 2,1,0,0,0\r\n\r\nOK\r\n",
        "\r\n+CLCC: 2,1,0,0,0,\"22\",129\r\n\r\n+CLCC: 3,1,5,0,0,\"33\",129\r\n\r\nOK\r\n", /* 3: no indicator had it */
        "\r\n+CLCC: 4,1,0,0,0,\"44\",129\r\n\r\nERROR\r\n",
    };
    for (size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++) {
        CHECK(hfp_send_command(hf, "AT+CLCC"), "asked");
        list_in(lists[i]);
        CHECK(states(1, "") && strcmp(hf->number, "22") == 0 && hf->idx == 2u, "list %u: %s", (unsigned)i, hf->number);
    }
    /* one that waits, before the active one in the list */
    list_in("\r\n+CCWA: \"\",128\r\n\r\n+CIEV: 3,1\r\n");
    CHECK(states(1, "o1 ") && hf->other_number[0] == '\0', "it waits");
    list_in("\r\n+CLCC: 1,1,5,0,0,\"55\",129\r\n\r\n+CLCC: 2,1,0,0,0,\"22\",129\r\n\r\nOK\r\n");
    CHECK(states(1, "o1 ") && strcmp(hf->other_number, "55") == 0 && strcmp(hf->number, "22") == 0, "%s waits", hf->other_number);
    /* taken: a held one before two joined ones */
    list_in("\r\n+CIEV: 4,1\r\n\r\n+CIEV: 3,0\r\n");
    CHECK(states(1, "o2 "), "held");
    list_in("\r\n+CLCC: 2,1,1,0,0,\"22\",129\r\n\r\n+CLCC: 1,1,0,0,1,\"55\",129\r\n\r\n+CLCC: 3,1,0,0,1,\"33\",129\r\n\r\nOK\r\n");
    CHECK(states(1, "") && strcmp(hf->number, "55") == 0 && strcmp(hf->other_number, "22") == 0 && hf->idx == 1u &&
          hf->other_idx == 2u, "%s, held %s", hf->number, hf->other_number);
    /* one more that waits, after the held one: which stays the other call */
    CHECK(hfp_send_command(hf, "AT+CLCC"), "asked");
    list_in("\r\n+CLCC: 1,1,0,0,0,\"55\",129\r\n\r\n+CLCC: 2,1,1,0,0,\"23\",129\r\n\r\n+CLCC: 3,1,5,0,0,\"33\",129\r\n\r\nOK\r\n");
    CHECK(strcmp(hf->other_number, "23") == 0 && hf->other_idx == 2u && states(1, "o2 "), "held %s", hf->other_number);
    CHECK(hfp_send_command(hf, "AT+CLCC"), "asked");
    list_in("\r\n+CLCC: 1,1,0,0,0,\"55\",129\r\n\r\n+CLCC: 2,1,1,0,0,\"22\",129\r\n\r\nOK\r\n");
    CHECK(strcmp(hf->other_number, "22") == 0 && states(1, "o2 "), "held %s", hf->other_number);
    /* swapped, then joined before the list came: the current one stays that */
    H[1].out_n = 0;
    list_in("\r\n+CIEV: 4,1\r\n");
    CHECK(states(1, "o2 ") && strcmp(hf->number, "22") == 0 && strcmp(H[1].out, "AT+CLCC\r") == 0, "swapped, and asked");
    CHECK(hfp_chld(hf, HFP_CHLD_JOIN), "to be joined");
    list_in("\r\n+CIEV: 4,0\r\n\r\n+CLCC: 1,1,0,0,1,\"55\",129\r\n\r\n+CLCC: 2,1,0,0,1,\"22\",129\r\n\r\nOK\r\n\r\nOK\r\n");
    CHECK(states(1, "o3 ") && strcmp(hf->number, "22") == 0 && hf->idx == 2u && hf->other_idx == 1u, "joined: %s", hf->number);
    /* joined ones stay so through a repeated indicator, an empty list and a broken one; one question every few seconds */
    list_in("\r\nOK\r\n\r\nOK\r\n\r\n+CIEV: 4,0\r\n\r\n+CIEV: 2,1\r\n");
    H[1].out_n = 0;
    for (int i = 0; i < 3 * (int)HFP_LIST_TICKS; i++) {
        hfp_tick(hf);
        list_in(i < 15 ? "\r\nOK\r\n" : "\r\n+CLCC: 1,1,0,0,0,\"55\",129\r\n\r\nERROR\r\n");
    }
    CHECK(states(1, "") && hf->other == HFP_OTHER_JOINED && H[1].out_n == 3u * strlen("AT+CLCC\r"), "still joined: %s", H[1].out);
    /* the caller's commands go before our questions */
    CHECK(hfp_send_command(hf, "AT+CLCC") && hfp_hf_dtmf(hf, '1') && hfp_hf_dtmf(hf, '2'), "two tones wait");
    list_in("\r\n+CIEV: 1,1\r\n");
    H[1].out_n = 0;
    list_in("\r\nOK\r\n\r\nOK\r\n\r\nOK\r\n");
    CHECK(strcmp(H[1].out, "AT+VTS=1\rAT+VTS=2\rAT+COPS?\r") == 0, "in order: %s", H[1].out);
    list_in("\r\nOK\r\n\r\n+CIEV: 2,0\r\n");
    CHECK(states(1, "c0 o0 "), "all ended");
    list_in("\r\n+CIEV: 2,1\r\n\r\n+CLCC: 2,1,0,0,0,\"22\",129\r\n\r\nOK\r\n");
    CHECK(states(1, "c4 ") && strcmp(hf->number, "22") == 0, "a new one");
    /* joined on the phone, then one leaves: the one that stays is the current one, with a number again */
    CHECK(hfp_send_command(hf, "AT+CLCC"), "asked");
    list_in("\r\n+CLCC: 1,0,0,0,1,\"11\",129\r\n\r\n+CLCC: 2,0,0,0,1,\"22\",129\r\n\r\nOK\r\n");
    CHECK(states(1, "o3 ") && strcmp(hf->number, "22") == 0 && strcmp(hf->other_number, "11") == 0 && hf->idx == 2u,
          "the current one stays current: %s", hf->number);
    H[1].out_n = 0;
    hp_ticks(HFP_LIST_TICKS);
    CHECK(strcmp(H[1].out, "AT+CLCC\r") == 0, "another look");
    list_in("\r\n+CLCC: 1,0,0,0,0,\"11\",129\r\n\r\nOK\r\n");
    CHECK(states(1, "o0 ") && strcmp(hf->number, "11") == 0 && hf->idx == 1u && hf->other_number[0] == '\0', "11 stays");
    /* all over while a list is asked for: no question after it */
    CHECK(hfp_send_command(hf, "AT+CLCC"), "asked");
    list_in("\r\n+CIEV: 4,1\r\n\r\n+CIEV: 4,0\r\n\r\n+CIEV: 2,0\r\n");
    H[1].out_n = 0;
    H[1].out[0] = '\0';
    list_in("\r\nOK\r\n");
    CHECK(H[1].out_n == 0u && states(1, "o2 o0 c0 ") && hf->idx == 0u, "nothing left to ask: %s", H[1].out);
    printf("HFP lists of a scripted phone: three joined and one held, withheld, late and broken ones\n");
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
    static const char *const bad[] = { "AT+CHLD=4", "AT+CHLD=0", "AT+VTS=1", "AT+BIEV=1,2", "AT+BIEV=1,", "AT+BIEV=3,1",
                                      "AT+BIEV=2,101", "AT+BVRA=2", "AT+BVRA=3" };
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
                                      ("\r\n+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3)),(\"callheld\",(0-2))"
                                       "\r\n\r\nOK\r\n"),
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
    /* a headset that sets the audio up and releases it by itself: the button does the other thing each time */
    hfp_audio_state(&ag->h, true);
    CHECK(hfp_hs_button(&hs->h), "button 3");
    hp_pump();
    CHECK(ag->audio_down == 2 && ag->audio_up == 1, "the headset's own audio released: %d", ag->audio_down);
    hfp_audio_state(&ag->h, false);
    hfp_audio_state(&ag->h, true);
    hfp_audio_state(&ag->h, false);
    CHECK(hfp_hs_button(&hs->h), "button 4");
    hp_pump();
    CHECK(ag->audio_down == 2 && ag->audio_up == 2, "audio again: %d", ag->audio_up);
    hfp_audio_state(&ag->h, true);
    CHECK(hfp_audio_disconnect(&ag->h), "released");
    hfp_audio_state(&ag->h, false);
    ag->audio_up   = 1;
    ag->audio_down = 1;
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

static void feed(int i, const char *s)
{
    hfp_input(&H[i].h, (const uint8_t *)s, strlen(s));
    hp_pump();
}

static int count_of(const char *s, const char *what)
{
    int n = 0;
    for (const char *p = strstr(s, what); p; p = strstr(p + 1, what)) {
        n++;
    }
    return n;
}

static void pair_up(uint8_t hf_codecs)
{
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    hfp_set_codecs(&H[1].h, hf_codecs);
    hfp_connected(&H[0].h);
    hfp_connected(&H[1].h);
    hp_pump();
    H[0].out_n = 0u;
    H[0].out[0] = '\0';
}

#if SOFTBR_WITH_CALL_OPTIONS
#define VR_TEXT(id, kind, op) (int)(((unsigned)(id) << 16) | ((kind) << 8) | (op))

static void vr_up(bool status, uint16_t ag_without, uint16_t hf_without)
{
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    const hfp_options_t o = { .voice_recognition = true, .vr_status = status };
    hfp_set_options(&H[0].h, &o);
    H[0].h.local_features &= (uint16_t)~ag_without;
    H[1].h.local_features &= (uint16_t)~hf_without;
    hfp_connected(&H[0].h);
    hfp_connected(&H[1].h);
    hp_pump();
    CHECK(!strstr(H[1].out, "AT+BIEV"), "no battery level and no safety mode when nobody gave one");
    H[0].out_n = H[1].out_n = 0u;
    H[0].out[0] = H[1].out[0] = '\0';
}

static void audio_both(bool on)
{
    hfp_audio_state(&H[0].h, on);
    hfp_audio_state(&H[1].h, on);
    hp_pump();
}

/* What voice recognition does and what it heard and says (HFP 1.8 "enhanced voice recognition status", "voice
 * recognition text"). */
static void test_vr_status(void)
{
    vr_up(true, 0u, 0u);
    hfp_t *ag = &H[0].h, *hf = &H[1].h;
    CHECK(!hfp_ag_vr_state(ag, HFP_VR_LISTENS) && !hfp_ag_vr_text(ag, 1u, 0u, 1u, "a"), "nothing to tell before it runs");
    CHECK(hfp_voice_recognition(hf, true), "on");
    hp_pump();
    CHECK(!strstr(H[1].out, "AT+BVRA=2") && H[0].last_value[HFP_EV_VR] == 1, "not ready without audio");
    CHECK(!hfp_voice_recognition(hf, true), "nor when asked to say so");
    audio_both(true);
    CHECK(count_of(H[1].out, "AT+BVRA=2\r") == 1 && H[0].last_value[HFP_EV_VR] == 2 && H[0].ev[HFP_EV_VR] == 2,
          "ready with the audio: %d", H[0].last_value[HFP_EV_VR]);
    CHECK(hf->vr && H[1].ev[HFP_EV_VR] == 1 && H[1].last_value[HFP_EV_VR] == 1, "the OK to that ends nothing");

    CHECK(hfp_ag_vr_state(ag, HFP_VR_LISTENS), "listens");
    hp_pump();
    CHECK(H[1].last_value[HFP_EV_VR_STATE] == 1 && H[1].ev[HFP_EV_VR_STATE] == 1 && strstr(H[0].out, "\r\n+BVRA: 1,1\r\n"), "state");
    CHECK(hfp_ag_vr_text(ag, 0xBEEFu, 0u, 1u, "what is") && hfp_ag_vr_text(ag, 0xBEEFu, 0u, 2u, "what is the \"time\"\r\x7F?"), "heard");
    hp_pump();
    CHECK(strstr(H[0].out, "+BVRA: 1,1,BEEF,0,2,\"what is the 'time'  ?\"\r\n") && H[1].ev[HFP_EV_VR_TEXT] == 2 &&
          H[1].last_value[HFP_EV_VR_TEXT] == VR_TEXT(0xBEEFu, 0, 2) && strcmp(H[1].vr_text, "what is the 'time'  ?") == 0,
          "\"%s\" %x", H[1].vr_text, (unsigned)H[1].last_value[HFP_EV_VR_TEXT]);
    CHECK(H[1].ev[HFP_EV_VR_STATE] == 1, "the state in it is the same");
    CHECK(hfp_ag_vr_state(ag, HFP_VR_THINKS) && hfp_ag_vr_state(ag, HFP_VR_LISTENS | HFP_VR_SPEAKS), "states");
    CHECK(hfp_ag_vr_text(ag, 0x7u, 2u, 3u, ""), "an empty one");
    hp_pump();
    CHECK(H[1].ev[HFP_EV_VR_STATE] == 3 && H[1].last_value[HFP_EV_VR_STATE] == 3 && H[1].vr_text[0] == '\0' &&
          H[1].last_value[HFP_EV_VR_TEXT] == VR_TEXT(7, 2, 3) && strstr(H[0].out, "+BVRA: 1,3,7,2,3,\"\"\r\n"), "both");
    /* what it does not take */
    char longest[HFP_VR_TEXT_MAX + 2u];
    memset(longest, 'x', sizeof(longest));
    longest[HFP_VR_TEXT_MAX + 1u] = '\0';
    H[0].out_n = 0u;
    CHECK(!hfp_ag_vr_state(ag, 8u) && !hfp_ag_vr_text(ag, 1u, 4u, 1u, "a") && !hfp_ag_vr_text(ag, 1u, 0u, 0u, "a") &&
          !hfp_ag_vr_text(ag, 1u, 0u, 4u, "a") && !hfp_ag_vr_text(ag, 1u, 0u, 1u, NULL) && !hfp_ag_vr_text(ag, 1u, 0u, 1u, longest) &&
          !hfp_ag_vr_state(hf, 1u) && !hfp_ag_vr_text(hf, 1u, 0u, 1u, "a") && H[0].out_n == 0u, "values");
    longest[HFP_VR_TEXT_MAX] = '\0';
    CHECK(hfp_ag_vr_text(ag, 0xFFFFu, 3u, 3u, longest), "the longest");
    hp_pump();
    CHECK(strcmp(H[1].vr_text, longest) == 0, "arrives whole: %u", (unsigned)strlen(H[1].vr_text));
    /* the user talks into the answer; ended by the AG, the states go */
    CHECK(hfp_voice_recognition(hf, true), "listen to me");
    hp_pump();
    CHECK(count_of(H[1].out, "AT+BVRA=2\r") == 2 && H[0].ev[HFP_EV_VR] == 3 && H[0].last_value[HFP_EV_VR] == 2 && ag->vr, "again");
    CHECK(!hfp_voice_recognition(ag, true) && hfp_voice_recognition(ag, false), "off");
    hp_pump();
    CHECK(!hf->vr && hf->vr_state == 0u && ag->vr_state == 0u && H[1].last_value[HFP_EV_VR] == 0 &&
          !hfp_ag_vr_state(ag, HFP_VR_LISTENS), "off, and nothing to tell");
    /* by the AG while the last one's audio goes down: that is not its end; the state of the last time is not told again */
    CHECK(hfp_voice_recognition(ag, true), "on by the AG");
    hp_pump();
    audio_both(false);
    CHECK(ag->vr && hf->vr, "its own audio follows");
    audio_both(true);
    CHECK(count_of(H[1].out, "AT+BVRA=2\r") >= 3 && H[0].last_value[HFP_EV_VR] == 2, "ready");
    const int ready = count_of(H[1].out, "AT+BVRA=2\r");
    CHECK(hfp_ag_vr_state(ag, 3u), "state");
    hp_pump();
    CHECK(H[1].ev[HFP_EV_VR_STATE] == 4, "a new one, the same bits");
    audio_both(false);
    CHECK(!ag->vr && !hf->vr && H[1].last_value[HFP_EV_VR] == 0, "ends with the audio");
    /* it ends before "ready" got out: not sent */
    CHECK(hfp_voice_recognition(ag, true), "on");
    hp_pump();
    CHECK(hfp_send_command(hf, "AT+CLCC"), "a command under way");
    hfp_audio_state(hf, true);
    CHECK(hf->ask != 0u, "waits");
    feed(1, "\r\n+BVRA: 0\r\n");
    hp_pump();
    CHECK(count_of(H[1].out, "AT+BVRA=2\r") == ready && hf->ask == 0u, "not said any more: %x", hf->ask);

    /* one side without the features, or without the texts */
    static const struct { bool status; uint16_t ag, hf; } without[] = {
        { false, 0u, 0u }, { true, HFP_AGF_VR_STATE | HFP_AGF_VR_TEXT, 0u }, { true, 0u, HFP_HFF_VR_STATE | HFP_HFF_VR_TEXT },
        { true, HFP_AGF_VR_TEXT, 0u }, { true, 0u, HFP_HFF_VR_TEXT },
    };
    for (unsigned i = 0; i < sizeof(without) / sizeof(without[0]); i++) {
        const bool st = i >= 3u;
        vr_up(without[i].status, without[i].ag, without[i].hf);
        CHECK(hfp_voice_recognition(hf, true), "on");
        audio_both(true);
        CHECK(count_of(H[1].out, "AT+BVRA=2") == (st ? 1 : 0) && hfp_voice_recognition(hf, true) == st, "ready: %u", i);
        CHECK(hfp_ag_vr_state(ag, 1u) == st && !hfp_ag_vr_text(ag, 1u, 0u, 1u, "a"), "told: %u", i);
        hp_pump();
        CHECK(H[1].ev[HFP_EV_VR_STATE] == (st ? 1 : 0), "states: %u", i);
        feed(1, "\r\n+BVRA: 1,4,1,0,1,\"a\"\r\n");
        CHECK(H[1].ev[HFP_EV_VR_STATE] == (st ? 2 : 0) && H[1].ev[HFP_EV_VR_TEXT] == 0 && hf->vr, "heard: %u", i);
        if (!st) {
            CHECK(hfp_send_command(hf, "AT+BVRA=2"), "all the same");
            hp_pump();
            CHECK(H[1].last_value[HFP_EV_RESULT] == 1 && H[0].last_value[HFP_EV_VR] == 1 && hf->vr, "refused: %u", i);
        }
    }

    /* other gateways' lines */
    vr_up(true, 0u, 0u);
    H[1].other = -1;
    feed(1, "\r\n+BVRA:1,0\r\n");
    CHECK(hf->vr && H[1].ev[HFP_EV_VR] == 1 && H[1].ev[HFP_EV_VR_STATE] == 0, "on, state 0");
    static const struct { const char *in; int value; const char *text; } line[] = {
        { "+BVRA: 1,1,a1,1,1,\"one, two\"", VR_TEXT(0xA1, 1, 1), "one, two" },
        { "+bvra: 1, 1, 0F00, 1, 3, \"three\"", VR_TEXT(0xF00, 1, 3), "three" },
        { "+BVRA: 1,1,1,1,1,\"no end", VR_TEXT(1, 1, 1), "no end" },
        { "+BVRA: 1,1,1,1,1,\"\xC3\xA9\"", VR_TEXT(1, 1, 1), "\xC3\xA9" },
        { "+BVRA: 1,1,1,1,1,\"a\xC3", VR_TEXT(1, 1, 1), "a" },
        { "+BVRA: 1,1,1,1,1,\"a\xE2\x82", VR_TEXT(1, 1, 1), "a" },
        { "+BVRA: 1,1,1,1,1,\"a\xF0\x9F\x98", VR_TEXT(1, 1, 1), "a" },
        { "+BVRA: 1,1,1,1,1,\"\xF0\x9F\x98\x80\"", VR_TEXT(1, 1, 1), "\xF0\x9F\x98\x80" },
        { "+BVRA: 1,1,1,1,1,\"\xE2\x82\xAC\"", VR_TEXT(1, 1, 1), "\xE2\x82\xAC" },
        { "+BVRA: 1,1,12345,1,1,\"a\"", -1, "" }, { "+BVRA: 1,1,,1,1,\"a\"", -1, "" }, { "+BVRA: 1,1,G,1,1,\"a\"", -1, "" },
        { "+BVRA: 1,1,1G,1,1,\"a\"", -1, "" },
        { "+BVRA: 1,1,1,4,1,\"a\"", -1, "" }, { "+BVRA: 1,1,1,,1,\"a\"", -1, "" }, { "+BVRA: 1,1,1,1,0,\"a\"", -1, "" },
        { "+BVRA: 1,1,1,1,4,\"a\"", -1, "" }, { "+BVRA: 1,1,1,1,1,a", -1, "" }, { "+BVRA: 1,1,1,1,1", -1, "" }, { "+BVRA: 1,1,1", -1, "" },
        { "+BVRA: 1,1,1,1,1,", -1, "" },
    };
    for (unsigned i = 0; i < sizeof(line) / sizeof(line[0]); i++) {
        char b[96];
        const int before = H[1].ev[HFP_EV_VR_TEXT];
        H[1].vr_text[0] = '\0';
        snprintf(b, sizeof(b), "\r\n%s\r\n", line[i].in);
        feed(1, b);
        const bool some = line[i].value >= 0;
        CHECK(H[1].ev[HFP_EV_VR_TEXT] == before + (some ? 1 : 0) && strcmp(H[1].vr_text, line[i].text) == 0 &&
              (!some || H[1].last_value[HFP_EV_VR_TEXT] == line[i].value), "%s: \"%s\" %x", line[i].in, H[1].vr_text,
              (unsigned)H[1].last_value[HFP_EV_VR_TEXT]);
        CHECK(H[1].ev[HFP_EV_VR_STATE] == 1 && H[1].last_value[HFP_EV_VR_STATE] == 1 && hf->vr, "%s: state", line[i].in);
    }
    feed(1, "\r\n+BVRA: 1,14\r\n");
    CHECK(H[1].last_value[HFP_EV_VR_STATE] == 6, "bits that nobody has named: %d", H[1].last_value[HFP_EV_VR_STATE]);
    /* a line longer than what is kept: the beginning of the text, whole characters; other lines are dropped */
    char big[700] = "\r\n+BVRA: 1,4,2,1,1,\"";
    const size_t head = strlen(big);
    for (size_t i = head; i + 4u < sizeof(big); i += 2u) {
        memcpy(&big[i], "\xC3\xA9", 3u);
    }
    strcat(big, "\"\r\n");
    feed(1, big);
    const size_t got = strlen(H[1].vr_text);
    CHECK(H[1].last_value[HFP_EV_VR_STATE] == 4 && got == HFP_VR_TEXT_MAX && got % 2u == 0u &&
          memcmp(H[1].vr_text, &big[head], got) == 0, "%u bytes of it", (unsigned)got);
    const int rings = H[1].ev[HFP_EV_CLIP];
    memcpy(&big[2], "+CLIP:", 6u);
    feed(1, big);
    CHECK(H[1].ev[HFP_EV_CLIP] == rings, "a long line of another kind");
    feed(1, "\r\n+BVRA: 0,2\r\n");
    CHECK(!hf->vr && H[1].last_value[HFP_EV_VR_STATE] == 4 && H[1].last_value[HFP_EV_VR] == 0, "off");
    feed(1, "\r\n+BVRA: 1\r\n");
    hfp_audio_state(hf, true);
    CHECK(hf->vr, "on");
    hfp_audio_state(hf, false);
    CHECK(!hf->vr && H[1].last_value[HFP_EV_VR] == 0, "ends with the audio, whether the AG says so or not");
    feed(0, "AT+BVRA=2\r");
    CHECK(strstr(H[0].out, "+CME ERROR: 3\r\n") && H[0].ev[HFP_EV_VR] == 0, "ready for what does not run");
    hfp_set_options(ag, &(hfp_options_t){ .vr_status = true });
    CHECK(!(ag->local_features & (HFP_AGF_VR | HFP_AGF_VR_STATE | HFP_AGF_VR_TEXT)), "no status without the thing itself");
    printf("HFP voice recognition: ready with the audio and again, its states and texts, one side without them, odd and "
           "long lines\n");
}

/* The recognition is asked for while the audio of a call that is over goes down: that is not its end. */
static void test_vr_after_call(void)
{
    for (int who = 0; who < 2; who++) {        /* who asks */
        for (int first = 0; first < 2; first++) { /* who hears first that the call's audio is gone */
            vr_up(true, 0u, 0u);
            hfp_t *ag = &H[0].h, *hf = &H[1].h;
            CHECK(hfp_ag_incoming(ag, "1"), "a call");
            hp_pump();
            CHECK(hfp_hf_answer(hf), "answered");
            hp_pump();
            audio_both(true);
            CHECK(ag->call == HFP_CALL_ACTIVE && hf->call == HFP_CALL_ACTIVE && H[0].audio_up == 1, "with audio");
            CHECK(hfp_ag_ended(ag), "over");
            hp_pump();
            CHECK(H[0].audio_down == 1 && hf->call == HFP_CALL_IDLE, "its audio is being released");
            CHECK(hfp_voice_recognition(who ? hf : ag, true), "recognition");
            hp_pump();
            CHECK(ag->vr && hf->vr && H[0].audio_up == 1, "on, its audio later");
            hfp_audio_state(first ? hf : ag, false);
            hp_pump();
            hfp_audio_state(first ? ag : hf, false);
            hp_pump();
            CHECK(ag->vr && hf->vr && !strstr(H[0].out, "+BVRA: 0"), "%d %d: it runs on", who, first);
            CHECK(H[0].audio_up == 2, "and its audio is set up");
            audio_both(true);
            CHECK(H[0].last_value[HFP_EV_VR] == 2 && count_of(H[1].out, "AT+BVRA=2\r") >= 1, "ready");
            audio_both(false);
            CHECK(!ag->vr && !hf->vr && !ag->want_audio && H[0].audio_up == 2, "ends with its own audio");
        }
    }
    /* the headset alone, with an AG that does not say that the recognition is over: it ends with its own audio */
    for (int how = 0; how < 3; how++) {
        vr_up(true, 0u, 0u);
        hfp_t *hf = &H[1].h;
        if (how == 0) { /* after a call, whose audio went down first */
            feed(1, "\r\n+CIEV: 3,1\r\n\r\n+CIEV: 2,1\r\n\r\n+CIEV: 3,0\r\n");
            CHECK(hf->call == HFP_CALL_ACTIVE, "a call: %u", hf->call);
            hfp_audio_state(hf, true);
            feed(1, "\r\n+CIEV: 2,0\r\n");
            CHECK(hf->call == HFP_CALL_IDLE, "over");
            hfp_audio_state(hf, false);
            feed(1, "\r\n+BVRA: 1\r\n");
            hfp_audio_state(hf, true);
        } else { /* over audio that was there before, or the ring tone's, which became a call's */
            if (how == 2) {
                feed(1, "\r\n+CIEV: 3,1\r\n");
            }
            hfp_audio_state(hf, true);
            if (how == 2) {
                feed(1, "\r\n+CIEV: 2,1\r\n\r\n+CIEV: 3,0\r\n");
                CHECK(hf->call == HFP_CALL_ACTIVE, "a call: %u", hf->call);
            }
            feed(1, "\r\n+BVRA: 1\r\n");
        }
        CHECK(hf->vr, "%d: on", how);
        hfp_audio_state(hf, false);
        CHECK(!hf->vr, "%d: ends with the audio", how);
    }
    /* the AG releases the audio while it runs, and nothing else wants any */
    vr_up(true, 0u, 0u);
    CHECK(hfp_voice_recognition(&H[0].h, true), "on");
    hp_pump();
    audio_both(true);
    CHECK(hfp_audio_disconnect(&H[0].h) && H[0].audio_down == 1, "released");
    hfp_audio_state(&H[0].h, false);
    CHECK(!H[0].h.vr && strstr(H[0].out, "+BVRA: 0"), "that is its end");
    printf("HFP voice recognition: begun while a call's audio goes down\n");
}

/* The two ends' calls after what was just done; text: what the AG sent for it, in this order */
static bool held_as(const char *ag, const char *hf, const char *text)
{
    hp_pump();
    const bool same = both(ag, hf);
    const char *at = since(0);
    char want[32];
    for (const char *p = text; *p;) { /* "a|b|c" */
        const size_t n = strcspn(p, "|");
        snprintf(want, sizeof(want), "%.*s", (int)n, p);
        const char *hit = strstr(at, want);
        if (!hit) {
            printf("no \"%s\" in: %s\n", want, at);
            return false;
        }
        at = hit + n;
        p += n + (p[n] == '|' ? 1u : 0u);
    }
    return same;
}

/* A call that rings, on hold instead of answered (HFP 1.8 4.29) */
static void test_response_and_hold(void)
{
    static const char kHeld[] = "+BTRH: 0\r\n|+CIEV: 2,1\r\n|+CIEV: 3,0\r\n";
    for (int ring = 0; ring <= 1; ring++) {
        options_up(false, ring != 0);
        hfp_t *ag = &H[0].h, *hf = &H[1].h;
        CHECK(!hfp_hold_incoming(ag) && !hfp_hold_incoming(hf), "no call");
        CHECK(strstr(H[1].out, "AT+BTRH?") == NULL, "nothing to ask without a call");

        /* by the HF, and taken by it: no audio before that, and none left of the ring tone's */
        CHECK(hfp_ag_incoming(ag, "111") && both("c1 ", "c1 "), "rings");
        if (ring) {
            hfp_audio_state(ag, true);
            hfp_audio_state(hf, true);
        }
        (void)since(0);
        const int ups = H[0].audio_up, downs = H[0].audio_down;
        CHECK(hfp_hold_incoming(hf) && held_as("c5 ", "c5 ", kHeld), "on hold");
        CHECK(H[0].audio_up == ups && H[0].audio_down == downs + ring, "silent: %d %d", H[0].audio_up, H[0].audio_down);
        hfp_audio_state(ag, false);
        hfp_audio_state(hf, false);
        const int rings = H[1].ev[HFP_EV_RING];
        hp_ticks(12);
        CHECK(H[1].ev[HFP_EV_RING] == rings, "rings no more");
        CHECK(!hfp_hold_incoming(hf) && !hfp_hold_incoming(ag) && !hfp_ag_incoming(ag, "222") && !hfp_ag_outgoing(ag) &&
              !hfp_hf_dtmf(hf, '1'), "nothing else goes with it");
        CHECK(hfp_send_command(hf, "AT+CLCC") && held_as("", "", "+CLCC: 1,1,6,0,0,\"111\",129\r\n|OK"), "listed as held");
        CHECK(hfp_send_command(hf, "AT+BTRH?") && held_as("", "", "+BTRH: 0\r\n|OK") && hf->call == HFP_CALL_ON_HOLD, "asked");
        CHECK(hfp_send_command(hf, "ATA") && held_as("", "", "ERROR"), "ATA is for a call that rings");
        CHECK(hfp_send_command(hf, "ATD5;") && held_as("", "", "ERROR"), "no second call");
        CHECK(hfp_hf_answer(hf) && held_as("c4 ", "c4 ", "OK|+BTRH: 1\r\n") && H[0].ev[HFP_EV_ANSWER] == 1 &&
              H[0].audio_up == ups + 1 && strcmp(ag->number, "111") == 0, "taken, with audio: %d", H[0].audio_up);
        hfp_audio_state(ag, true);
        CHECK(hfp_send_command(hf, "AT+BTRH?") && held_as("", "", "OK") && hf->call == HFP_CALL_ACTIVE, "not on hold any more");
        CHECK(!hfp_hold_incoming(hf) && !hfp_hold_incoming(ag), "not a call that was answered");
        CHECK(hfp_ag_incoming(ag, "222") && both("o1 ", "o1 ") && !hfp_hold_incoming(ag) && !hfp_hold_incoming(hf), "nor one that waits");
        (void)since(0);
        CHECK(hfp_send_command(hf, "AT+BTRH=0") && held_as("", "", "ERROR"), "refused");
        CHECK(hfp_chld(hf, HFP_CHLD_END_OTHER) && both("o0 ", "o0 ") && hfp_hf_hangup(hf) && held_as("c0 ", "c0 ", "+CIEV: 2,0\r\n"),
              "ended");
        hfp_audio_state(ag, false);

        /* by the AG, taken there */
        CHECK(hfp_ag_incoming(ag, "111") && hfp_hold_incoming(ag) && held_as("c1 c5 ", "c1 c5 ", kHeld), "on hold at the AG");
        hfp_audio_state(ag, false);
        CHECK(hfp_ag_answered(ag) && held_as("c4 ", "c4 ", "+BTRH: 1\r\n") && H[0].ev[HFP_EV_ANSWER] == 1, "taken at the AG");
        CHECK(hfp_ag_ended(ag) && held_as("c0 ", "c0 ", "+CIEV: 2,0\r\n") && !strstr(H[1].out, "AT+BTRH=0\rAT+BTRH=0"), "ended");
        hfp_audio_state(ag, false);

        /* refused by the HF, with the command for it and with the one for any call; the caller gives up */
        const int hangups = H[0].ev[HFP_EV_HANGUP];
        CHECK(hfp_ag_incoming(ag, "111") && hfp_hold_incoming(ag) && held_as("c1 c5 ", "c1 c5 ", kHeld), "again");
        hfp_audio_state(ag, false);
        CHECK(hfp_hf_hangup(hf) && held_as("c0 ", "c0 ", "OK|+BTRH: 2\r\n|+CIEV: 2,0\r\n") && strstr(H[1].out, "AT+BTRH=2\r"), "refused");
        CHECK(hfp_ag_incoming(ag, "111") && hfp_hold_incoming(ag) && held_as("c1 c5 ", "c1 c5 ", kHeld), "again");
        hfp_audio_state(ag, false);
        CHECK(hfp_send_command(hf, "AT+CHUP") && held_as("c0 ", "c0 ", "OK|+BTRH: 2\r\n|+CIEV: 2,0\r\n"), "hung up");
        CHECK(H[0].ev[HFP_EV_HANGUP] == hangups + 2, "both told: %d", H[0].ev[HFP_EV_HANGUP] - hangups);
        CHECK(hfp_ag_incoming(ag, "111") && hfp_hold_incoming(ag) && held_as("c1 c5 ", "c1 c5 ", kHeld), "again");
        hfp_audio_state(ag, false);
        CHECK(hfp_ag_ended(ag) && held_as("c0 ", "c0 ", "+BTRH: 2\r\n|+CIEV: 2,0\r\n") && H[0].ev[HFP_EV_HANGUP] == hangups + 2,
              "the caller gave up");
        CHECK(hfp_ag_incoming(ag, "111") && hfp_hold_incoming(ag) && held_as("c1 c5 ", "c1 c5 ", kHeld), "again");
        hfp_audio_state(ag, false);
        CHECK(hfp_send_command(hf, "AT+CKPD=200") && held_as("c4 ", "c4 ", "OK|+BTRH: 1\r\n") && hfp_ag_ended(ag) &&
              held_as("c0 ", "c0 ", "+CIEV: 2,0\r\n"), "taken with the button");
        hfp_audio_state(ag, false);
        CHECK(!hf->put_on_hold && hfp_ag_incoming(ag, "111") && hfp_ag_answered(ag) && held_as("c1 c4 ", "c1 c4 ", "+CIEV: 2,1\r\n"),
              "the next one is a call as any other");
        hfp_audio_state(ag, true);

        /* a connection that comes up with a call: active, then on hold */
        for (int on_hold = 0; on_hold <= 1; on_hold++) {
            hfp_disconnected(hf);
            hfp_disconnected(ag);
            hfp_audio_state(ag, false);
            hp_pump();
            H[1].states[0] = '\0';
            H[1].out_n = 0u;
            hfp_connected(ag);
            ag->call = on_hold ? HFP_CALL_ON_HOLD : HFP_CALL_ACTIVE;
            hfp_connected(hf);
            hp_pump();
            CHECK(hf->slc && count_of(H[1].out, "AT+BTRH?\r") == 1 && states(1, on_hold ? "c4 c5 " : "c4 "), "set-up with a call %d", on_hold);
        }
        (void)since(0);
        CHECK(hfp_ag_ended(ag), "ended");
        hp_pump();
        CHECK(states(1, "c0 "), "both free");
        H[0].states[0] = '\0';

        /* what is not a command, or not now */
        static const struct { const char *cmd, *out; } bad[] = {
            { "AT+BTRH=0", "+CME ERROR: 3\r\n" }, { "AT+BTRH=1", "+CME ERROR: 3\r\n" }, { "AT+BTRH=2", "+CME ERROR: 3\r\n" },
            { "AT+BTRH=3", "+CME ERROR: 4\r\n" }, { "AT+BTRH=", "+CME ERROR: 4\r\n" }, { "AT+BTRH=1x", "+CME ERROR: 4\r\n" },
            { "AT+BTRH=10", "+CME ERROR: 4\r\n" }, { "AT+BTRH=-1", "+CME ERROR: 4\r\n" },
        };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            CHECK(hfp_send_command(hf, bad[i].cmd) && held_as("", "", bad[i].out), "%s", bad[i].cmd);
        }
        CHECK(hfp_ag_incoming(ag, "1") && held_as("c1 ", "c1 ", "RING"), "rings");
        CHECK(hfp_send_command(hf, "AT+BTRH=1") && held_as("", "", "ERROR") && hfp_send_command(hf, "AT+BTRH=2") &&
              held_as("", "", "ERROR"), "neither of a call that only rings");
    }
    printf("HFP response and hold: by either side, taken, refused, given up, and at the set-up\n");
}

/* The same HF with an AG of another make: the result before or after the indicators, repeated, never taken back */
static void test_hold_scripted(void)
{
    options_up(false, false);
    H[1].other = -1;
    hfp_t *hf = &H[1].h;
    H[1].states[0] = '\0';
    feed(1, "\r\n+CIEV: 3,1\r\n\r\n+CIEV: 2,1\r\n\r\n+CIEV: 3,0\r\n\r\n+BTRH: 0\r\n");
    CHECK(states(1, "c1 c4 c5 ") && hf->call == HFP_CALL_ON_HOLD, "the result last");
    feed(1, "\r\n+BTRH: 0\r\n\r\n+BTRH: 7\r\n\r\n+BTRH:\r\n\r\n+BTRH: 2\r\n");
    CHECK(states(1, "") && hf->call == HFP_CALL_ON_HOLD, "no change");
    feed(1, "\r\nOK\r\n\r\nOK\r\n");
    H[1].out_n = 0u;
    H[1].out[0] = '\0';
    CHECK(hfp_send_command(hf, "AT+CLCC"), "asked");
    feed(1, "\r\n+CLCC: 1,1,6,0,0,\"333\",129\r\n\r\nOK\r\n");
    CHECK(strcmp(hf->number, "333") == 0 && strcmp(H[1].last_text, "333") == 0, "its number from the list: %s", hf->number);
    feed(1, "\r\n+CIEV: 2,0\r\n");
    CHECK(states(1, "c0 ") && !hf->put_on_hold, "ended without another word");
    feed(1, "\r\n+BTRH: 0\r\n");
    CHECK(states(1, "") && !hf->put_on_hold, "no call to hold");
    feed(1, "\r\n+CIEV: 3,1\r\n\r\n+BTRH: 0\r\n");
    CHECK(states(1, "c1 ") && hf->call == HFP_CALL_INCOMING, "until the indicator says so");
    feed(1, "\r\n+CIEV: 3,0\r\n");
    CHECK(states(1, "c0 ") && !hf->put_on_hold, "the caller was faster");
    feed(1, "\r\n+CIEV: 2,1\r\n");
    CHECK(states(1, "c4 "), "the next call");
    feed(1, "\r\n+CIEV: 4,2\r\n\r\n+CIEV: 3,1\r\n");
    hp_ticks(2);
    CHECK(hf->call == HFP_CALL_INCOMING && hf->other == HFP_OTHER_HELD && !hfp_hold_incoming(hf), "one that rings next to a held one");

    /* the headset profile, which knows no hold */
    hp_init(HFP_ROLE_HSP_AG, HFP_ROLE_HSP_HS);
    hfp_connected(&H[0].h);
    hfp_connected(&H[1].h);
    CHECK(H[0].h.slc && hfp_ag_incoming(&H[0].h, "1") && !hfp_hold_incoming(&H[0].h) && !hfp_hold_incoming(&H[1].h) &&
          !strstr(H[0].out, "BTRH"), "not in the headset profile");
    printf("HFP response and hold of a scripted phone\n");
}

/* A number for a voice tag (4.34.2) */
static void test_voice_tag(void)
{
    for (int have = 0; have <= 1; have++) {
        hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
        const hfp_options_t first = { .voice_tags = true }, o = { .voice_tags = have != 0 };
        hfp_t *ag = &H[0].h, *hf = &H[1].h;
        hfp_set_options(ag, &first);
        hfp_set_options(ag, &o);
        CHECK(!hfp_hf_voice_tag(hf) && !hfp_ag_voice_tag(ag, "1"), "before the connection");
        hfp_connected(ag);
        hfp_connected(hf);
        hp_pump();
        CHECK(strstr(H[0].out, have ? "+BRSF: 2033\r\n" : "+BRSF: 2017\r\n"), "the feature: %s", H[0].out);
        (void)since(0);
        CHECK(!hfp_ag_voice_tag(ag, "1") && !hfp_hf_voice_tag(ag) && !hfp_ag_voice_tag(hf, "1"), "nobody asked");
        if (!have) {
            CHECK(!hfp_hf_voice_tag(hf), "an AG without them is not asked");
            CHECK(hfp_send_command(hf, "AT+BINP=1") && held_as("", "", "ERROR") && H[0].ev[HFP_EV_VOICE_TAG] == 0, "refused");
            continue;
        }
        CHECK(hfp_hf_voice_tag(hf), "asked");
        hp_ticks(HFP_TAG_TICKS - 1);
        CHECK(H[0].ev[HFP_EV_VOICE_TAG] == 1 && H[1].ev[HFP_EV_VOICE_TAG] == 0 && since(0)[0] == '\0' && hf->waiting, "it has time");
        CHECK(hfp_hf_dial(hf, "77") && H[0].ev[HFP_EV_DIAL] == 0, "the next one waits");
        CHECK(hfp_ag_voice_tag(ag, "+65\"5550123\r") && held_as("c2 ", "c2 ", "+BINP: \"+655550123\"\r\n|OK") &&
              strcmp(H[1].tag, "+655550123") == 0 && H[1].ev[HFP_EV_VOICE_TAG] == 1, "the number: %s", H[1].tag);
        CHECK(!hfp_ag_voice_tag(ag, "1") && H[0].ev[HFP_EV_DIAL] == 1 && hfp_ag_ended(ag), "once");
        hp_pump();
        H[0].states[0] = H[1].states[0] = '\0';

        /* none: said so, or nobody says anything */
        for (int late = 0; late <= 2; late++) {
            (void)since(0);
            snprintf(H[1].tag, sizeof(H[1].tag), "?");
            CHECK(hfp_hf_voice_tag(hf), "asked");
            hp_pump();
            CHECK(late != 0 || hfp_ag_voice_tag(ag, late == 0 ? NULL : ""), "none");
            hp_ticks(late == 2 ? HFP_TAG_TICKS : 0);
            CHECK(late != 1 || hfp_ag_voice_tag(ag, "\"\r\n"), "none left");
            CHECK(held_as("", "", "+CME ERROR: 3\r\n") && H[1].ev[HFP_EV_VOICE_TAG] == 2 + late && H[1].tag[0] == '\0' &&
                  !hf->waiting && !hfp_ag_voice_tag(ag, "1"), "none, %d", late);
        }
        static const char *const bad[] = { "AT+BINP=0", "AT+BINP=2", "AT+BINP=", "AT+BINP=1,1", "AT+BINP=12" };
        const int asked = H[0].ev[HFP_EV_VOICE_TAG];
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            CHECK(hfp_send_command(hf, bad[i]) && held_as("", "", "+CME ERROR: 4\r\n") && H[0].ev[HFP_EV_VOICE_TAG] == asked, "%s", bad[i]);
        }

        /* an HF that does not wait for the answer; a connection that goes meanwhile */
        H[0].other = -1;
        feed(0, "AT+BINP=1\rAT\r");
        CHECK(!hfp_ag_voice_tag(ag, "1") && strcmp(since(0), "\r\nOK\r\n") == 0, "answered with the next command");
        feed(0, "AT+BINP=1\r");
        hfp_disconnected(ag);
        CHECK(!hfp_ag_voice_tag(ag, "1"), "gone");
        hfp_connected(ag);
        CHECK(!hfp_ag_voice_tag(ag, "1"), "not of this connection");

        /* AGs of other makes: with and without quotes, long, twice, out of turn, an empty one, only OK, no answer */
        static const struct { const char *in, *text; int events; } answers[] = {
            { "\r\n+BINP: \"12345678901234567890123456789012\"\r\n\r\nOK\r\n", "12345678901234567890123456789012", 1 },
            { "\r\n+BINP: 5551234\r\n\r\nOK\r\n", "5551234", 1 },   { "\r\n+BINP:5551\r\n\r\nOK\r\n", "5551", 1 },
            { "\r\n+BINP: \"1\"\r\n\r\n+BINP: \"2\"\r\n\r\nOK\r\n", "1", 1 }, { "\r\n+BINP: \"\"\r\n\r\nOK\r\n", "", 1 },
            { "\r\nOK\r\n", "", 1 },                                { "\r\nERROR\r\n", "", 1 },
            { "\r\n+BINP: \"1234567890123456789012345678901234567890\"\r\n\r\nOK\r\n", "12345678901234567890123456789012345", 1 },
        };
        H[1].other = -1;
        for (size_t i = 0; i <= sizeof(answers) / sizeof(answers[0]); i++) {
            const bool none = i == sizeof(answers) / sizeof(answers[0]);
            const int before = H[1].ev[HFP_EV_VOICE_TAG];
            snprintf(H[1].tag, sizeof(H[1].tag), "?");
            feed(1, "\r\n+BINP: \"9\"\r\n");
            CHECK(H[1].ev[HFP_EV_VOICE_TAG] == before && hfp_send_command(hf, "AT+CLIP=1") && hf->waiting, "out of turn");
            feed(1, "\r\n+BINP: \"9\"\r\n\r\nOK\r\n");
            CHECK(H[1].ev[HFP_EV_VOICE_TAG] == before && hfp_hf_voice_tag(hf), "in another command's answer");
            if (i == 0u) {
                feed(1, "\r\n+BINP: \"8\"\r\n");
                CHECK(hf->waiting && !hfp_ag_voice_tag(hf, "1") && H[1].ev[HFP_EV_VOICE_TAG] == before + 1, "only an AG has numbers");
                feed(1, "\r\nOK\r\n");
                CHECK(H[1].ev[HFP_EV_VOICE_TAG] == before + 1, "said once");
                H[1].ev[HFP_EV_VOICE_TAG] = before;
                CHECK(hfp_hf_voice_tag(hf), "again");
            }
            if (none) {
                hp_ticks(HFP_TAG_HF_TICKS);
            } else {
                feed(1, answers[i].in);
            }
            CHECK(H[1].ev[HFP_EV_VOICE_TAG] == before + 1 && strcmp(H[1].tag, none ? "" : answers[i].text) == 0 && !hf->waiting,
                  "answer %u: %d, %s", (unsigned)i, H[1].ev[HFP_EV_VOICE_TAG] - before, H[1].tag);
        }
    }
    printf("HFP number for a voice tag: given, none, too late, and phones of other makes\n");
}

/* The headset's safety mode, next to its battery */
static void test_safety(void)
{
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    hfp_t *ag = &H[0].h, *hf = &H[1].h;
    CHECK(hfp_hf_safety(hf, true) && !hfp_hf_safety(ag, true), "before the connection, by the HF");
    for (int again = 1; again <= 2; again++) {
        hfp_connected(ag);
        hfp_connected(hf);
        hp_pump();
        CHECK(H[0].ev[HFP_EV_SAFETY] == again && H[0].last_value[HFP_EV_SAFETY] == 1 && H[0].ev[HFP_EV_BATTERY] == 0, "told: %d",
              H[0].ev[HFP_EV_SAFETY]);
        CHECK(strstr(H[0].out, "+BIND: (1,2)\r\n") && strstr(H[0].out, "+BIND: 1,1\r\n") && strstr(H[0].out, "+BIND: 2,1\r\n"), "both");
    }
    CHECK(hfp_hf_safety(hf, true) && hfp_hf_battery(hf, 1), "the battery at 1 %%");
    hp_pump();
    CHECK(H[0].ev[HFP_EV_SAFETY] == 2 && H[0].last_value[HFP_EV_BATTERY] == 1, "one is not the other");
    CHECK(hfp_hf_safety(hf, false), "off");
    hp_pump();
    CHECK(H[0].ev[HFP_EV_SAFETY] == 3 && H[0].last_value[HFP_EV_SAFETY] == 0 && H[0].ev[HFP_EV_BATTERY] == 1, "off");
    /* an AG that takes the battery only, then the other one only */
    H[1].other = -1;
    feed(1, "\r\n+BIND: 1,0\r\n");
    H[1].out_n = 0u;
    CHECK(hfp_hf_safety(hf, true) && hfp_hf_battery(hf, 50) && strcmp(H[1].out, "AT+BIEV=2,50\r") == 0, "%s", H[1].out);
    feed(1, "\r\nOK\r\n\r\n+BIND: 2,0\r\n");
    H[1].out_n = 0u;
    H[1].out[0] = '\0';
    CHECK(hfp_hf_battery(hf, 51) && hfp_hf_safety(hf, false) && H[1].out_n == 0u, "neither: %s", H[1].out);
    feed(1, "\r\n+BIND: 3,1\r\n\r\n+BIND: 1,1\r\n\r\nOK\r\n\r\n+BIND: 1,1\r\n");
    CHECK(strcmp(H[1].out, "AT+BIEV=1,0\r") == 0, "taken again, told once: %s", H[1].out);
    printf("HFP HF indicators: safety mode and battery, each when the AG takes it\n");
}
#endif

/* The audio connection follows the call also while it is set up or released, whose ends come later. */
static void test_audio_wanted(void)
{
    const uint8_t two = (1u << HFP_CODEC_CVSD) | (1u << HFP_CODEC_MSBC);
    hp_t *ag = &H[0], *hf = &H[1];
    /* the call ends before its audio is up: released as soon as it is */
    pair_up(two);
    CHECK(hfp_ag_outgoing(&ag->h) && hfp_ag_answered(&ag->h), "a call");
    hp_pump();
    CHECK(ag->audio_up == 1 && ag->audio_down == 0, "set up once: %d", ag->audio_up);
    CHECK(hfp_ag_ended(&ag->h), "ended before the audio");
    hp_pump();
    CHECK(ag->audio_down == 0, "nothing to release yet");
    hfp_audio_state(&ag->h, true);
    CHECK(ag->audio_down == 1, "released when it is up");
    hfp_audio_state(&ag->h, false);
    hp_ticks(3 * HFP_CMD_TICKS);
    CHECK(ag->audio_up == 1 && ag->audio_down == 1 && !ag->h.audio_on, "and stays so: %d %d", ag->audio_up,
          ag->audio_down);
    /* the call ends while the codec is agreed */
    CHECK(hfp_ag_outgoing(&ag->h) && hfp_ag_ended(&ag->h), "a call, ended at once");
    hp_pump();
    hp_ticks(3 * HFP_CMD_TICKS);
    CHECK(ag->audio_up == 1, "no audio for it: %d", ag->audio_up);
    /* the same with an HF that never answers the offer */
    hf->mute = true;
    CHECK(hfp_ag_outgoing(&ag->h) && hfp_ag_ended(&ag->h), "a call, ended at once");
    hp_ticks(3 * HFP_CMD_TICKS);
    CHECK(ag->audio_up == 1, "no audio after the offer ran out: %d", ag->audio_up);
    CHECK(hfp_ag_outgoing(&ag->h), "a call");
    hp_ticks(3 * HFP_CMD_TICKS);
    CHECK(ag->audio_up == 2 && ag->audio_codec == HFP_CODEC_CVSD, "one that goes on gets CVSD: %d", ag->audio_up);
    hf->mute = false;
    hfp_audio_state(&ag->h, true);

    /* the next call begins while the audio of the last one is being released */
    pair_up(two);
    CHECK(hfp_ag_outgoing(&ag->h) && hfp_ag_answered(&ag->h), "a call");
    hp_pump();
    hfp_audio_state(&ag->h, true);
    CHECK(hfp_ag_ended(&ag->h) && ag->audio_down == 1, "ended: released");
    CHECK(hfp_audio_disconnect(&ag->h) && ag->audio_down == 1, "once");
    CHECK(hfp_ag_outgoing(&ag->h) && hfp_ag_answered(&ag->h), "the next call");
    hp_pump();
    CHECK(ag->audio_up == 1, "not before the old one is gone: %d", ag->audio_up);
    hfp_audio_state(&ag->h, false);
    hp_pump();
    CHECK(ag->audio_up == 2 && ag->audio_down == 1, "then its own: %d %d", ag->audio_up, ag->audio_down);
    hfp_audio_state(&ag->h, true);
    CHECK(ag->h.audio_on && ag->audio_down == 1, "which stays");
    /* the HF takes the audio away during the call (the phone's side then plays it): not set up again by itself */
    hfp_audio_state(&ag->h, false);
    hp_ticks(3 * HFP_CMD_TICKS);
    CHECK(ag->audio_up == 2, "not again by itself: %d", ag->audio_up);
    CHECK(hfp_audio_connect(&ag->h), "but when asked");
    hp_pump();
    CHECK(ag->audio_up == 3, "again: %d", ag->audio_up);
    /* the link cannot be set up: the next request starts afresh */
    CHECK(hfp_ag_codec_failed(&ag->h, HFP_CODEC_MSBC), "mSBC failed");
    hp_pump();
    CHECK(ag->audio_up == 4 && ag->audio_codec == HFP_CODEC_CVSD, "CVSD next: %d", ag->audio_up);
    CHECK(!hfp_ag_codec_failed(&ag->h, HFP_CODEC_CVSD), "nothing after CVSD");
    CHECK(hfp_audio_connect(&ag->h), "asked again");
    hp_pump();
    CHECK(ag->audio_up == 5, "tried again: %d", ag->audio_up);
    /* it fails after the call ended: not tried with another codec */
    CHECK(hfp_ag_ended(&ag->h), "ended");
    CHECK(!hfp_ag_codec_failed(&ag->h, HFP_CODEC_CVSD), "nothing wanted");
    pair_up(two);
    CHECK(hfp_ag_outgoing(&ag->h), "a call");
    hp_pump();
    CHECK(hfp_ag_ended(&ag->h) && !hfp_ag_codec_failed(&ag->h, HFP_CODEC_MSBC), "mSBC failed after the call");
    hp_pump();
    CHECK(ag->audio_up == 1 && count_of(ag->out, "+BCS") == 1, "not tried with another codec: %d", ag->audio_up);

    /* what the caller asks for twice, and takes back before it is there */
    pair_up(two);
    CHECK(hfp_audio_connect(&ag->h) && hfp_audio_connect(&ag->h), "asked twice");
    CHECK(count_of(ag->out, "+BCS") == 1, "one offer: %d", count_of(ag->out, "+BCS"));
    CHECK(hfp_audio_disconnect(&ag->h), "taken back");
    hp_pump();
    CHECK(ag->audio_up == 0, "no audio: %d", ag->audio_up);
    CHECK(!hfp_audio_disconnect(&ag->h), "nothing to take back");
    CHECK(hfp_audio_connect(&hf->h), "the HF asks");
    hp_pump();
    CHECK(ag->audio_up == 1 && count_of(ag->out, "+BCS") == 2, "one offer for its AT+BCC: %d",
          count_of(ag->out, "+BCS"));
    CHECK(hfp_audio_connect(&ag->h) && ag->audio_up == 1, "on its way already");
    hfp_audio_state(&ag->h, true);
    CHECK(hfp_audio_connect(&ag->h) && ag->audio_up == 1, "up already");
    /* the HF sets it up itself (4.11.3 lets it only ask, but some do): kept until the call ends */
    pair_up(two);
    hfp_audio_state(&ag->h, true);
    CHECK(ag->audio_down == 0, "kept");
    CHECK(hfp_ag_outgoing(&ag->h) && hfp_ag_ended(&ag->h) && ag->audio_down == 1 && ag->audio_up == 0, "released");

    /* without codec negotiation */
    pair_up(two);
    ag->h.peer_features &= ~(uint32_t)HFP_HFF_CODEC_NEG;
    CHECK(hfp_ag_outgoing(&ag->h) && ag->audio_up == 1 && ag->audio_codec == HFP_CODEC_CVSD, "CVSD at once");
    CHECK(hfp_audio_connect(&ag->h) && ag->audio_up == 1, "once");
    CHECK(hfp_ag_ended(&ag->h) && ag->audio_down == 0, "ended before it is up");
    hfp_audio_state(&ag->h, true);
    CHECK(ag->audio_down == 1, "released when it is up");
    CHECK(hfp_ag_outgoing(&ag->h) && ag->audio_up == 1, "the next call waits for that");
    hfp_audio_state(&ag->h, false);
    CHECK(ag->audio_up == 2, "then has its own");

#if SOFTBR_WITH_CALL_OPTIONS
    /* a call that waits rings when the first ends: with the audio only if the ring tone comes over it */
    for (int ring = 0; ring < 2; ring++) {
        options_up(false, ring != 0);
        CHECK(hfp_ag_outgoing(&ag->h) && hfp_ag_answered(&ag->h), "a call");
        hp_pump();
        hfp_audio_state(&ag->h, true);
        CHECK(hfp_ag_incoming(&ag->h, "77") && hfp_ag_ended(&ag->h), "another waits, the first ends");
        hp_pump();
        CHECK(ag->h.call == HFP_CALL_INCOMING && ag->audio_down == !ring, "ring tone %d: released %d", ring,
              ag->audio_down);
        if (!ring) {
            hfp_audio_state(&ag->h, false);
        }
        CHECK(hfp_ag_ended(&ag->h), "refused");
        hp_pump();
        CHECK(ag->h.call == HFP_CALL_IDLE && ag->audio_down == 1 && ag->audio_up == 1, "no audio left: %d %d",
              ag->audio_up, ag->audio_down);
    }
    /* a held call: its audio stays, also when another rang meanwhile; the end of the held one releases it */
    options_up(false, true);
    CHECK(hfp_ag_outgoing(&ag->h) && hfp_ag_answered(&ag->h), "a call");
    hp_pump();
    hfp_audio_state(&ag->h, true);
    CHECK(hfp_chld(&hf->h, HFP_CHLD_SWAP), "hold");
    hp_pump();
    CHECK(ag->h.call == HFP_CALL_IDLE && ag->h.other == HFP_OTHER_HELD, "held: %u %u", ag->h.call, ag->h.other);
    CHECK(hfp_ag_incoming(&ag->h, "5") && hfp_ag_ended(&ag->h), "another rings and goes");
    CHECK(ag->audio_down == 0 && ag->h.other == HFP_OTHER_HELD, "the held one's audio stays");
    CHECK(hfp_ag_ended(&ag->h), "the held one ends");
    hp_pump();
    CHECK(ag->h.other == HFP_OTHER_NONE && hf->h.other == HFP_OTHER_NONE && ag->audio_down == 1, "all over: %u %u %d",
          ag->h.other, hf->h.other, ag->audio_down);
    CHECK(!hfp_ag_ended(&ag->h), "nothing left to end");
    /* the ring tone's audio goes with a call that is not taken, and stays with one that is */
    options_up(false, true);
    CHECK(hfp_ag_incoming(&ag->h, "5"), "rings");
    hp_pump();
    CHECK(ag->audio_up == 1, "audio for the ring tone");
    hfp_audio_state(&ag->h, true);
    CHECK(hfp_hf_answer(&hf->h), "taken");
    hp_pump();
    CHECK(ag->audio_up == 1 && ag->audio_down == 0 && count_of(ag->out, "+BCS") == 1, "stays, and is not offered again");
    /* a held call without audio (the HF took it away): the ring tone's goes again */
    CHECK(hfp_chld(&hf->h, HFP_CHLD_SWAP), "hold");
    hp_pump();
    hfp_audio_state(&ag->h, false);
    CHECK(ag->h.other == HFP_OTHER_HELD && hfp_ag_incoming(&ag->h, "6"), "held, another rings");
    hp_pump();
    hfp_audio_state(&ag->h, true);
    CHECK(ag->audio_up == 2 && hfp_ag_ended(&ag->h) && ag->audio_down == 1, "audio for the ring tone only: %d %d",
          ag->audio_up, ag->audio_down);
    /* the same, but taken: it is that call's audio from then on, and stays for the held one */
    hfp_audio_state(&ag->h, false);
    CHECK(hfp_ag_incoming(&ag->h, "6"), "another rings");
    hp_pump();
    hfp_audio_state(&ag->h, true);
    CHECK(ag->audio_up == 3 && hfp_ag_answered(&ag->h) && hfp_ag_ended(&ag->h), "taken, ended");
    CHECK(ag->h.other == HFP_OTHER_HELD && ag->audio_down == 1, "one is held: %u %d", ag->h.other, ag->audio_down);
#else
    (void)hf;
#endif
    printf("HFP AG: the audio follows the call while it is set up or released: ended early, the next one early, "
           "refused, taken back\n");
}

/* The set-up's order (4.2.1), whatever else is asked for during it. */
static void test_set_up_order(void)
{
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    H[1].other = -1; /* the AG is scripted */
    hp_t *ag = &H[0], *hf = &H[1];
    CHECK(hfp_set_speaker(&hf->h, 3) || true, "gain before the connection");
    hfp_connected(&hf->h);
    CHECK(hfp_set_speaker(&hf->h, 5) && hfp_set_speaker(&hf->h, 6) && hfp_set_mic(&hf->h, 4), "gains during it");
    CHECK(hfp_send_command(&hf->h, "AT+XYZ"), "a command of the caller's during it");
    const char *want[] = { "AT+BRSF=", "AT+XYZ", "AT+CIND=?", "AT+CIND?", "AT+CMER=" };
    const char *answer[] = { "\r\n+BRSF: 0\r\n\r\nOK\r\n", "\r\nOK\r\n",
                             "\r\n+CIND: (\"call\",(0,1)),(\"callsetup\",(0-3)),(\"signal\",(0-5))\r\n\r\nOK\r\n",
                             "\r\n+CIND: 0,0,2\r\n\r\nOK\r\n", "\r\nOK\r\n" };
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        CHECK(!hf->h.slc && strncmp(hf->out, want[i], strlen(want[i])) == 0, "step %zu: \"%s\", not \"%s\"", i,
              hf->out, want[i]);
        hf->out_n = 0u;
        hf->out[0] = '\0';
        feed(1, answer[i]);
    }
    CHECK(hf->h.slc && !hfp_ag_answered(&ag->h), "up");
    for (int i = 0; i < 12; i++) {
        feed(1, "\r\nOK\r\n");
    }
    CHECK(count_of(hf->out, "AT+VGS=") == 1 && strstr(hf->out, "AT+VGS=6\r") && strstr(hf->out, "AT+VGM=4\r"),
          "the gains, once, as they are: %s", hf->out);
    feed(1, "\r\n+CIEV: 0,1\r\n\r\n+CIEV: 3,4\r\n");
#if SOFTBR_WITH_CALL_OPTIONS
    CHECK(hf->ev[HFP_EV_IND] == 2 && hf->last_value[HFP_EV_IND] == ((HFP_IND_SIGNAL << 8) | 4),
          "position 0 is no indicator that the AG lacks: %d", hf->ev[HFP_EV_IND]);
    CHECK(hf->h.i_held == 0u, "nor its callheld");
#endif

#if SOFTBR_WITH_CALL_OPTIONS
    /* the AG: up after both of the HF's last questions, in either order, or some time after the last sign of it */
    static const char *const last[2][2] = { { "AT+CHLD=?\r", "AT+BIND=1,2\rAT+BIND=?\rAT+BIND?\r" },
                                            { "AT+BIND=1,2\rAT+BIND=?\rAT+BIND?\r", "AT+CHLD=?\r" } };
    for (int k = 0; k < 4; k++) {
        hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
        H[0].other = -1;
        hfp_connected(&ag->h);
        feed(0, "AT+BRSF=510\rAT+BAC=1,2\rAT+CIND=?\rAT+CIND?\rAT+CMER=3,0,0,1\r");
        CHECK(!ag->h.slc && !hfp_ag_incoming(&ag->h, "1"), "order %d: not up after AT+CMER", k);
        if (k < 2) {
            feed(0, last[k][0]);
            CHECK(!ag->h.slc, "order %d: not up after one question", k);
            feed(0, last[k][1]);
            CHECK(ag->h.slc && ag->ev[HFP_EV_CONNECTED] == 1, "order %d: up after both", k);
        } else {
            for (unsigned t = 1; t < HFP_CHLD_TICKS; t++) {
                hfp_tick(&ag->h);
            }
            if (k == 3) {
                feed(0, last[0][0]); /* it goes on: the time starts again */
                for (unsigned t = 1; t < HFP_CHLD_TICKS; t++) {
                    hfp_tick(&ag->h);
                }
            }
            CHECK(!ag->h.slc, "order %d: not yet", k);
            hfp_tick(&ag->h);
            CHECK(ag->h.slc && ag->ev[HFP_EV_CONNECTED] == 1, "order %d: up without the rest", k);
        }
        feed(0, "AT+CHLD=?\rAT+BIND?\r");
        CHECK(ag->ev[HFP_EV_CONNECTED] == 1, "order %d: told once", k);
    }
    /* an HF with only one of the two */
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    H[0].other = -1;
    hfp_connected(&ag->h);
    feed(0, "AT+BRSF=2\rAT+CIND=?\rAT+CIND?\rAT+CMER=3,0,0,1\r");
    CHECK(!ag->h.slc, "three-way calling: not up before AT+CHLD=?");
    feed(0, "AT+CHLD=?\r");
    CHECK(ag->h.slc, "without HF indicators: up after it");
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    H[0].other = -1;
    hfp_connected(&ag->h);
    feed(0, "AT+BRSF=256\rAT+CIND=?\rAT+CIND?\rAT+CMER=3,0,0,1\r");
    CHECK(!ag->h.slc, "HF indicators: not up before AT+BIND?");
    feed(0, "AT+BIND?\r");
    CHECK(ag->h.slc, "without three-way calling: up after it");
    /* an HF that asks AT+CHLD=? early: not up before AT+CMER */
    hp_init(HFP_ROLE_AG, HFP_ROLE_HF);
    H[0].other = -1;
    hfp_connected(&ag->h);
    feed(0, "AT+BRSF=2\rAT+CHLD=?\rAT+CIND=?\rAT+CIND?\r");
    CHECK(!ag->h.slc, "AT+CHLD=? early");
    feed(0, "AT+CMER=3,0,0,1\r");
    CHECK(ag->h.slc, "up after AT+CMER then");
#endif
    printf("HFP: the set-up keeps its order with gains and commands asked for during it; the AG waits for the HF's last "
           "question\n");
}

/* More commands than fit while the AG is slow: refused, not lost; what is urgent still goes next. */
static void test_full_queue(void)
{
    pair_up((1u << HFP_CODEC_CVSD) | (1u << HFP_CODEC_MSBC));
    hp_t *hf = &H[1];
    hp_ticks(2);
    H[1].other = -1;
    hf->ev[HFP_EV_RESULT] = 0;
    int taken = 0;
    for (int i = 0; i < 12; i++) {
        char b[32];
        snprintf(b, sizeof(b), "AT+X%d", i);
        taken += hfp_send_command(&hf->h, b) ? 1 : 0;
    }
    CHECK(taken == (int)HFP_QUEUE - 1, "%d taken", taken);
    CHECK(!hfp_hf_dial(&hf->h, "1") && !hfp_hf_room(&hf->h) && !hfp_audio_connect(&hf->h), "no more");
    CHECK(hfp_set_speaker(&hf->h, 1) && hfp_set_speaker(&hf->h, 2) && hfp_set_mic(&hf->h, 9), "gains are kept");
    hf->out_n = 0u;
    hf->out[0] = '\0';
    feed(1, "\r\n+BCS: 2\r\n");
    CHECK(!hfp_hf_hangup(&hf->h), "the last place is taken");
    feed(1, "\r\nOK\r\n");
    CHECK(strcmp(hf->out, "AT+BCS=2\r") == 0, "the codec goes next: %s", hf->out);
    feed(1, "\r\nOK\r\n");
    CHECK(hf->h.codec == HFP_CODEC_MSBC && hfp_hf_hangup(&hf->h), "agreed; hanging up");
    feed(1, "\r\nOK\r\n");
    CHECK(strstr(hf->out, "AT+X1\rAT+CHUP\r") != NULL, "goes next: %s", hf->out);
    for (int i = 0; i < 12; i++) {
        feed(1, "\r\nOK\r\n");
    }
    CHECK(hf->ev[HFP_EV_RESULT] == taken, "every command taken has its result: %d", hf->ev[HFP_EV_RESULT]);
    CHECK(strstr(hf->out, "AT+X6\rAT+VGS=2\rAT+VGM=9\r") && count_of(hf->out, "AT+VGS=") == 1,
          "the gains when nothing waits, as they are: %s", hf->out);
    CHECK(hf->h.q_n == 0u && hfp_hf_room(&hf->h) && hfp_hf_dial(&hf->h, "1"), "room again");
    printf("HFP HF: %d commands wait at most, the next is refused; a codec offer and hanging up go next, gains once\n",
           taken);
}

/* Numbers and values that would break a line or an indicator */
static void test_bad_values(void)
{
    pair_up((1u << HFP_CODEC_CVSD) | (1u << HFP_CODEC_MSBC));
    hp_t *ag = &H[0], *hf = &H[1];
    CHECK(hfp_ag_incoming(&ag->h, "+65\"1\r\n2\t3"), "a number with a quote and line ends");
    hp_pump();
    CHECK(strcmp(ag->h.number, "+65123") == 0 && strcmp(hf->h.number, "+65123") == 0 &&
          strstr(ag->out, "+CLIP: \"+65123\",145\r\n"), "without them: \"%s\" \"%s\"", ag->h.number, hf->h.number);
    CHECK(hfp_ag_ended(&ag->h), "ended");
    CHECK(hfp_ag_incoming(&ag->h, "123456789012345678901234567890"), "a long one");
    hp_pump();
    CHECK(strcmp(hf->h.number, "12345678901234567890123") == 0, "cut: %s", hf->h.number);
    CHECK(hfp_ag_ended(&ag->h), "ended");
    hp_pump();
#if SOFTBR_WITH_CALL_OPTIONS
    CHECK(hf->h.number[0] == '\0', "the number goes with the call: %s", hf->h.number);
#endif
    const uint32_t e0 = ag->h.errors_sent;
    const int d0 = ag->ev[HFP_EV_DIAL];
    feed(0, "ATD;\rATD>1;\rATD\"\";\r");
    CHECK(ag->h.errors_sent == e0 + 3u && ag->h.call == HFP_CALL_IDLE && ag->ev[HFP_EV_DIAL] == d0,
          "no number, one from the memory: ERROR, %u", (unsigned)(ag->h.errors_sent - e0));
    feed(0, "ATD12\"3;\r");
    CHECK(ag->h.call == HFP_CALL_DIALING && strcmp(ag->h.number, "123") == 0 && strcmp(ag->last_text, "123") == 0,
          "dialled: %s %s", ag->h.number, ag->last_text);
    CHECK(hfp_ag_ended(&ag->h), "ended");
    hp_pump();
    /* the HF: positions that no indicator has, values out of range */
    const uint8_t call = hf->h.call;
    feed(1, "\r\n+CIEV: 258,1\r\n\r\n+CIEV: 0,1\r\n\r\n+CIEV: -254,1\r\n\r\n+CIEV: 2,2\r\n\r\n+CIEV: 3,9\r\n");
    hp_ticks(4);
    CHECK(hf->h.call == call, "no call from them: %u", hf->h.call);
#if SOFTBR_WITH_CALL_OPTIONS
    memset(hf->ev, 0, sizeof(hf->ev));
    const int before = hf->ev[HFP_EV_IND];
    feed(1, "\r\n+CIEV: 5,6\r\n\r\n+CIEV: 1,2\r\n\r\n+CIEV: 261,3\r\n\r\n+CIEV: 0,1\r\n");
    CHECK(hf->ev[HFP_EV_IND] == before, "no indicator from them: %d", hf->ev[HFP_EV_IND]);
    feed(1, "\r\n+CIEV: 5,3\r\n");
    CHECK(hf->ev[HFP_EV_IND] == before + 1, "one that is right");
    /* AT+CHLD=2 without an answer is forgotten; a third call leaves the held one's number */
    pair_up(1u << HFP_CODEC_CVSD);
    CHECK(hfp_ag_outgoing(&ag->h) && hfp_ag_answered(&ag->h), "a call");
    hp_pump();
    H[1].other = -1;
    CHECK(hfp_chld(&hf->h, HFP_CHLD_SWAP) && hf->h.chld != 0xFFu, "hold, asked");
    hp_ticks(HFP_CMD_TICKS + 1);
    CHECK(hf->h.chld == 0xFFu, "no answer: forgotten");
    H[1].other = 0;
    CHECK(hfp_ag_incoming(&ag->h, "77"), "another call");
    hp_pump();
    CHECK(hfp_chld(&hf->h, HFP_CHLD_SWAP), "taken, the first held");
    hp_pump();
    CHECK(hf->h.other == HFP_OTHER_HELD, "held: %u", hf->h.other);
    char held[HFP_NUMBER_MAX];
    snprintf(held, sizeof(held), "%s", "42");
    memcpy(hf->h.other_number, held, sizeof(held));
    feed(1, "\r\n+CCWA: \"99\",129\r\n");
    CHECK(strcmp(hf->h.other_number, "42") == 0, "the held one's number stays: %s", hf->h.other_number);
    /* a call is dialled while another one waits: its number is not the waiting one's */
    pair_up(1u << HFP_CODEC_CVSD);
    CHECK(hfp_ag_incoming(&ag->h, "11") && hfp_ag_answered(&ag->h) && hfp_ag_incoming(&ag->h, "22"), "one waits");
    hp_pump();
    H[1].other = -1;
    CHECK(hf->h.other == HFP_OTHER_WAITING && strcmp(hf->h.other_number, "22") == 0, "waiting: %s", hf->h.other_number);
    feed(1, "\r\n+CIEV: 3,2\r\n");
    CHECK(hf->h.call == HFP_CALL_DIALING && hf->h.number[0] == '\0' && strcmp(hf->h.other_number, "11") == 0,
          "dialled: %u \"%s\" \"%s\"", hf->h.call, hf->h.number, hf->h.other_number);
#endif
    printf("HFP: numbers without quotes and line ends, ATD without a number refused, +CIEV positions and values "
           "checked\n");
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
    test_crossed_pn();
    test_hfp_pair(true);
    test_hfp_pair(false);
    test_hfp_msbc_fallback();
#if SOFTBR_WITH_CALL_OPTIONS
    test_two_calls();
    test_call_options();
    test_options_scripted();
    test_vr_status();
    test_vr_after_call();
    test_safety();
    test_response_and_hold();
    test_hold_scripted();
    test_voice_tag();
    test_call_list();
    test_echo_and_network();
    test_list_scripted();
#endif
    test_hsp_pair();
    test_ag_robust();
    test_hf_robust();
    test_audio_wanted();
    test_set_up_order();
    test_full_queue();
    test_bad_values();
    if (g_fail) {
        printf("%d FAILED\n", g_fail);
        return 1;
    }
    printf("rfcomm/hfp: all passed\n");
    return 0;
}
