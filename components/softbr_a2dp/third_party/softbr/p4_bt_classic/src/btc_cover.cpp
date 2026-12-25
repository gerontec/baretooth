/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AVRCP cover art of an A2DP source and sink (see btc_cover.h).
 */
#include "btc_l2cap_avdtp.h"

#include <stdio.h>
#include <string.h>

#if SOFTBR_WITH_COVER_ART

namespace {

enum : uint8_t {
    /* OBEX requests, all but the first with the bit that says "this is all of it" */
    OP_GET        = 0x03u,
    OP_CONNECT    = 0x80u,
    OP_DISCONNECT = 0x81u,
    OP_GET_FINAL  = 0x83u,
    OP_ABORT      = 0xFFu,

    CONTINUE          = 0x90u,
    SUCCESS           = 0xA0u,
    ERR_REQUEST       = 0xC0u,
    ERR_NOT_FOUND     = 0xC4u,
    ERR_NOT_ACCEPTED  = 0xC6u,
    ERR_NOT_THERE     = 0xD1u, /* not implemented */
    ERR_NO_SESSION    = 0xD3u, /* service unavailable */

    /* Headers: the two highest bits say how long the value is */
    HDR_BODY       = 0x48u,
    HDR_BODY_END   = 0x49u,
    HDR_WHO        = 0x4Au,
    HDR_TYPE       = 0x42u,
    HDR_TARGET     = 0x46u,
    HDR_HANDLE     = 0x30u, /* the Basic Imaging Profile's */
    HDR_LENGTH     = 0xC3u,
    HDR_CONNECTION = 0xCBu,

    VERSION = 0x15u, /* OBEX 1.5 */
};
/* What is asked for */
enum : uint8_t { NOTHING = 0u, THUMBNAIL, IMAGE, PROPERTIES };
const char *const kTypes[] = { "x-bt/img-thm", "x-bt/img-img", "x-bt/img-properties" };

/* The service of cover art, in the OBEX session's request */
const uint8_t kService[16] = { 0x71, 0x63, 0xDD, 0x54, 0x4A, 0x7E, 0x11, 0xE2, 0xB4, 0x7C, 0x00, 0x50, 0xC2, 0x49, 0x00, 0x48 };

/* The controller's steps; in all but IDLE and READY something is waited for */
enum : uint8_t { IDLE = 0u, LOOKUP, CHANNEL, CONNECT, READY, PICTURE, MORE, ABORT };

constexpr bool     kController = SOFTBR_WITH_SINK != 0;
constexpr bool     kTarget     = SOFTBR_WITH_SOURCE != 0;
constexpr uint32_t kSession   = 1u;   /* the number of ours, as a target */
constexpr uint16_t kPacketMin = 255u; /* every OBEX device takes this much */
constexpr uint8_t  kFirst     = 4u;   /* ticks: the link's own set-up comes first */
constexpr uint8_t  kAgain     = 20u;
constexpr uint8_t  kTries     = 3u;
constexpr uint8_t  kWait      = 20u;  /* ticks for an answer: a phone may have to make the thumbnail first */
constexpr uint8_t  kEmpty     = 8u;   /* answers in a row without a piece of the picture */
constexpr uint32_t kMost      = 0x40000u; /* bytes of a picture of 200 x 200: far more than one needs */
constexpr char     kUnknown[8] = "?"; /* no handle looks like it: the next one is another */

/* We ask, or a controller asks us. */
bool asks(const btc_upper_t *u)
{
    return kController && (!kTarget || u->role == BTC_UPPER_SINK) && u->ops.on_cover != nullptr;
}

uint16_t rd16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
uint32_t rd32(const uint8_t *p) { return ((uint32_t)rd16(p) << 16) | rd16(&p[2]); }
void     wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* The headers of a packet, one after the other */
struct Headers {
    const uint8_t *p;
    uint16_t       left;
    bool           bad; /* one is longer than the packet */

    bool next(uint8_t *id, const uint8_t **value, uint16_t *n)
    {
        if (left == 0u || bad) {
            return false;
        }
        const uint8_t  kind = (uint8_t)(p[0] >> 6);
        const uint16_t head = kind < 2u ? 3u : 1u;
        const uint16_t all  = kind == 2u ? 2u : kind == 3u ? 5u : left >= 3u ? rd16(&p[1]) : (uint16_t)0u;
        if (all < head || all > left) {
            bad = true;
            return false;
        }
        *id    = p[0];
        *value = &p[head];
        *n     = (uint16_t)(all - head);
        p += all;
        left = (uint16_t)(left - all);
        return true;
    }
};

/* A packet that is written where it is sent from; the longest one here has 60 bytes but for a body. */
struct Packet {
    uint8_t *p;
    uint16_t at;

    void bytes(uint8_t id, const void *v, uint16_t n)
    {
        p[at] = id;
        wr16(&p[at + 1u], (uint16_t)(n + 3u));
        memcpy(&p[at + 3u], v, n);
        at = (uint16_t)(at + 3u + n);
    }
    void n32(uint8_t id, uint32_t v)
    {
        p[at] = id;
        wr16(&p[at + 1u], (uint16_t)(v >> 16));
        wr16(&p[at + 3u], (uint16_t)v);
        at = (uint16_t)(at + 5u);
    }
    /* What CONNECT and its answer have before the headers */
    void connect()
    {
        p[at]      = VERSION;
        p[at + 1u] = 0u;
        wr16(&p[at + 2u], BTC_ERTM_SDU);
        at = (uint16_t)(at + 4u);
    }
};

bool finish(btc_cover_link_t *c, const Packet &o, uint8_t code)
{
    o.p[0] = code;
    wr16(&o.p[1], o.at);
    return btc_ertm_send(&c->e, o.p, o.at);
}

/* ==== Target ==== */

/* An image handle as a header has it: seven digits in UTF-16, with an end or without; 0: none of ours. */
uint32_t serial_of(const uint8_t *v, uint16_t n)
{
    uint32_t s = 0u;
    if (n != 14u && (n < 16u || rd16(&v[14]) != 0u)) {
        return 0u;
    }
    for (uint8_t i = 0u; i < 7u; i++) {
        const uint16_t ch = rd16(&v[2u * i]);
        if (ch < '0' || ch > '9') {
            return 0u;
        }
        s = s * 10u + (uint32_t)(ch - '0');
    }
    return s;
}

/* No request is under way. */
void tg_clear(btc_cover_link_t *c)
{
    c->kind   = NOTHING;
    c->serial = c->at = c->all = 0u;
}

/* A piece of the picture with this handle from byte `at` on: how much. info->len 0: there is none. */
uint32_t tg_read(const btc_upper_t *u, uint32_t handle, uint32_t at, uint8_t *to, uint32_t room, btc_picture_t *info)
{
    *info = btc_picture_t{};
    if (handle > BTC_COVER_SERIALS) {
#if SOFTBR_WITH_BROWSING
        const btc_library_t *l = u->ops.library;
        const uint32_t  number = handle - BTC_COVER_SERIALS - 1u;
        if (number != 0u && l && l->picture) {
            return l->picture(l->ctx, number, at, to, room, info);
        }
#endif
        return 0u;
    }
    const btc_cover_t *pic = u->ops.cover;
    if (!pic || !pic->jpeg || pic->serial != handle) {
        return 0u;
    }
    *info = btc_picture_t{ pic->len, pic->width, pic->height };
    const uint32_t left = at < pic->len ? pic->len - at : 0u, n = left < room ? left : room;
    if (n != 0u) {
        memcpy(to, &pic->jpeg[at], n);
    }
    return n;
}

/* A request for the picture, or for more of it. */
uint8_t tg_get(btc_upper_t *u, const uint8_t *p, uint16_t len, Packet *o)
{
    btc_cover_link_t *c = &u->cv;
    Headers           h = { &p[3], (uint16_t)(len - 3u), false };
    uint8_t           id;
    const uint8_t    *v;
    uint16_t          n;
    while (h.next(&id, &v, &n)) {
        if (id == HDR_CONNECTION && rd32(v) != kSession) {
            return ERR_NO_SESSION;
        }
        if (id != HDR_TYPE && id != HDR_HANDLE) {
            continue; /* the size wanted, of which there is one; single response mode, which needs our yes */
        }
        if (c->at != 0u) {
            tg_clear(c); /* a new request: nothing of the old one counts, least of all how far it had come */
        }
        if (id == HDR_HANDLE) { /* before or after the type */
            c->serial = serial_of(v, n);
            continue;
        }
        c->kind = NOTHING;
        for (uint8_t i = 0u; i < sizeof(kTypes) / sizeof(kTypes[0]); i++) {
            const size_t k = strlen(kTypes[i]);
            if (n >= k && memcmp(v, kTypes[i], k) == 0 && (n == k || v[k] == 0u)) {
                c->kind = (uint8_t)(THUMBNAIL + i);
            }
        }
    }
    if (h.bad) {
        tg_clear(c);
        return ERR_REQUEST;
    }
    if (p[0] == OP_GET) {
        return CONTINUE; /* the rest of the request follows */
    }
    if (c->kind == NOTHING) {
        tg_clear(c);
        return ERR_REQUEST;
    }
    /* [length, before the first piece of a picture][body]: its bytes go to their place at once */
    const uint16_t head = c->kind != PROPERTIES && c->at == 0u ? 5u : 0u;
    uint8_t *const to   = &o->p[o->at + head + 3u];
    uint16_t       room = c->mtu < c->packet ? c->mtu : c->packet;
    room = (uint16_t)((room < BTC_ERTM_SDU ? room : BTC_ERTM_SDU) - o->at - head - 3u);
    btc_picture_t info;
    const bool    about = c->kind == PROPERTIES; /* a text about it, which `at` counts then */
    uint32_t      n_put = tg_read(u, c->serial, about ? 0u : c->at, to, about ? 0u : room, &info);
    uint32_t      all   = info.len;
    if (c->kind == PROPERTIES && all != 0u) {
        char text[160];
        all   = (uint32_t)snprintf(text, sizeof(text), "<image-properties version=\"1.0\" handle=\"%07lu\"><native encoding=\"JPEG\" "
                                   "pixel=\"%u*%u\" size=\"%lu\"/></image-properties>", (unsigned long)c->serial,
                                   (unsigned)info.width, (unsigned)info.height, (unsigned long)info.len);
        const uint32_t left = c->at < all ? all - c->at : 0u; /* none when it has become shorter in between */
        n_put = left < room ? left : room;
        if (n_put != 0u) {
            memcpy(to, &text[c->at], n_put);
        }
    }
    if (n_put == 0u || n_put > room || (c->at != 0u && all != c->all) || n_put > all - c->at) {
        tg_clear(c); /* also when it is replaced in the middle */
        return ERR_NOT_FOUND;
    }
    if (head != 0u) {
        o->n32(HDR_LENGTH, all);
    }
    c->at += n_put;
    c->all = all;
    const bool last = c->at == all;
    o->p[o->at] = last ? HDR_BODY_END : HDR_BODY;
    wr16(&o->p[o->at + 1u], (uint16_t)(n_put + 3u));
    o->at = (uint16_t)(o->at + 3u + n_put);
    if (last) {
        tg_clear(c);
    }
    return last ? SUCCESS : CONTINUE;
}

void tg_request(btc_upper_t *u, const uint8_t *p, uint16_t len)
{
    btc_cover_link_t *c = &u->cv;
    if (!btc_ertm_idle(&c->e)) {
        return; /* a second request before the answer to the first has arrived: nobody does that */
    }
    Packet  o    = { c->e.tx, 3u };
    uint8_t code = ERR_REQUEST;
    switch (p[0]) {
    case OP_CONNECT: {
        Headers        h = { &p[7], (uint16_t)(len >= 7u ? len - 7u : 0u), len < 7u };
        uint8_t        id;
        const uint8_t *v;
        uint16_t       n;
        bool           ours = false;
        while (h.next(&id, &v, &n)) {
            ours = ours || (id == HDR_TARGET && n == sizeof(kService) && memcmp(v, kService, n) == 0);
        }
        o.connect();
        if (!h.bad) {
            code = ERR_NOT_ACCEPTED;
            if (ours) {
                c->packet    = rd16(&p[5]) < kPacketMin ? kPacketMin : rd16(&p[5]);
                c->connected = true;
                code         = SUCCESS;
                tg_clear(c);
                o.n32(HDR_CONNECTION, kSession);
                o.bytes(HDR_WHO, kService, sizeof(kService));
            }
        }
        break;
    }
    case OP_DISCONNECT:
        c->connected = false;
        code         = SUCCESS;
        break;
    case OP_ABORT:
        tg_clear(c);
        code = SUCCESS;
        break;
    case OP_GET:
    case OP_GET_FINAL:
        code = c->connected ? tg_get(u, p, len, &o) : (uint8_t)ERR_NO_SESSION;
        break;
    default:
        code = ERR_NOT_THERE;
        break;
    }
    finish(c, o, code);
}

/* ==== Controller ==== */

void tell(btc_upper_t *u, btc_cover_event_id_t id, uint8_t status, uint32_t total = 0u, const uint8_t *data = nullptr,
          uint16_t len = 0u)
{
    if (u->ops.on_cover) {
        const btc_cover_event_t ev = { id, status, total, data, len, u->cv.of_item ? u->cv.item : 0u };
        u->ops.on_cover(u->ops.ctx, &ev);
    }
}

/* The last word about the picture that comes. During the call the next item may be asked for. */
void over(btc_upper_t *u, btc_cover_event_id_t id, uint8_t status)
{
    btc_cover_link_t *c = &u->cv;
    const btc_cover_event_t ev = { id, status, 0u, nullptr, 0u, c->of_item ? c->item : 0u };
    c->item    = c->of_item ? 0u : c->item;
    c->of_item = c->begun = false;
    if (u->ops.on_cover) {
        u->ops.on_cover(u->ops.ctx, &ev);
    }
}

/* The picture that comes is over, one way or the other. */
void end(btc_upper_t *u, uint8_t status)
{
    if (u->cv.begun) {
        over(u, BTC_COVER_EVT_END, status);
    }
}

/* No more pictures: also the item that waits for its turn has its answer. */
void end_all(btc_upper_t *u)
{
    end(u, BTC_COVER_ERR_NO_CHANNEL);
    if (u->cv.item != 0u) {
        u->cv.of_item = true;
        over(u, BTC_COVER_EVT_NONE, BTC_COVER_ERR_NO_CHANNEL);
    }
}

/* The question or the request of the present step. What cannot go out now does so at a tick. */
void ask(btc_upper_t *u, uint8_t step)
{
    btc_cover_link_t *c = &u->cv;
    bool ok = false;
    c->step  = step;
    c->ticks = 0u;
    if (step == LOOKUP) {
        ok = btc_upper_cover_lookup(u);
    } else if (step == CHANNEL) {
        ok = btc_upper_cover_open(u, c->psm);
    } else if (btc_ertm_idle(&c->e)) {
        Packet o = { c->e.tx, 3u };
        if (step == CONNECT) {
            o.connect();
            o.bytes(HDR_TARGET, kService, sizeof(kService));
        } else {
            o.n32(HDR_CONNECTION, c->id); /* always the first */
        }
        if (step == PICTURE) {
            uint8_t handle[16] = {}; /* UTF-16, with an end */
            char    text[8];
            memcpy(text, c->handle, sizeof(text));
            if (c->of_item) {
                snprintf(text, sizeof(text), "%07lu", (unsigned long)((c->item - 1u) % 10000000u));
            }
            for (uint8_t i = 0u; i < 7u; i++) {
                handle[2u * i + 1u] = (uint8_t)text[i];
            }
            o.bytes(HDR_TYPE, kTypes[0], (uint16_t)(strlen(kTypes[0]) + 1u));
            o.bytes(HDR_HANDLE, handle, sizeof(handle));
        }
        ok = finish(c, o, step == CONNECT ? OP_CONNECT : step == ABORT ? OP_ABORT : OP_GET_FINAL);
    }
    c->unsent = !ok;
}

/* The picture of the track that plays now, if it has not been asked for; then the item's. */
void next(btc_upper_t *u)
{
    btc_cover_link_t *c = &u->cv;
    c->stale = false;
    c->empty = 0u;
    c->total = c->got = 0u;
    c->step  = READY;
    if (c->due) {
        c->due = false;
        if (c->handle[0] != '\0') {
            ask(u, PICTURE);
            return;
        }
        tell(u, BTC_COVER_EVT_NONE, BTC_COVER_OK);
    }
    if (c->step == READY && c->item != 0u) {
        c->of_item = true;
        ask(u, PICTURE);
    }
}

/* Asked for no more, for `status`: the track counts as one without a picture if nothing of it came. */
void give_up(btc_upper_t *u, uint8_t status, bool more)
{
    if (more) {
        if (!u->cv.of_item) {
            memcpy(u->cv.handle, kUnknown, sizeof(u->cv.handle)); /* once more when it is told again */
        }
        ask(u, ABORT); /* the next one after its answer */
    } else {
        u->cv.step = READY;
    }
    over(u, u->cv.begun ? BTC_COVER_EVT_END : BTC_COVER_EVT_NONE, status);
    if (u->cv.step == READY) {
        next(u);
    }
}

void ct_piece(btc_upper_t *u, const uint8_t *p, uint16_t len)
{
    btc_cover_link_t *c    = &u->cv;
    const bool        more = p[0] == CONTINUE;
    const Headers     all  = { &p[3], (uint16_t)(len - 3u), false };
    Headers           h    = all;
    bool              any  = false;
    uint8_t           id;
    const uint8_t    *v;
    uint16_t          n;
    if (c->stale) {
        if (more) {
            ask(u, ABORT);
        } else {
            next(u);
        }
        return;
    }
    if (!more && p[0] != SUCCESS) {
        give_up(u, p[0] >= ERR_REQUEST ? p[0] : (uint8_t)BTC_COVER_ERR_BAD, false); /* below it are the codes of our own */
        return;
    }
    while (!c->begun && h.next(&id, &v, &n)) { /* the length: also behind the first piece, or in an answer before it */
        c->total = id == HDR_LENGTH ? rd32(v) : c->total;
    }
    bool bad = c->total > kMost;
    h = all;
    while (!bad && h.next(&id, &v, &n)) {
        if ((id == HDR_BODY || id == HDR_BODY_END) && n > 0u) {
            any = true;
            c->got += n;
            bad = c->got > (c->total != 0u ? c->total : kMost);
            if (bad) {
                break; /* what is told is never more than the length told */
            }
            if (!c->begun) {
                c->begun = true;
                tell(u, BTC_COVER_EVT_BEGIN, BTC_COVER_OK, c->total);
            }
            tell(u, BTC_COVER_EVT_DATA, BTC_COVER_OK, 0u, v, n);
        }
    }
    c->empty = any ? (uint8_t)0u : (uint8_t)(c->empty + 1u);
    if (bad || h.bad || c->empty > kEmpty || (!more && (!c->begun || (c->total != 0u && c->got != c->total)))) {
        give_up(u, BTC_COVER_ERR_BAD, more);
    } else if (more) {
        ask(u, MORE);
    } else {
        c->tries = 0u;
        c->step  = READY;
        end(u, BTC_COVER_OK);
        if (c->step == READY) {
            next(u);
        }
    }
}

void ct_response(btc_upper_t *u, const uint8_t *p, uint16_t len)
{
    btc_cover_link_t *c = &u->cv;
    if (c->unsent) {
        return; /* to nothing we asked */
    }
    if (c->step == CONNECT) {
        Headers        h = { &p[7], (uint16_t)(len >= 7u ? len - 7u : 0u), len < 7u };
        uint8_t        id;
        const uint8_t *v;
        uint16_t       n;
        while (h.next(&id, &v, &n)) {
            if (id == HDR_CONNECTION && p[0] == SUCCESS) {
                c->id        = rd32(v);
                c->connected = true;
            }
        }
        if (!c->connected) {
            c->step = IDLE; /* refused: asking again changes nothing */
            c->drop = true;
            return;
        }
        c->step = READY;
        memcpy(c->handle, kUnknown, sizeof(c->handle));
        (void)btc_upper_avrcp_get_track(u); /* only now it tells the pictures' handles */
    } else if (c->step == PICTURE || c->step == MORE) {
        ct_piece(u, p, len);
    } else if (c->step == ABORT) {
        next(u);
    }
}

void on_sdu(void *ctx, const uint8_t *p, uint16_t len)
{
    btc_upper_t *u = static_cast<btc_upper_t *>(ctx);
    if (len < 3u || rd16(&p[1]) < 3u || rd16(&p[1]) > len) {
        u->cv.drop = true; /* not OBEX */
    } else if (asks(u)) {
        ct_response(u, p, rd16(&p[1]));
    } else if (kTarget) {
        tg_request(u, p, rd16(&p[1]));
    }
}

/* Another handle, or none. */
void ct_handle(btc_upper_t *u, const uint8_t *text, uint16_t len)
{
    btc_cover_link_t *c = &u->cv;
    char h[sizeof(c->handle)] = {};
    if (len == 7u) {
        memcpy(h, text, len);
    }
    if (memcmp(h, c->handle, sizeof(h)) == 0) {
        return;
    }
    memcpy(c->handle, h, sizeof(h));
    c->due = true;
    if ((c->step == PICTURE || c->step == MORE) && !c->of_item) {
        end(u, BTC_COVER_ERR_REPLACED);
        if (!c->unsent) {
            c->stale = true; /* its answer comes first */
        } else if (c->step == MORE) {
            ask(u, ABORT);
        } else {
            next(u);
        }
    } else if (c->step == READY) {
        next(u);
    }
}

} /* namespace */

void btc_cover_start(btc_upper_t *u)
{
    if (asks(u)) {
        btc_cover_stop(u);
        u->cv.wait = kFirst;
    }
}

void btc_cover_stop(btc_upper_t *u)
{
    btc_cover_link_t *c = &u->cv;
    c->step = IDLE;
    c->wait = c->tries = 0u;
    c->due  = false;
    if (kController) {
        end_all(u);
    }
}

uint8_t *btc_cover_scratch(btc_upper_t *u, uint16_t *room)
{
    *room = u->cv.e.open ? (uint16_t)0u : (uint16_t)sizeof(u->cv.e.rx);
    return u->cv.e.rx;
}

void btc_cover_found(btc_upper_t *u, uint16_t psm)
{
    if (u->cv.step == LOOKUP) {
        u->cv.psm  = psm;
        u->cv.step = psm != 0u ? CHANNEL : IDLE;
        u->cv.ticks  = 0u;
        u->cv.unsent = true; /* when the question's channel has gone, or at a tick */
    }
}

void btc_cover_opened(btc_upper_t *u, uint16_t local_cid, uint16_t remote_cid, uint16_t mtu)
{
    btc_cover_link_t     *c   = &u->cv;
    const btc_ertm_cfg_t  cfg = { local_cid, remote_cid, c->n.peer_mps, c->n.peer_window, c->n.peer_tries };
    const btc_ertm_ops_t  ops = { u, btc_upper_ertm_send, on_sdu, btc_upper_ertm_may_send, btc_upper_ertm_sent };
    btc_ertm_open(&c->e, &cfg, &ops);
    c->mtu       = mtu;
    c->packet    = kPacketMin;
    c->connected = c->drop = false;
    tg_clear(c);
    if (kController && c->step == CHANNEL) {
        ask(u, CONNECT);
    }
}

void btc_cover_closed(btc_upper_t *u)
{
    btc_cover_link_t *c = &u->cv;
    btc_ertm_close(&c->e);
    c->n         = btc_ertm_neg_t{};
    c->connected = c->stale = false;
    tg_clear(c);
    if (kController && c->step != IDLE) {
        c->step = IDLE;
        c->wait = ++c->tries > kTries ? (uint8_t)0u : kAgain;
        c->due  = false;
        end_all(u);
    }
}

void btc_cover_gone(btc_upper_t *u, bool channel)
{
    if (channel || u->cv.step == LOOKUP) {
        btc_cover_closed(u);
    } else if (kController && u->cv.step == CHANNEL && u->cv.unsent) {
        ask(u, CHANNEL); /* later the question's end says nothing: a tick may have opened the channel before */
    }
}

bool btc_cover_on_pdu(btc_upper_t *u, const uint8_t *p, uint16_t len)
{
    return btc_ertm_on_pdu(&u->cv.e, p, len) && !u->cv.drop;
}

bool btc_cover_tick(btc_upper_t *u)
{
    btc_cover_link_t *c = &u->cv;
    if (!btc_ertm_tick(&c->e)) {
        return false;
    }
    if (!kController) {
        return true;
    }
    if (c->wait != 0u) {
        if (--c->wait == 0u) {
            ask(u, LOOKUP);
        }
    } else if (c->step != IDLE && c->step != READY) {
        if (++c->ticks > kWait) {
            return false;
        }
        if (c->unsent) {
            const uint8_t t = c->ticks;
            ask(u, c->step);
            c->ticks = t;
        }
    }
    return true;
}

bool btc_cover_due(const btc_upper_t *u)
{
    return btc_ertm_due(&u->cv.e);
}

void btc_cover_resume(btc_upper_t *u)
{
    btc_ertm_resume(&u->cv.e);
}

void btc_cover_handle(const btc_upper_t *u, char (&text)[8])
{
    const btc_cover_t *pic = u->ops.cover;
    text[0] = '\0';
    if (u->cv.connected && pic && pic->jpeg) {
        snprintf(text, sizeof(text), "%07lu", (unsigned long)(pic->serial % (BTC_COVER_SERIALS + 1u)));
    }
}

void btc_cover_item_handle(const btc_upper_t *u, uint32_t number, char (&text)[8])
{
    text[0] = '\0';
#if SOFTBR_WITH_BROWSING
    if (u->cv.connected && number >= 1u && number <= BTC_COVER_ITEMS && u->ops.library && u->ops.library->picture) {
        snprintf(text, sizeof(text), "%07lu", (unsigned long)((BTC_COVER_SERIALS + 1u + number) % 10000000u));
    }
#else
    (void)u;
    (void)number;
#endif
}

bool btc_cover_item(btc_upper_t *u, uint32_t picture)
{
    btc_cover_link_t *c = &u->cv;
    if (!btc_cover_wanted(u) || c->step < READY || c->item != 0u || picture == 0u || picture > BTC_COVER_HANDLES) {
        return false;
    }
    c->item = picture;
    if (c->step == READY) {
        next(u);
    }
    return true;
}

bool btc_cover_wanted(const btc_upper_t *u)
{
    return asks(u) && u->cv.connected;
}

void btc_cover_track_begin(btc_upper_t *u)
{
    u->cv.told = false;
}

void btc_cover_track(btc_upper_t *u, const uint8_t *text, uint16_t len)
{
    if (btc_cover_wanted(u)) {
        u->cv.told = true;
        ct_handle(u, text, len);
    }
}

void btc_cover_track_end(btc_upper_t *u)
{
    if (!u->cv.told) {
        btc_cover_track(u, nullptr, 0u);
    }
}

#endif /* SOFTBR_WITH_COVER_ART */
