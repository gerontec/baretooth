/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AVRCP browsing of an A2DP source and sink (see btc_browse.h).
 */
#include "btc_l2cap_avdtp.h"

#include <initializer_list>
#include <stdio.h>
#include <string.h>

#if SOFTBR_WITH_BROWSING

namespace {

enum : uint8_t {
    PDU_SET_ADDRESSED_PLAYER = 0x60u,
    PDU_SET_BROWSED_PLAYER   = 0x70u,
    PDU_GET_FOLDER_ITEMS     = 0x71u,
    PDU_CHANGE_PATH          = 0x72u,
    PDU_GET_ITEM_ATTRIBUTES  = 0x73u,
    PDU_PLAY_ITEM            = 0x74u,
    PDU_GET_TOTAL_ITEMS      = 0x75u,
    PDU_SEARCH               = 0x80u,
    PDU_ADD_TO_NOW_PLAYING   = 0x90u,
    PDU_GENERAL_REJECT       = 0xA0u,

    OK                    = BTC_BROWSE_OK,
    ERR_INVALID_COMMAND   = 0x00u,
    ERR_INVALID_PARAMETER = 0x01u,
    ERR_INTERNAL          = 0x03u,
    ERR_UIDS_CHANGED      = BTC_BROWSE_ERR_UIDS_CHANGED,
    ERR_DIRECTION         = 0x07u,
    ERR_NOT_A_FOLDER      = 0x08u,
    ERR_DOES_NOT_EXIST    = 0x09u,
    ERR_SCOPE             = 0x0Au,
    ERR_RANGE             = 0x0Bu,
    ERR_FOLDER            = 0x0Cu, /* it cannot be played */
    ERR_LIST_FULL         = BTC_BROWSE_ERR_LIST_FULL,
    ERR_NO_SEARCH         = BTC_BROWSE_ERR_NO_SEARCH,
    ERR_PLAYER            = 0x11u,
    ERR_NOT_ADDRESSED     = 0x13u,
    ERR_NO_RESULTS        = BTC_BROWSE_ERR_NO_RESULTS,

    SCOPE_PLAYERS     = 0u,
    SCOPE_FOLDER      = 1u,
    SCOPE_RESULTS     = 2u,
    SCOPE_NOW_PLAYING = 3u,

    ITEM_PLAYER = 1u,
    ITEM_FOLDER = 2u,
    ITEM_TRACK  = 3u,

    ATTR_TITLE    = 1u,
    ATTR_ARTIST   = 2u,
    ATTR_ALBUM    = 3u,
    ATTR_DURATION = 7u,
    ATTR_PICTURE  = 8u, /* its image handle (btc_cover.h) */
};
constexpr bool     kController = SOFTBR_WITH_SINK != 0;
constexpr uint16_t kPlayer   = 1u; /* ours */
constexpr uint16_t kUtf8     = 0x006Au;
constexpr uint16_t kAscii    = 0x0003u;
constexpr uint8_t  kWait     = 20u; /* ticks for an answer: a phone may have to look at its library first */
constexpr uint32_t kPlayers  = 8u;  /* that a sink looks at */
constexpr uint16_t kHead     = 6u;  /* AVCTP header, PDU, length */
#if SOFTBR_WITH_COVER_ART
constexpr uint32_t kNoHandle = ~0u;
#endif

/* The steps of a request of the controller */
enum : uint8_t { IDLE = 0u, FEATURES, CHANNEL, PLAYERS, PLAYER, ITEMS, PATH, SEARCHING, PLAYING, ADDRESSING };

uint16_t rd16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
uint32_t rd32(const uint8_t *p) { return ((uint32_t)rd16(p) << 16) | rd16(&p[2]); }
uint64_t rd64(const uint8_t *p) { return ((uint64_t)rd32(p) << 32) | rd32(&p[4]); }

/* A message being written: what does not fit is left out, and `full` says so; `less`: an attribute was left out. */
struct Out {
    uint8_t *p;
    uint16_t at, room;
    bool     full, less;

    void bytes(const void *src, uint16_t n)
    {
        if (n > room - at) {
            full = true;
            return;
        }
        memcpy(&p[at], src, n);
        at = (uint16_t)(at + n);
    }
    void n8(uint8_t v) { bytes(&v, 1u); }
    void n16(uint16_t v)
    {
        const uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v };
        bytes(b, 2u);
    }
    void n32(uint32_t v)
    {
        n16((uint16_t)(v >> 16));
        n16((uint16_t)v);
    }
    void n64(uint64_t v)
    {
        n32((uint32_t)(v >> 32));
        n32((uint32_t)v);
    }
    /* Character set, length and text, cut at a character to what an item may have */
    void text(const char *s)
    {
        size_t n = s ? strnlen(s, BTC_ITEM_TEXT) : 0u;
        if (n == BTC_ITEM_TEXT) {
            n--;
            while (n > 0u && ((uint8_t)s[n] & 0xC0u) == 0x80u) {
                n--;
            }
        }
        n16(kUtf8);
        n16((uint16_t)n);
        bytes(s ? s : "", (uint16_t)n);
    }
    void set16(uint16_t where, uint16_t v)
    {
        p[where]      = (uint8_t)(v >> 8);
        p[where + 1u] = (uint8_t)v;
    }
};

/* A message is made where it is sent from: the channel has to be idle. */
Out begin(btc_upper_t *u, uint8_t label, bool response, uint8_t pdu)
{
    btc_browse_t  *b = &u->br;
    const uint16_t room = b->mtu < BTC_ERTM_SDU ? b->mtu : (uint16_t)BTC_ERTM_SDU;
    Out o = { b->e.tx, 0u, room, false, false };
    o.n8((uint8_t)((label << 4) | (response ? 0x02u : 0x00u)));
    o.n16(0x110Eu);
    o.n8(pdu);
    o.n16(0u);
    return o;
}

bool finish(btc_upper_t *u, Out *o)
{
    o->set16(4u, (uint16_t)(o->at - kHead));
    return btc_ertm_send(&u->br.e, o->p, o->at);
}

/* A text that came, kept with an end. */
const char *keep(char (&dst)[BTC_ITEM_TEXT], const uint8_t *p, uint16_t n)
{
    size_t k = n;
    if (k >= sizeof(dst)) {
        k = sizeof(dst) - 1u;
        while (k > 0u && (p[k] & 0xC0u) == 0x80u) {
            k--;
        }
    }
    memcpy(dst, p, k);
    dst[k] = '\0';
    return dst;
}

/* ==== Target ==== */

const btc_library_t *library(const btc_upper_t *u)
{
    const btc_library_t *l = u->ops.library;
    const bool sink = SOFTBR_WITH_SINK != 0 && (SOFTBR_WITH_SOURCE == 0 || u->role == BTC_UPPER_SINK);
    return !sink && l && l->count && l->item ? l : nullptr;
}

/* The folder a scope means now, or the error. */
uint8_t folder_of(const btc_upper_t *u, const btc_library_t *l, uint8_t scope, uint64_t *folder)
{
    const btc_browse_t *b = &u->br;
    if (scope == SCOPE_NOW_PLAYING) {
        *folder = BTC_FOLDER_NOW_PLAYING;
        return OK;
    }
    if (scope == SCOPE_RESULTS && l->search) {
        *folder = BTC_FOLDER_RESULTS;
        return b->found && b->found_in == l->serial ? OK : ERR_NO_RESULTS;
    }
    *folder = b->depth > 0u ? b->path[b->depth - 1u] : BTC_FOLDER_ROOT;
    return scope == SCOPE_FOLDER ? OK : ERR_SCOPE;
}

bool get(const btc_library_t *l, uint64_t folder, uint32_t i, btc_item_t *it)
{
    memset(it, 0, sizeof(*it));
    return l->item(l->ctx, folder, i, it) && it->uid != 0u;
}

bool find(const btc_library_t *l, uint64_t folder, uint64_t uid, btc_item_t *it)
{
    const uint32_t n = l->count(l->ctx, folder);
    for (uint32_t i = 0u; i < n; i++) {
        if (get(l, folder, i, it) && it->uid == uid) {
            return true;
        }
    }
    return false;
}

/* The attributes in `want` (bit n: attribute n) that the item has; those that find no room are left out. */
void put_attributes(const btc_upper_t *u, Out *o, const btc_item_t *it, uint32_t want)
{
    const uint16_t count = o->at;
    uint8_t        n     = 0u;
    o->n8(0u);
    char picture[8] = "";
#if SOFTBR_WITH_COVER_ART
    btc_cover_item_handle(u, it->picture, picture);
#else
    (void)u;
#endif
    for (const uint8_t id : { ATTR_TITLE, ATTR_ARTIST, ATTR_ALBUM, ATTR_DURATION, ATTR_PICTURE }) {
        char        ms[11] = "";
        const char *s      = id == ATTR_TITLE ? it->name : id == ATTR_ARTIST ? it->artist : id == ATTR_ALBUM ? it->album
                             : id == ATTR_PICTURE ? picture : ms;
        if (id == ATTR_DURATION && it->duration_ms != 0u) {
            snprintf(ms, sizeof(ms), "%lu", (unsigned long)it->duration_ms);
        }
        if (!(want & (1u << id)) || s == nullptr || s[0] == '\0' || o->full) {
            continue;
        }
        const uint16_t from = o->at;
        o->n32(id);
        o->text(s);
        if (o->full) {
            o->full = false;
            o->less = true;
            o->at   = from;
        } else {
            n++;
        }
    }
    if (!o->full) {
        o->p[count] = n;
    }
}

/* The list of attributes of a command: how many, and their numbers; `none`: 0xFF is allowed for none at all. */
bool wanted(const uint8_t *q, uint16_t n, bool none, uint32_t *want)
{
    if (n < 1u || (q[0] != 0xFFu && n < 1u + 4u * (uint32_t)q[0]) || (q[0] == 0xFFu && !none)) {
        return false;
    }
    *want = q[0] == 0u ? ~0u : 0u;
    for (uint8_t i = 0u; q[0] != 0xFFu && i < q[0]; i++) {
        const uint32_t id = rd32(&q[1u + 4u * i]);
        *want |= id < 32u ? 1u << id : 0u;
    }
    return true;
}

void put_player(btc_upper_t *u, const btc_library_t *l, Out *o)
{
    /* The keys we take: play, stop, pause, rewind, fast forward, forward (octet 5), backward (6); advanced control,
     * browsing, search, adding to the playing list, UIDs that are unique (7); the playing list, the number of items,
     * cover art (8) */
    uint8_t can[16] = {};
    can[5] = 0xB7u;
    can[6] = 0x01u;
    can[7] = (uint8_t)(0x4Cu | (l->search ? 0x10u : 0x00u) | (l->add ? 0x20u : 0x00u));
    can[8] = l->add || l->count(l->ctx, BTC_FOLDER_NOW_PLAYING) > 0u ? 0x0Au : 0x08u; /* an empty one can be added to */
#if SOFTBR_WITH_COVER_ART
    can[8] |= u->ops.cover ? 0x10u : 0x00u;
#endif
    o->n8(ITEM_PLAYER);
    const uint16_t len = o->at;
    o->n16(0u);
    o->n16(kPlayer);
    o->n8(1u);   /* audio */
    o->n32(0u);  /* neither an audio book nor a podcast */
    o->n8(btc_avrcp_play_status(u));
    o->bytes(can, sizeof(can));
    o->text(l->name);
    if (!o->full) {
        o->set16(len, (uint16_t)(o->at - len - 2u));
    }
}

void put_item(const btc_upper_t *u, Out *o, const btc_item_t *it, uint32_t want)
{
    o->n8(it->folder ? ITEM_FOLDER : ITEM_TRACK);
    const uint16_t len = o->at;
    o->n16(0u);
    o->n64(it->uid);
    o->n8(0u); /* a folder of all sorts; a track with sound */
    if (it->folder) {
        o->n8(it->playable ? 1u : 0u);
    }
    o->text(it->name);
    if (!it->folder) {
        put_attributes(u, o, it, want);
    }
    if (!o->full) {
        o->set16(len, (uint16_t)(o->at - len - 2u));
    }
}

/* GetFolderItems: the items from `first` to `last` that fit; the controller asks again for the others. */
uint8_t tg_items(btc_upper_t *u, const btc_library_t *l, const uint8_t *q, uint16_t n, Out *o)
{
    uint32_t want   = 0u;
    uint64_t folder = 0u;
    if (n < 10u || !wanted(&q[9], (uint16_t)(n - 9u), true, &want)) {
        return ERR_INVALID_PARAMETER;
    }
    const uint32_t first = rd32(&q[1]), last = rd32(&q[5]);
    const bool     players = q[0] == SCOPE_PLAYERS;
    const uint8_t  st = players ? (uint8_t)OK : folder_of(u, l, q[0], &folder);
    if (st != OK) {
        return st;
    }
    const uint32_t have = players ? 1u : l->count(l->ctx, folder);
    if (first > last || first >= have) {
        return ERR_RANGE;
    }
    o->n8(OK);
    o->n16(l->serial);
    const uint16_t count = o->at;
    uint16_t       put   = 0u;
    o->n16(0u);
    for (uint32_t i = first; i <= last && i < have && put < 0xFFFFu; i++) {
        const uint16_t from = o->at;
        btc_item_t     it;
        if (players) {
            put_player(u, l, o);
        } else if (get(l, folder, i, &it)) {
            put_item(u, o, &it, want);
        } else {
            break;
        }
        if (o->full || (o->less && put > 0u)) { /* it goes whole into the next answer */
            o->full = false;
            o->at   = from;
            break;
        }
        put++;
    }
    o->set16(count, put);
    return put > 0u ? OK : ERR_INTERNAL;
}

uint8_t tg_path(btc_upper_t *u, const btc_library_t *l, const uint8_t *q, uint16_t n, Out *o)
{
    btc_browse_t *b = &u->br;
    if (n < 11u) {
        return ERR_INVALID_PARAMETER;
    }
    if (rd16(q) != l->serial) {
        return ERR_UIDS_CHANGED;
    }
    uint64_t folder = 0u;
    folder_of(u, l, SCOPE_FOLDER, &folder);
    if (q[2] == 0u) { /* up */
        if (b->depth == 0u) {
            return ERR_DOES_NOT_EXIST;
        }
        b->depth--;
    } else if (q[2] == 1u) {
        const uint64_t uid = rd64(&q[3]);
        btc_item_t     it;
        if (!find(l, folder, uid, &it)) {
            return ERR_DOES_NOT_EXIST;
        }
        if (!it.folder) {
            return ERR_NOT_A_FOLDER;
        }
        if (b->depth >= BTC_BROWSE_DEPTH) {
            return ERR_INTERNAL;
        }
        b->path[b->depth++] = uid;
    } else {
        return ERR_DIRECTION;
    }
    b->found = false; /* it was a search in the other folder */
    folder_of(u, l, SCOPE_FOLDER, &folder);
    o->n8(OK);
    o->n32(l->count(l->ctx, folder));
    return OK;
}

uint8_t tg_attributes(btc_upper_t *u, const btc_library_t *l, const uint8_t *q, uint16_t n, Out *o)
{
    uint32_t   want   = 0u;
    uint64_t   folder = 0u;
    btc_item_t it;
    if (n < 12u || !wanted(&q[11], (uint16_t)(n - 11u), false, &want)) {
        return ERR_INVALID_PARAMETER;
    }
    const uint8_t st = folder_of(u, l, q[0], &folder);
    if (st != OK) {
        return st;
    }
    if (rd16(&q[9]) != l->serial) {
        return ERR_UIDS_CHANGED;
    }
    if (!find(l, folder, rd64(&q[1]), &it)) {
        return ERR_DOES_NOT_EXIST;
    }
    o->n8(OK);
    put_attributes(u, o, &it, want);
    return OK;
}

uint8_t tg_search(btc_upper_t *u, const btc_library_t *l, const uint8_t *q, uint16_t n, Out *o)
{
    btc_browse_t  *b   = &u->br;
    const uint16_t len = n < 4u ? (uint16_t)0u : rd16(&q[2]);
    uint64_t folder = 0u;
    if (!l->search) {
        return ERR_NO_SEARCH;
    }
    if (len == 0u || len > n - 4u || (rd16(q) != kUtf8 && rd16(q) != kAscii)) {
        return ERR_INVALID_PARAMETER;
    }
    const char *what = keep(b->text[0], &q[4], len);
    if (what[0] == '\0') {
        return ERR_INVALID_PARAMETER; /* a zero in front, or not UTF-8: nothing is left of it */
    }
    folder_of(u, l, SCOPE_FOLDER, &folder);
    const uint32_t hits = l->search(l->ctx, folder, what);
    b->found    = true;
    b->found_in = l->serial;
    o->n8(OK);
    o->n16(l->serial);
    o->n32(hits);
    return OK;
}

uint8_t tg_answer(btc_upper_t *u, const btc_library_t *l, uint8_t pdu, const uint8_t *q, uint16_t n, Out *o)
{
    btc_browse_t *b = &u->br;
    uint64_t folder = 0u;
    uint8_t  st     = OK;
    switch (pdu) {
    case PDU_SET_BROWSED_PLAYER:
        if (n < 2u) {
            return ERR_INVALID_PARAMETER;
        }
        if (rd16(q) != kPlayer) {
            return ERR_PLAYER;
        }
        b->depth = 0u; /* at the root: no folder names */
        b->found = false;
        o->n8(OK);
        o->n16(l->serial);
        o->n32(l->count(l->ctx, BTC_FOLDER_ROOT));
        o->n16(kUtf8);
        o->n8(0u);
        return OK;
    case PDU_GET_FOLDER_ITEMS:
        return tg_items(u, l, q, n, o);
    case PDU_CHANGE_PATH:
        return tg_path(u, l, q, n, o);
    case PDU_GET_ITEM_ATTRIBUTES:
        return tg_attributes(u, l, q, n, o);
    case PDU_GET_TOTAL_ITEMS:
        if (n < 1u) {
            return ERR_INVALID_PARAMETER;
        }
        if (q[0] != SCOPE_PLAYERS && (st = folder_of(u, l, q[0], &folder)) != OK) {
            return st;
        }
        o->n8(OK);
        o->n16(l->serial);
        o->n32(q[0] == SCOPE_PLAYERS ? 1u : l->count(l->ctx, folder));
        return OK;
    case PDU_SEARCH:
        return tg_search(u, l, q, n, o);
    default:
        return ERR_INVALID_COMMAND;
    }
}

void tg_command(btc_upper_t *u, uint8_t label, const uint8_t *p, uint16_t len)
{
    const btc_library_t *l = library(u);
    if (len < 3u || !btc_ertm_idle(&u->br.e)) {
        return; /* a second command before the answer to the first has arrived: nobody does that */
    }
    const uint16_t n   = rd16(&p[1]);
    const uint8_t  pdu = p[0];
    Out            o   = begin(u, label, true, pdu);
    uint8_t        st  = ERR_INVALID_COMMAND;
    if (l != nullptr) {
        st = 3u + (uint32_t)n > len ? (uint8_t)ERR_INVALID_PARAMETER : tg_answer(u, l, pdu, &p[3], n, &o);
    }
    if (st != OK) {
        /* An unknown command has an answer of its own; the others give the reason in the place of the status. */
        o = begin(u, label, true, st == ERR_INVALID_COMMAND ? (uint8_t)PDU_GENERAL_REJECT : pdu);
        o.n8(st);
    }
    finish(u, &o);
}

/* ==== Controller ==== */

void tell(btc_upper_t *u, btc_browse_event_id_t id, uint8_t status, uint32_t value, const btc_item_t *item = nullptr)
{
    if (u->ops.on_browse) {
        const btc_browse_event_t ev = { id, status, value, item };
        u->ops.on_browse(u->ops.ctx, &ev);
    }
}

/* The request is over. A list says how many items came, however it ended. */
void done(btc_upper_t *u, uint8_t status, uint32_t value = 0u)
{
    static const btc_browse_event_id_t kEvent[] = { BTC_BROWSE_EVT_OPENED, BTC_BROWSE_EVT_OPENED, BTC_BROWSE_EVT_LISTED,
                                                    BTC_BROWSE_EVT_MOVED,  BTC_BROWSE_EVT_MOVED,  BTC_BROWSE_EVT_PLAYS,
                                                    BTC_BROWSE_EVT_FOUND,  BTC_BROWSE_EVT_ADDED };
    btc_browse_t               *b  = &u->br;
    const btc_browse_event_id_t id = kEvent[b->req.op];
    value     = b->req.op == BTC_BROWSE_LIST ? b->came : value;
    b->step   = IDLE;
    b->unsent = false;
    b->req.op = BTC_BROWSE_NONE;
    tell(u, id, status, value);
}

uint8_t scope_of(btc_browse_in_t in)
{
    return in == BTC_IN_PLAYING ? SCOPE_NOW_PLAYING : in == BTC_IN_RESULTS ? SCOPE_RESULTS : SCOPE_FOLDER;
}

/* The command of a step on the browsing channel */
uint8_t pdu_of(uint8_t step)
{
    return step == PLAYER ? PDU_SET_BROWSED_PLAYER : step == PATH ? PDU_CHANGE_PATH : step == SEARCHING ? PDU_SEARCH
                                                                                    : PDU_GET_FOLDER_ITEMS;
}

/* The message or the question of the present step. What cannot go out now does so at a tick. */
void ask(btc_upper_t *u, uint8_t step)
{
    btc_browse_t *b = &u->br;
    b->step   = step;
    b->ticks  = 0u;
    b->unsent = false;
    bool ok   = true;
    if (step == FEATURES) {
        ok = btc_upper_browse_features(u);
    } else if (step == CHANNEL) {
        ok = btc_upper_browse_open(u);
    } else if (step == PLAYING) {
        ok = btc_avrcp_item(u, b->req.op == BTC_BROWSE_ADD, scope_of(b->req.in), b->req.uid, b->counter);
    } else if (step == ADDRESSING) {
        ok = btc_avrcp_address_player(u, b->player);
    } else if (!btc_ertm_idle(&b->e)) {
        ok = false;
    } else {
        b->label = (uint8_t)((b->label + 1u) & 0x0Fu);
        Out o = begin(u, b->label, false, pdu_of(step));
        if (step == PLAYERS) {
            o.n8(SCOPE_PLAYERS);
            o.n32(0u);
            o.n32(kPlayers - 1u);
            o.n8(0xFFu);
        } else if (step == PLAYER) {
            o.n16(b->player);
        } else if (step == PATH) {
            o.n16(b->counter);
            o.n8(b->req.op == BTC_BROWSE_ENTER ? 1u : 0u);
            o.n64(b->req.op == BTC_BROWSE_ENTER ? b->req.uid : 0u);
        } else if (step == SEARCHING) {
            o.text(b->text[0]);
        } else {
            o.n8(scope_of(b->req.in));
            o.n32(b->req.first + b->came);
            o.n32(b->req.first + b->req.count - 1u);
#if SOFTBR_WITH_COVER_ART
            const bool pictures = btc_cover_wanted(u);
#else
            const bool pictures = false;
#endif
            o.n8(pictures ? 4u : 3u);
            o.n32(ATTR_ARTIST);
            o.n32(ATTR_ALBUM);
            o.n32(ATTR_DURATION);
            if (pictures) {
                o.n32(ATTR_PICTURE);
            }
        }
        ok = finish(u, &o);
    }
    b->unsent = !ok;
}

/* A track's attributes, from their count on. */
void ct_attributes(btc_browse_t *b, btc_item_t *it, const uint8_t *p, uint16_t n)
{
    uint16_t at = 1u;
    for (uint8_t i = 0u; n > 0u && i < p[0] && at + 8u <= n; i++) {
        const uint32_t id  = rd32(&p[at]);
        const uint16_t len = rd16(&p[at + 6u]);
        at = (uint16_t)(at + 8u);
        if (len > n - at) {
            return;
        }
        if (id == ATTR_ARTIST) {
            it->artist = keep(b->text[1], &p[at], len);
        } else if (id == ATTR_ALBUM) {
            it->album = keep(b->text[2], &p[at], len);
        } else if (id == ATTR_DURATION) {
            for (uint16_t k = 0u; k < len && p[at + k] >= '0' && p[at + k] <= '9'; k++) {
                it->duration_ms = it->duration_ms * 10u + (uint32_t)(p[at + k] - '0');
            }
        }
#if SOFTBR_WITH_COVER_ART
        if (id == ATTR_PICTURE && len == 7u) {
            uint32_t handle = 0u;
            for (uint8_t k = 0u; k < 7u; k++) {
                const uint8_t d = (uint8_t)(p[at + k] - '0');
                handle = d > 9u || handle == kNoHandle ? kNoHandle : handle * 10u + d;
            }
            it->picture = handle == kNoHandle ? 0u : handle + 1u;
        }
#endif
        at = (uint16_t)(at + len);
    }
}

/* One item of a list; false: not what the list should have, or cut short. */
bool ct_item(btc_upper_t *u, uint8_t type, const uint8_t *p, uint16_t n)
{
    btc_browse_t *b  = &u->br;
    btc_item_t    it = {};
    const uint16_t fixed = type == ITEM_FOLDER ? 14u : 13u; /* up to the name */
    if ((type != ITEM_FOLDER && type != ITEM_TRACK) || n < fixed || rd16(&p[fixed - 2u]) > n - fixed) {
        return false;
    }
    const uint16_t name = rd16(&p[fixed - 2u]);
    it.uid      = rd64(p);
    it.folder   = type == ITEM_FOLDER;
    it.playable = !it.folder || p[9] == 1u;
    it.name     = keep(b->text[0], &p[fixed], name);
    if (!it.folder) {
        ct_attributes(b, &it, &p[fixed + name], (uint16_t)(n - fixed - name));
    }
    tell(u, BTC_BROWSE_EVT_ITEM, OK, b->req.first + b->came, &it);
    return true;
}

/* A player that can be browsed: the one that plays, else the first. */
void ct_player(btc_browse_t *b, uint8_t type, const uint8_t *p, uint16_t n, uint8_t *best)
{
    if (type != ITEM_PLAYER || n < 24u || !(p[8u + 7u] & 0x08u)) {
        return;
    }
    const uint8_t worth = p[7] == 1u ? 2u : 1u;
    if (worth > *best) {
        *best     = worth;
        b->player = rd16(p);
    }
}

void ct_items(btc_upper_t *u, const uint8_t *q, uint16_t n)
{
    btc_browse_t *b = &u->br;
    if (n < 5u) {
        done(u, ERR_INTERNAL);
        return;
    }
    const uint16_t items = rd16(&q[3]);
    const uint8_t  step  = b->step;
    const uint32_t before = b->came;
    uint8_t        best  = 0u;
    uint16_t       at    = 5u;
    b->counter = rd16(&q[1]);
    for (uint16_t i = 0u; i < items && at + 3u <= n; i++) {
        const uint8_t  type = q[at];
        const uint16_t len  = rd16(&q[at + 1u]);
        at = (uint16_t)(at + 3u);
        if (len > n - at) {
            break;
        }
        if (step == PLAYERS) {
            ct_player(b, type, &q[at], len, &best);
        } else if (b->came < b->req.count && ct_item(u, type, &q[at], len)) {
            b->came++;
        }
        if (b->step != step) {
            return; /* the channel went during the call */
        }
        at = (uint16_t)(at + len);
    }
    if (step == PLAYERS) {
        if (best == 0u) {
            done(u, BTC_BROWSE_ERR_NOT_BROWSABLE);
        } else {
            ask(u, PLAYER);
        }
    } else if (b->came < b->req.count && b->came > before) {
        ask(u, ITEMS); /* as many as fit came: the next ones */
    } else {
        done(u, OK);
    }
}

void ct_response(btc_upper_t *u, uint8_t label, const uint8_t *p, uint16_t len)
{
    btc_browse_t *b    = &u->br;
    const uint8_t step = b->step;
    if (len < 3u || label != b->label || b->unsent || step < PLAYERS || step > SEARCHING) {
        return;
    }
    if (p[0] != pdu_of(step) && p[0] != PDU_GENERAL_REJECT) {
        return;
    }
    const uint8_t *q  = &p[3];
    uint16_t       n  = rd16(&p[1]);
    n = n > len - 3u ? (uint16_t)(len - 3u) : n;
    const uint8_t  st = n == 0u ? (uint8_t)ERR_INTERNAL : q[0];
    if (st != OK) {
        /* A list that ends before the last item asked for */
        const bool end = step == ITEMS && st == ERR_RANGE;
        if ((step == PLAYER || step == SEARCHING) && st == ERR_NOT_ADDRESSED && !b->addressed) {
            b->addressed = true; /* tried once: some players can be browsed or searched only then */
            ask(u, ADDRESSING);
            return;
        }
        done(u, end ? (uint8_t)OK : st);
    } else if (step == PLAYER) {
        if (n < 7u) {
            done(u, ERR_INTERNAL);
            return;
        }
        b->counter = rd16(&q[1]);
        b->ready   = true;
        done(u, OK, rd32(&q[3]));
    } else if (step == PATH) {
        done(u, n >= 5u ? OK : ERR_INTERNAL, n >= 5u ? rd32(&q[1]) : 0u);
    } else if (step == SEARCHING) {
        if (n >= 7u) {
            b->counter = rd16(&q[1]);
        }
        done(u, n >= 7u ? OK : ERR_INTERNAL, n >= 7u ? rd32(&q[3]) : 0u);
    } else {
        ct_items(u, q, n);
    }
}

void on_sdu(void *ctx, const uint8_t *p, uint16_t len)
{
    btc_upper_t  *u     = static_cast<btc_upper_t *>(ctx);
    const uint8_t label = (uint8_t)(p[0] >> 4);
    if (len < 3u || (p[0] & 0x0Cu) != 0u) {
        return; /* this channel has no fragments */
    }
    const bool response = (p[0] & 0x02u) != 0u;
    if (rd16(&p[1]) != 0x110Eu) {
        if (!response && btc_ertm_idle(&u->br.e)) {
            const uint8_t r[3] = { (uint8_t)((label << 4) | 0x03u), p[1], p[2] }; /* invalid PID */
            btc_ertm_send(&u->br.e, r, sizeof(r));
        }
        return;
    }
    if (!response) {
        tg_command(u, label, &p[3], (uint16_t)(len - 3u));
    } else if (kController) {
        ct_response(u, label, &p[3], (uint16_t)(len - 3u));
    }
}

} /* namespace */

bool btc_browse_served(const btc_upper_t *u)
{
    return library(u) != nullptr;
}

void btc_browse_opened(btc_upper_t *u, uint16_t local_cid, uint16_t remote_cid, uint16_t mtu)
{
    btc_browse_t         *b   = &u->br;
    const btc_ertm_cfg_t  cfg = { local_cid, remote_cid, b->n.peer_mps, b->n.peer_window, b->n.peer_tries };
    const btc_ertm_ops_t  ops = { u, btc_upper_ertm_send, on_sdu, btc_upper_ertm_may_send, btc_upper_ertm_sent };
    btc_ertm_open(&b->e, &cfg, &ops);
    b->mtu   = mtu;
    b->depth = 0u;
    b->found = false;
    if (kController && b->step == CHANNEL) {
        ask(u, PLAYERS);
    }
}

void btc_browse_closed(btc_upper_t *u)
{
    btc_browse_t *b = &u->br;
    btc_ertm_close(&b->e);
    b->n     = btc_ertm_neg_t{};
    b->ready = b->addressed = false;
    if (kController && b->step != IDLE) {
        done(u, BTC_BROWSE_ERR_NO_CHANNEL);
    }
}

bool btc_browse_on_pdu(btc_upper_t *u, const uint8_t *p, uint16_t len)
{
    return btc_ertm_on_pdu(&u->br.e, p, len);
}

bool btc_browse_tick(btc_upper_t *u)
{
    btc_browse_t *b = &u->br;
    if (!btc_ertm_tick(&b->e)) {
        return false;
    }
    if (!kController || b->step == IDLE) {
        return true;
    }
    if (++b->ticks > kWait) {
        const bool opening = b->step == CHANNEL;
        done(u, BTC_BROWSE_ERR_NO_ANSWER);
        return !opening; /* a channel that never came about is given up, for another try */
    } else if (b->unsent) {
        const uint8_t t = b->ticks;
        ask(u, b->step);
        b->ticks = t;
    }
    return true;
}

bool btc_browse_due(const btc_upper_t *u)
{
    return btc_ertm_due(&u->br.e);
}

void btc_browse_resume(btc_upper_t *u)
{
    btc_ertm_resume(&u->br.e);
}

void btc_browse_features(btc_upper_t *u, bool has_ertm)
{
    btc_browse_t *b = &u->br;
    b->features_known = true;
    b->has_ertm       = has_ertm;
    if (kController && b->step == FEATURES) {
        if (has_ertm) {
            ask(u, CHANNEL);
        } else {
            done(u, BTC_BROWSE_ERR_NO_CHANNEL);
        }
    }
}

uint8_t btc_browse_command(btc_upper_t *u, uint8_t pdu, const uint8_t *q, uint16_t n)
{
    const btc_library_t *l = library(u);
    btc_item_t it;
    uint64_t   folder = 0u;
    const bool add = pdu == PDU_ADD_TO_NOW_PLAYING;
    if (l == nullptr || (add && !l->add) || (!add && pdu != PDU_SET_ADDRESSED_PLAYER && pdu != PDU_PLAY_ITEM)) {
        return ERR_INVALID_COMMAND;
    }
    if (n < (pdu == PDU_SET_ADDRESSED_PLAYER ? 2u : 11u)) {
        return ERR_INVALID_PARAMETER;
    }
    if (pdu == PDU_SET_ADDRESSED_PLAYER) {
        return rd16(q) == kPlayer ? OK : ERR_PLAYER;
    }
    const uint8_t st = folder_of(u, l, q[0], &folder);
    if (st != OK) {
        return st;
    }
    if (rd16(&q[9]) != l->serial) {
        return ERR_UIDS_CHANGED;
    }
    if (!find(l, folder, rd64(&q[1]), &it)) {
        return ERR_DOES_NOT_EXIST;
    }
    if (it.folder && !it.playable) {
        return ERR_FOLDER;
    }
    if (add) {
        return l->add(l->ctx, it.uid) ? OK : ERR_LIST_FULL;
    }
    return l->play && l->play(l->ctx, it.uid) ? OK : ERR_INTERNAL;
}

void btc_browse_answer(btc_upper_t *u, uint8_t pdu, uint8_t status)
{
    btc_browse_t *b = &u->br;
    if (!kController || b->unsent) {
        return;
    }
    if (b->step == PLAYING && pdu == (b->req.op == BTC_BROWSE_ADD ? PDU_ADD_TO_NOW_PLAYING : PDU_PLAY_ITEM)) {
        if (status == ERR_NOT_ADDRESSED && !b->addressed) {
            b->addressed = true; /* tried once */
            ask(u, ADDRESSING);
        } else {
            done(u, status);
        }
    } else if (b->step == ADDRESSING && pdu == PDU_SET_ADDRESSED_PLAYER) {
        if (status == OK) {
            ask(u, b->req.op == BTC_BROWSE_OPEN ? PLAYER : b->req.op == BTC_BROWSE_SEARCH ? SEARCHING : PLAYING);
        } else {
            done(u, status);
        }
    }
}

void btc_browse_changed(btc_upper_t *u, bool now_playing)
{
    if (kController && u->br.ready) {
        tell(u, BTC_BROWSE_EVT_CHANGED, OK, now_playing ? 1u : 0u);
    }
}

extern "C" bool btc_upper_browse(btc_upper_t *u, const btc_browse_request_t *r)
{
    btc_browse_t *b = u ? &u->br : nullptr;
    if (!b || !r || r->op == BTC_BROWSE_NONE || r->op > BTC_BROWSE_ADD || b->step != IDLE || !u->ops.on_browse ||
        (r->op == BTC_BROWSE_LIST && (r->count == 0u || r->count - 1u > ~r->first)) ||
        (r->op == BTC_BROWSE_SEARCH &&
         (!r->text || keep(b->text[0], reinterpret_cast<const uint8_t *>(r->text), (uint16_t)strnlen(r->text, BTC_ITEM_TEXT))[0] == '\0'))) {
        return false;
    }
    b->req       = *r;
    b->came      = 0u;
    b->addressed = false;
    if (!(r->op == BTC_BROWSE_OPEN ? btc_upper_browse_ready(u) : b->ready)) {
        done(u, BTC_BROWSE_ERR_NO_CHANNEL);
        return true;
    }
    switch (r->op) {
    case BTC_BROWSE_OPEN:
        b->ready = false;
        if (b->e.open) {
            ask(u, PLAYERS);
        } else if (!b->features_known) {
            ask(u, FEATURES);
        } else if (b->has_ertm) {
            ask(u, CHANNEL);
        } else {
            done(u, BTC_BROWSE_ERR_NO_CHANNEL);
        }
        break;
    case BTC_BROWSE_LIST:
        ask(u, ITEMS);
        break;
    case BTC_BROWSE_PLAY:
    case BTC_BROWSE_ADD:
        ask(u, PLAYING);
        break;
    case BTC_BROWSE_SEARCH:
        if (kHead + 4u + strlen(b->text[0]) > b->mtu) {
            done(u, ERR_INTERNAL); /* the device takes only shorter packets than AVRCP asks for (335 bytes) */
        } else {
            ask(u, SEARCHING);
        }
        break;
    default:
        ask(u, PATH);
        break;
    }
    return true;
}

#endif /* SOFTBR_WITH_BROWSING */
