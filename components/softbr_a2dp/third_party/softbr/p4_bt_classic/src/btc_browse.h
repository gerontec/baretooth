/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AVRCP browsing (AVRCP 1.5 chapter 6.10, on L2CAP PSM 0x001B in enhanced retransmission mode, btc_ertm.h): the
 * folders and tracks of a player, and playing one of them. SOFTBR_WITH_BROWSING, off unless asked for.
 *
 * Target. A source with a library (btc_upper_ops_t.library) shows it as one player: folders, the tracks in them and
 * the list that is playing now. Items are asked for one by one and written into the answer at once, as many as fit
 * the controller's MTU, so nothing of the library is kept here. Not in it: search, adding to the playing list.
 *
 * Controller. A sink opens the channel when it is first asked to browse, picks the player (the one that plays, else the
 * first that can be browsed) and then lists, goes into folders and plays, one request at a time; what comes back goes
 * to btc_upper_ops_t.on_browse.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "softbr_features.h"
#include "btc_ertm.h"

#define BTC_L2CAP_PSM_BROWSE 0x001Bu

#define BTC_FOLDER_ROOT        ((uint64_t)0u)  /* folders by their UID; the root has none */
#define BTC_FOLDER_NOW_PLAYING (~(uint64_t)0u) /* the list that is playing, if the library has one */
#define BTC_BROWSE_DEPTH       8u              /* folders within folders */
#define BTC_ITEM_TEXT          128u            /* with its end; longer ones are cut at a character */

/* A folder or a track. Texts are UTF-8 and terminated, NULL or empty: none. */
typedef struct {
    uint64_t    uid;         /* its number in the whole library, never 0 */
    bool        folder;
    bool        playable;    /* a folder that can be played as a whole; every track can */
    const char *name;
    const char *artist;
    const char *album;
    uint32_t    duration_ms; /* 0: unknown */
} btc_item_t;

/* The library of a source. The calls come from the host's event task, which the link waits for: they answer from
 * memory. Texts stay valid until the next call. */
typedef struct {
    void       *ctx;
    const char *name;                                 /* the player's */
    uint32_t  (*count)(void *ctx, uint64_t folder);   /* items in it; NULL: there is no library */
    bool      (*item)(void *ctx, uint64_t folder, uint32_t index, btc_item_t *out);
    bool      (*play)(void *ctx, uint64_t uid);       /* false: cannot */
    volatile uint16_t serial;                         /* another number after every change of the library */
} btc_library_t;

/* The status of an answer: AVRCP's own, and two of ours. */
#define BTC_BROWSE_ERR_UIDS_CHANGED  0x05u
#define BTC_BROWSE_OK                0x04u
#define BTC_BROWSE_ERR_NO_SUCH_ITEM  0x09u
#define BTC_BROWSE_ERR_NOT_BROWSABLE 0x12u
#define BTC_BROWSE_ERR_NO_CHANNEL    0xFEu /* the device has no browsing, or the channel went */
#define BTC_BROWSE_ERR_NO_ANSWER     0xFFu

typedef enum {
    BTC_BROWSE_EVT_OPENED = 1, /* the answer to _OPEN; value: items in the folder the player starts in */
    BTC_BROWSE_EVT_ITEM,       /* one item of a list, value: its place in the folder */
    BTC_BROWSE_EVT_LISTED,     /* the end of the list, value: how many came */
    BTC_BROWSE_EVT_MOVED,      /* the answer to _ENTER and _LEAVE, value: items in the folder */
    BTC_BROWSE_EVT_PLAYS,      /* the answer to _PLAY */
    BTC_BROWSE_EVT_CHANGED,    /* the library (value 0) or the playing list (1) is another one: list again */
} btc_browse_event_id_t;

typedef struct {
    btc_browse_event_id_t id;
    uint8_t               status;
    uint32_t              value;
    const btc_item_t     *item; /* _ITEM; valid during the call */
} btc_browse_event_t;

typedef enum {
    BTC_BROWSE_NONE = 0,
    BTC_BROWSE_OPEN,  /* pick a player and go to where it starts */
    BTC_BROWSE_LIST,  /* `count` items from `first` on, of the folder or the playing list */
    BTC_BROWSE_ENTER, /* the folder `uid` of the present one */
    BTC_BROWSE_LEAVE, /* the folder above */
    BTC_BROWSE_PLAY,  /* `uid` */
} btc_browse_op_t;

typedef struct {
    btc_browse_op_t op;
    bool            now_playing; /* _LIST, _PLAY: the playing list instead of the folder */
    uint32_t        first, count;
    uint64_t        uid;
} btc_browse_request_t;

#if SOFTBR_WITH_BROWSING
typedef struct {
    btc_ertm_t e;
    /* The channel's configuration: the peer's request was fine, refused once, and what is in it */
    bool     cfg_ok, cfg_refused;
    uint8_t  peer_window, peer_tries;
    uint16_t peer_mps;
    /* Ours, when the peer took less than we asked for (once); mps 0: not so */
    uint8_t  our_window;
    uint16_t our_mps, our_mtu;
    uint16_t mtu; /* the peer's, for our answers */
    /* Target: the folders from the root to the present one */
    uint64_t path[BTC_BROWSE_DEPTH];
    uint8_t  depth;
    /* Controller: what the present request waits for, the label it went out with and the ticks since */
    btc_browse_request_t req;
    uint8_t  step;
    uint8_t  label;
    uint8_t  ticks;
    bool     unsent;
    bool     features_known, has_ertm; /* of the peer's L2CAP */
    bool     ready;                    /* a player is picked */
    bool     addressed;                /* and told that it is to play */
    uint16_t player;
    uint16_t counter;                  /* the player's UID counter: a number of the state of its library */
    uint32_t came;
    char     text[3][BTC_ITEM_TEXT];
} btc_browse_t;
#endif

/* Music and browsing on one link. The music's bitrate takes about all that the link carries (btc_rate.h), so an answer
 * goes only when the radio has nothing to send and no sound waits, or after BTC_BROWSE_WAIT_US at the latest. Answers
 * as fast as they are asked for took half of the link and brought the music down to the lowest bitrate (2026-12-24). */
#define BTC_BROWSE_WAIT_US 250000
typedef struct {
    int64_t since_us; /* an answer has waited since; 0: none does */
} btc_browse_pace_t;

/* A frame may go now, while the stream plays. `idle`: nothing of the music is on its way or waits. */
static inline bool btc_browse_may_send(btc_browse_pace_t *p, int64_t now_us, bool idle)
{
    p->since_us = p->since_us == 0 ? now_us : p->since_us;
    if (!idle && now_us - p->since_us < BTC_BROWSE_WAIT_US) {
        return false;
    }
    p->since_us = 0;
    return true;
}

struct btc_upper;

#ifdef __cplusplus
/* All of them no more than a false without SOFTBR_WITH_BROWSING. */
#if SOFTBR_WITH_BROWSING
/* Whether this side takes a browsing channel that the peer opens. */
bool btc_browse_served(const struct btc_upper *u);
void btc_browse_opened(struct btc_upper *u, uint16_t local_cid, uint16_t remote_cid, uint16_t mtu);
void btc_browse_closed(struct btc_upper *u);
/* False: the channel has to be closed. */
bool btc_browse_on_pdu(struct btc_upper *u, const uint8_t *p, uint16_t len);
bool btc_browse_tick(struct btc_upper *u);
/* Something waits to be sent (btc_upper_ops_t.browse_may_send, or a full queue): _resume soon, not at the next tick. */
bool btc_browse_due(const struct btc_upper *u);
void btc_browse_resume(struct btc_upper *u);
/* The answer about the peer's L2CAP: whether it has enhanced retransmission mode. */
void btc_browse_features(struct btc_upper *u, bool has_ertm);
/* AVRCP's control channel: the commands about players and items (0x60, 0x74): the error for a rejection, or _OK */
uint8_t btc_browse_command(struct btc_upper *u, uint8_t pdu, const uint8_t *q, uint16_t n);
/* ... their answers, and the events that end what is known of the library */
void btc_browse_answer(struct btc_upper *u, uint8_t pdu, uint8_t status);
void btc_browse_changed(struct btc_upper *u, bool now_playing);
#endif

/* In btc_l2cap_avdtp.cpp */
bool btc_upper_browse_ready(struct btc_upper *u);    /* the control channel is up, which has to be there first */
bool btc_upper_browse_open(struct btc_upper *u);     /* asks the peer for the channel */
bool btc_upper_browse_features(struct btc_upper *u); /* asks for the peer's L2CAP features */
/* In btc_avrcp.cpp: SetAddressedPlayer and PlayItem */
bool btc_avrcp_address_player(struct btc_upper *u, uint16_t player);
bool btc_avrcp_play_item(struct btc_upper *u, uint8_t scope, uint64_t uid, uint16_t counter);
uint8_t btc_avrcp_play_status(struct btc_upper *u); /* our player's */
#endif
