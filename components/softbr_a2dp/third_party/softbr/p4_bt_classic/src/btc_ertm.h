/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * L2CAP's enhanced retransmission mode (Core Spec Vol 3 Part A 8.6.5) for one channel: numbered frames with a
 * checksum, acknowledged by the other side, sent again when one is missing, and SDUs in several frames. AVRCP's
 * channels for browsing and cover art have to use it.
 *
 * One SDU of ours is on its way at a time, in as many frames as the peer's MPS and window ask for; btc_ertm_send says
 * no until all of them are acknowledged. Frames of the peer are taken in order only: after a gap REJ asks for them
 * again from there, and nothing has to be stored but the SDU that is being put together. We are never busy (RNR is
 * understood, not sent), and the checksum is always used.
 *
 * No calls out but send and deliver; time comes from btc_ertm_tick, about twice a second.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* The longest SDU each way, and the most of it in one frame: the L2CAP payload of 668 bytes without the control field,
 * the SDU length and the checksum. */
#define BTC_ERTM_SDU    662u
#define BTC_ERTM_MPS    662u
#define BTC_ERTM_FRAME  (BTC_ERTM_MPS + 6u)
#define BTC_ERTM_MPS_MIN 48u /* less than any L2CAP takes: 64 frames would not be enough for an SDU */
#define BTC_ERTM_WINDOW 8u  /* frames the peer may send before our answer */
#define BTC_ERTM_TRIES  10u /* and how often it may send one */
/* The timers go into our configuration response, in ms; the least the specification allows without a flush timeout. */
#define BTC_ERTM_RETRANSMISSION_MS 2000u
#define BTC_ERTM_MONITOR_MS        12000u

typedef struct {
    void *ctx;
    /* A frame, an L2CAP PDU with its header; false: no room, it is tried again. */
    bool (*send)(void *ctx, const uint8_t *pdu, uint16_t len);
    /* A whole SDU; valid during the call. btc_ertm_send may be called from it. */
    void (*deliver)(void *ctx, const uint8_t *sdu, uint16_t len);
    /* Asked before each frame with data: false holds it back, and all after it, until btc_ertm_resume finds that it
     * may go. NULL: always. */
    bool (*may_send)(void *ctx);
    /* One that may_send let go is on its way. May be NULL. */
    void (*sent)(void *ctx);
} btc_ertm_ops_t;

/* From both sides' configuration. */
typedef struct {
    uint16_t local_cid, remote_cid; /* they are part of the checksum */
    uint16_t mps;                   /* what the peer takes in a frame */
    uint8_t  window;                /* frames it takes before its answer, 1..63 */
    uint8_t  tries;                 /* how often it wants a frame at most; 0: no limit */
} btc_ertm_cfg_t;

/* A channel's configuration while it is agreed on (btc_l2cap_avdtp.cpp). */
typedef struct {
    /* The peer's request was fine, refused once, and what is in it */
    bool     cfg_ok, cfg_refused;
    uint8_t  peer_window, peer_tries;
    uint16_t peer_mps;
    /* Ours, when the peer took less than we asked for (once); mps 0: not so */
    uint8_t  our_window;
    uint16_t our_mps, our_mtu;
} btc_ertm_neg_t;

typedef struct {
    btc_ertm_ops_t ops;
    btc_ertm_cfg_t cfg;
    bool     open;
    /* Sending: the SDU's frames count from 0; frame n has the number tx_base + n. */
    uint8_t  tx_base;
    uint8_t  tx_frames;   /* 0: nothing to send */
    uint8_t  tx_acked;    /* frames 0..tx_acked - 1 have arrived */
    uint8_t  tx_next;     /* the next one to go out */
    uint8_t  tx_high;     /* one more than the last that ever went out */
    uint8_t  tx_again;    /* times it went back without an acknowledgement since */
    bool     polling;     /* asked "what have you got" (P bit): nothing goes out before the answer (F bit) */
    bool     peer_busy;
    uint8_t  polls;
    uint8_t  timer;       /* ticks left; 0: off */
    /* Receiving */
    uint8_t  rx_next;     /* the number expected */
    bool     rx_rejected; /* the gap has been reported */
    bool     ack_due, final_due, reject_due;
    uint16_t rx_len;      /* of the SDU that is put together; 0: none */
    uint16_t rx_have;
    uint16_t tx_len;
    uint8_t  tx[BTC_ERTM_SDU];
    uint8_t  rx[BTC_ERTM_SDU];
} btc_ertm_t;

void btc_ertm_open(btc_ertm_t *e, const btc_ertm_cfg_t *cfg, const btc_ertm_ops_t *ops);
void btc_ertm_close(btc_ertm_t *e);
/* False: another SDU is on its way, or this one is too long. While btc_ertm_idle, an SDU may be made in e->tx itself. */
bool btc_ertm_send(btc_ertm_t *e, const uint8_t *sdu, uint16_t len);
bool btc_ertm_idle(const btc_ertm_t *e); /* btc_ertm_send would take one */
/* A received L2CAP payload; a tick. False: the channel is of no use any more and has to be closed. */
bool btc_ertm_on_pdu(btc_ertm_t *e, const uint8_t *p, uint16_t len);
bool btc_ertm_tick(btc_ertm_t *e);
/* Whether a frame waits that was held back or found no room; sending it without waiting for the next tick. */
bool btc_ertm_due(const btc_ertm_t *e);
void btc_ertm_resume(btc_ertm_t *e);

/* Music and such a channel on one link. The music's bitrate takes about all that the link carries (btc_rate.h), so a
 * frame goes only when the radio has nothing to send and no sound waits, or after BTC_GAP_WAIT_US at the latest. Answers
 * as fast as they are asked for took half of the link and brought the music down to the lowest bitrate (2026-12-24).
 * After a frame of 40 ms the music has a delay, which a link that is 92 % busy takes 0.5 s to make up for: with 250 ms the
 * next frame came on top of it, and a sink that buffers 150 ms ran dry (2026-12-25). A device that waits for an answer
 * or an acknowledgement does so for 2 s or longer. */
#define BTC_GAP_WAIT_US 1000000
typedef struct {
    int64_t since_us; /* a frame has waited since; 0: none does */
} btc_gap_t;

/* What btc_gap_may_send takes as `idle`. A C3 makes the next packet of music for 5 ms, about as long as its link then
 * stands empty, and what asks here runs only after that: it found a packet on its way each time and waited BTC_GAP_WAIT_US
 * for every frame (2026-12-25). So it is as good that the link ran empty since the last frame (`emptied`) and only one
 * packet is on its way now. */
static inline bool btc_gap_idle(bool emptied, int on_its_way, int waiting)
{
    return waiting <= 0 && (on_its_way <= 0 || (emptied && on_its_way == 1));
}

/* A frame may go now, while the stream plays. `idle`: nothing of the music is on its way or waits. */
static inline bool btc_gap_may_send(btc_gap_t *p, int64_t now_us, bool idle)
{
    p->since_us = p->since_us == 0 ? now_us : p->since_us;
    return idle || now_us - p->since_us >= BTC_GAP_WAIT_US;
}

/* It went: the next one's wait begins anew. Not before, since a frame that found no room has waited for nothing. */
static inline void btc_gap_sent(btc_gap_t *p)
{
    p->since_us = 0;
}

/* CRC-16 of x^16 + x^15 + x^2 + 1, lowest bit first, from `crc` on (0 at the start). */
uint16_t btc_ertm_crc(uint16_t crc, const uint8_t *p, uint16_t len);
