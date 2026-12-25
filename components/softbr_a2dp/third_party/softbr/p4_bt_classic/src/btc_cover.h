/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AVRCP cover art (AVRCP 1.6 chapter 5.14): the picture of the track that plays, with OBEX requests of the Basic
 * Imaging Profile on an L2CAP channel of its own in enhanced retransmission mode (btc_ertm.h). SOFTBR_WITH_COVER_ART,
 * off unless asked for.
 *
 * Target. A source has one picture at a time, a JPEG in the application's memory (btc_upper_ops_t.cover). Controllers
 * find the channel in the service record, and learn the picture's number, its image handle, with the title and the rest
 * once they have opened it. The same JPEG is the image and its thumbnail; other sizes and formats are not made. With
 * browsing the tracks of the library have pictures too (btc_library_t.picture), with handles of their own range.
 *
 * Controller. A sink looks the channel up a moment after the remote control is there, opens it and asks for the
 * thumbnail of every track that has one, a JPEG of 200 x 200. It is passed on in pieces as they come
 * (btc_upper_ops_t.on_cover), and nothing of it is kept here. Pictures of the items of a list come when they are asked
 * for (btc_cover_item), one at a time and after that of a track that has just begun.
 *
 * A piece goes out for each request, on both sides: OBEX's single response mode, where all of them follow by
 * themselves, is not used, so that the music on the same link has its gaps.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "softbr_features.h"
#include "btc_ertm.h"

#define BTC_L2CAP_PSM_COVER 0x1005u   /* ours, in the source's service record */
#define BTC_COVER_SERIALS   4999999u  /* an image handle has seven digits: these are for the track that plays ... */
#define BTC_COVER_ITEMS     4999999u  /* ... and as many after 5000000 for the items of the library */
#define BTC_COVER_HANDLES   10000000u /* as many as seven digits can say: a picture of a source of any make, plus 1 */

/* A source's picture. The bytes stay as they are until the next one is set. */
typedef struct {
    const uint8_t *jpeg; /* NULL: the track has none */
    uint32_t       len;
    uint16_t       width, height;
    uint32_t       serial; /* its image handle, 1 to BTC_COVER_SERIALS, another with every picture */
} btc_cover_t;

typedef enum {
    BTC_COVER_EVT_BEGIN = 1, /* a picture; total: its length, 0 when the source does not say */
    BTC_COVER_EVT_DATA,      /* the next piece of it */
    BTC_COVER_EVT_END,       /* status: BTC_COVER_OK: that was all of it, else the pieces are of no use */
    BTC_COVER_EVT_NONE,      /* the track that plays has no picture; status: why, if the source had promised one. Or
                              * the answer to btc_cover_item: nothing came */
} btc_cover_event_id_t;

/* The status of _END: an OBEX response of the source, or one of these. */
#define BTC_COVER_OK             0u
#define BTC_COVER_ERR_REPLACED   1u /* another track plays */
#define BTC_COVER_ERR_NO_CHANNEL 2u /* the channel went */
#define BTC_COVER_ERR_BAD        3u /* no sense in the answers */

typedef struct {
    btc_cover_event_id_t id;
    uint8_t              status;
    uint32_t             total;
    const uint8_t       *data; /* _DATA; valid during the call */
    uint16_t             len;
    uint32_t             item;  /* btc_item_t.picture; 0: it is the track that plays */
} btc_cover_event_t;

#if SOFTBR_WITH_COVER_ART
typedef struct {
    btc_ertm_t     e;
    btc_ertm_neg_t n;         /* the channel's configuration */
    uint16_t       mtu;       /* the peer's */
    uint16_t       packet;    /* the longest OBEX packet it takes */
    bool           connected; /* the OBEX session is there */
    /* Target: the picture that is asked for, how much of it has gone, and its length when it began */
    uint8_t        kind;
    uint32_t       serial, at, all;
    /* Controller */
    uint8_t        step, ticks;
    uint8_t        wait;      /* ticks until the channel is looked up; 0: not at all */
    uint8_t        tries;     /* times it was, without a picture since */
    bool           unsent;
    bool           begun;     /* _BEGIN has been told, _END has not */
    bool           stale;     /* another track plays than the one whose picture comes */
    bool           told;      /* the track's attributes had a handle */
    bool           drop;      /* the channel is of no use */
    uint8_t        empty;     /* answers in a row without a piece of the picture */
    uint32_t       total;     /* the picture's length, 0: not said */
    uint32_t       got;       /* bytes of it that came */
    uint16_t       psm;       /* the source's */
    uint32_t       id;        /* the session's number, for every request */
    char           handle[8]; /* the picture of the track that plays; empty: it has none */
    bool           due;       /* it is to be asked for, or told that there is none */
    bool           of_item;   /* what comes is `item`, and not the track's */
    uint32_t       item;      /* the one that was asked for (btc_cover_item) */
    uint16_t       sdp_tx;    /* its request's number */
    uint16_t       sdp_have;  /* bytes of the service record in e.rx, before the channel is there */
} btc_cover_link_t;
#endif

struct btc_upper;

#ifdef __cplusplus
#if SOFTBR_WITH_COVER_ART
/* Controller: the remote control channel is there; it went. */
void btc_cover_start(struct btc_upper *u);
void btc_cover_stop(struct btc_upper *u);
/* The picture's channel or the question before it: the answer of the service record (PSM, 0: no pictures), the channel's
 * way. _closed: we gave it up; _gone: it is closed on both sides. */
uint8_t *btc_cover_scratch(struct btc_upper *u, uint16_t *room); /* for the answer, while there is no channel */
void btc_cover_found(struct btc_upper *u, uint16_t psm);
void btc_cover_opened(struct btc_upper *u, uint16_t local_cid, uint16_t remote_cid, uint16_t mtu);
void btc_cover_closed(struct btc_upper *u);
void btc_cover_gone(struct btc_upper *u, bool channel);
/* False: the channel has to be closed. */
bool btc_cover_on_pdu(struct btc_upper *u, const uint8_t *p, uint16_t len);
bool btc_cover_tick(struct btc_upper *u);
/* As btc_browse_due and btc_browse_resume. */
bool btc_cover_due(const struct btc_upper *u);
void btc_cover_resume(struct btc_upper *u);

/* AVRCP's control channel. Target: the image handle for the attributes of the track, an empty text without a picture or
 * before the controller has a session. Controller: whether to ask for it, and what the attributes had. */
void btc_cover_handle(const struct btc_upper *u, char (&text)[8]);
/* The same for an item of the library, by its number. */
void btc_cover_item_handle(const struct btc_upper *u, uint32_t number, char (&text)[8]);
/* Controller: the picture of an item. False: there are no pictures, or the last one has not come yet. */
bool btc_cover_item(struct btc_upper *u, uint32_t picture);
bool btc_cover_wanted(const struct btc_upper *u);
void btc_cover_track_begin(struct btc_upper *u);
void btc_cover_track(struct btc_upper *u, const uint8_t *text, uint16_t len);
void btc_cover_track_end(struct btc_upper *u);

/* In btc_l2cap_avdtp.cpp: asks the source's service record, opens the channel. False: not now. */
bool btc_upper_cover_lookup(struct btc_upper *u);
bool btc_upper_cover_open(struct btc_upper *u, uint16_t psm);
#endif
#if SOFTBR_WITH_ERTM
/* btc_ertm_ops_t.send, may_send and sent for a channel of the btc_upper_t that is ctx */
bool btc_upper_ertm_send(void *ctx, const uint8_t *pdu, uint16_t len);
bool btc_upper_ertm_may_send(void *ctx);
void btc_upper_ertm_sent(void *ctx);
#endif
#endif
