/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * RFCOMM 1.2 (TS 07.10 basic option) over one L2CAP channel on PSM 0x0003: the multiplexer (DLCI 0), data link
 * connections with credit-based flow control, and the multiplexer control commands a serial port emulation needs
 * (PN, MSC, RPN, RLS, Test, FCon/FCoff, NSC). Initiator and responder. No heap, no locks: the caller runs every call
 * from one task.
 *
 * It does not know about L2CAP: the caller opens the channel, tells rfcomm_l2cap_open and _closed, hands every frame
 * received to rfcomm_input and sends what ops.send gives it.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Data link connections at once: a profile's channel and one more being opened or closed. */
#define RFCOMM_MAX_DLC      2u
/* The largest information field we take or send in one frame (N1). 127 is the default of TS 07.10; AT traffic
 * fits easily. The peer's L2CAP MTU can lower it. */
#define RFCOMM_N1_MAX       127u
/* Credits given to the peer at the start and topped up to (RFCOMM 1.2 6.5: 0..7 in PN). */
#define RFCOMM_CREDITS      7u
/* Bytes waiting to be sent per DLC: two of the longest AT answers we build (an AG's +CIND=? and its OK). */
#define RFCOMM_TXQ          512u
/* Ticks (btc_upper's clock, about half a second) for an answer to SABM, DISC, PN or MSC: T1 and T2 of TS 07.10
 * (RFCOMM 1.2 5.3: at least 10 s, 60 s at most for SABM). */
#define RFCOMM_T1_TICKS     40u
/* Ticks after UA until a DLC whose peer sent no MSC counts as open all the same. */
#define RFCOMM_MSC_TICKS    4u

/* The longest frame: address, control, two length bytes, a credit byte, N1 bytes, FCS. */
#define RFCOMM_FRAME_MAX    (6u + RFCOMM_N1_MAX)

typedef enum {
    RFCOMM_DLC_CLOSED = 0,
    RFCOMM_DLC_PN,       /* our PN command is out */
    RFCOMM_DLC_SABM,     /* our SABM is out */
    RFCOMM_DLC_MSC,      /* connected (UA), modem status still being exchanged */
    RFCOMM_DLC_OPEN,
    RFCOMM_DLC_DISC,     /* our DISC is out */
} rfcomm_dlc_state_t;

typedef struct {
    void *ctx;
    /* One frame for the L2CAP channel. False: no room below. Data stays queued and goes with a later call; a control
     * frame is lost and its timer (T1) ends the attempt. */
    bool (*send)(void *ctx, const uint8_t *frame, uint16_t len);
    /* The peer opens a DLC to our server channel (1..30): true accepts it. NULL accepts none. */
    bool (*accept)(void *ctx, uint8_t server_channel);
    /* A DLC is open for data (ok), or our attempt to open one failed (ok false). */
    void (*on_open)(void *ctx, uint8_t dlci, bool ok);
    void (*on_close)(void *ctx, uint8_t dlci);
    void (*on_data)(void *ctx, uint8_t dlci, const uint8_t *p, uint16_t len);
    /* The multiplexer is up or down. Down: the caller may close the L2CAP channel (it is ours to close when we
     * opened it). */
    void (*on_session)(void *ctx, bool up);
} rfcomm_ops_t;

typedef struct {
    uint8_t  state;          /* rfcomm_dlc_state_t */
    uint8_t  dlci;
    bool     credit_flow;    /* credit-based flow control agreed in PN */
    bool     pn_done;
    bool     msc_sent;
    bool     msc_acked;
    bool     peer_msc;       /* the peer's MSC command came */
    bool     peer_fc;        /* the peer's FC bit: it cannot take data now (without credit flow) */
    uint8_t  tx_credits;     /* frames the peer lets us send */
    uint8_t  rx_credits;     /* frames we let the peer send, still to come */
    uint16_t n1;             /* information bytes per frame, both ways */
    uint8_t  timer;          /* ticks left for the answer we wait for, 0 none */
    uint16_t q_head, q_len;  /* bytes waiting to be sent */
    uint8_t  q[RFCOMM_TXQ];
} rfcomm_dlc_t;

typedef struct {
    rfcomm_ops_t ops;
    bool     l2cap_up;
    bool     initiator;      /* we opened the session (SABM on DLCI 0) */
    bool     l2cap_ours;     /* we opened the L2CAP channel: the initiator when both start the session at once */
    uint8_t  mux;            /* 0 down, 1 our SABM out, 2 up, 3 our DISC out */
    uint8_t  mux_timer;
    uint16_t l2cap_mtu;      /* the peer's MTU for the channel */
    bool     peer_fcoff;     /* aggregate flow off (FCoff) */
    uint8_t  pending_open;   /* server channel to open once the multiplexer is up, 0 none */
    rfcomm_dlc_t dlc[RFCOMM_MAX_DLC];
    /* counters, for tests and the diagnosis */
    uint32_t frames_rx, frames_tx, fcs_errors, bad_frames, tx_blocked;
} rfcomm_t;

void rfcomm_init(rfcomm_t *r, const rfcomm_ops_t *ops);
/* The L2CAP channel opened: initiator when we opened it (we then start the multiplexer when a DLC is asked for). */
void rfcomm_l2cap_open(rfcomm_t *r, bool initiator, uint16_t peer_mtu);
/* The L2CAP channel went: every DLC closes, the multiplexer is down. */
void rfcomm_l2cap_closed(rfcomm_t *r);
/* One frame from the channel. */
void rfcomm_input(rfcomm_t *r, const uint8_t *p, uint16_t len);
/* About twice a second: timeouts, and what could not be sent. */
void rfcomm_tick(rfcomm_t *r);

/* Opens a DLC to the peer's server channel (1..30) and the multiplexer first if it is down. False: no room, or no
 * L2CAP channel. The result comes through ops.on_open. */
bool rfcomm_connect(rfcomm_t *r, uint8_t server_channel);
/* Queues bytes for an open DLC: returns how many were taken (all of them unless the queue is full). */
size_t rfcomm_write(rfcomm_t *r, uint8_t dlci, const uint8_t *p, size_t len);
/* How many it takes now */
size_t rfcomm_room(rfcomm_t *r, uint8_t dlci);
/* Closes a DLC (DISC). The multiplexer stays up: rfcomm_close_session closes it. */
void rfcomm_disconnect(rfcomm_t *r, uint8_t dlci);
/* Closes everything (DISC on DLCI 0). */
void rfcomm_close_session(rfcomm_t *r);

bool rfcomm_is_open(const rfcomm_t *r, uint8_t dlci);
uint8_t rfcomm_server_channel(uint8_t dlci);

/* TS 07.10 FCS (CRC-8, x^8 + x^2 + x + 1, reflected, preset ones, ones complement), over `n` bytes. */
uint8_t rfcomm_fcs(const uint8_t *p, size_t n);

#ifdef __cplusplus
}
#endif
