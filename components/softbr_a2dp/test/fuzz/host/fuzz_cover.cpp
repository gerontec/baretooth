/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for AVRCP cover art (btc_cover.cpp) and the search for its channel in the service record
 * (btc_l2cap_avdtp.cpp): a source with a picture, and a sink that finds a source's channel and asks for pictures.
 * fuzz_cover_items is the same with SOFTBR_WITH_BROWSING: the items of the source's library have pictures too, and the
 * sink asks for those of items between the tracks'.
 *
 * Caller contract (from btc_l2cap_avdtp.cpp and btc_host.cpp):
 *  - Everything of the peer comes through btc_upper_on_l2cap_pdu(), whole PDUs of at most 672 bytes, each in a buffer
 *    of exactly its size so that ASan catches any read behind it. The picture has such a buffer too, and it is freed
 *    when the next one is set.
 *  - The input gives payloads; frames, OBEX lengths and the answers to the sink's signalling are made right
 *    (ertm_fuzz.h, serve), or right but for bits that the input turns over.
 *  - Checked besides the sanitizers: an OBEX packet of ours says its length and fits the peer's MTU; what a source sends
 *    of a picture is all of the one it has at that time, from the start; at the sink a picture begins, comes and ends in
 *    this order, never with more than the length told and never whole with less; the end of the link ends it. An item
 *    asked for has one last word, and never a second one waits.
 */
#include "ertm_fuzz.h"
#include "btc_avrcp.h"
#include "btc_cover.h"

namespace {

constexpr uint16_t kSdp = 0x0078u, kPsm = 0x1021u; /* the peer's: the channel for the record, its pictures' PSM */

/* What the host asked of the peer's side: answered when the call is over, as over the air */
struct Ask {
    uint8_t  code, ident;
    uint16_t a, b;
};

struct Ctx : Peer {
    bool        source;
    btc_cover_t cover;
    uint8_t    *jpeg;
    Ask         asks[8];
    uint8_t     n_asks;
    uint16_t    sdp;      /* the host's channel for the record */
    uint8_t     tx_id[2]; /* of its question */
    bool        asked;
    uint8_t     label;    /* of its question for the track */
    bool        open;     /* a picture has begun */
    uint32_t    total, got; /* at the sink: its length as told, and what has come */
    uint32_t    given;    /* by the source since the picture's length */
    uint8_t     shown;    /* tx_base of the last answer looked at, */
    bool        any;      /* if there was one on this channel */
    uint32_t    lens[4];  /* the pictures of the library's items 1 to 3 */
    uint32_t    read;     /* the one read last */
    uint32_t    item, then; /* a sink's: the item it has asked for, and the one it asks for when that is over */
#if SOFTBR_WITH_BROWSING
    btc_library_t lib;
#endif
    volatile uint8_t sink;
};

uint16_t le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* Every byte of a picture; none is text, which the properties are. */
uint8_t shade(uint32_t serial) { return (uint8_t)(0x80u | (serial & 0x3Fu)); }
uint8_t item_shade(uint32_t number) { return (uint8_t)(0xC0u | number); }

/* An answer of the source, from the buffer it is sent from: at its first frame, or before the picture is replaced. */
void answer(Ctx *c)
{
    const btc_ertm_t &e = c->u.cv.e;
    if (!c->source || !e.open || e.tx_frames == 0u || (c->any && c->shown == e.tx_base)) {
        return; /* or another frame of it, or one sent again */
    }
    c->any   = true;
    c->shown = e.tx_base;
    ensure(e.tx_len >= 3u && ((uint16_t)e.tx[1] << 8 | e.tx[2]) == e.tx_len);
    if (e.tx[0] != 0x90u && e.tx[0] != 0xA0u) {
        return;
    }
    for (uint16_t at = 3u; at < e.tx_len;) {
        const uint8_t id = e.tx[at];
        if (e.tx[0] == 0xA0u && at == 3u && id == 0x15u) {
            return; /* a session */
        }
        if (id == 0xC3u) {
            c->given = 0u;
            at       = (uint16_t)(at + 5u);
            continue;
        }
        ensure(id == 0x48u || id == 0x49u);
        const uint16_t n = (uint16_t)(((uint16_t)e.tx[at + 1u] << 8 | e.tx[at + 2u]) - 3u);
        ensure(at + 3u + n <= e.tx_len);
        if (n > 0u && e.tx[at + 3u] >= 0x80u) {
            const bool     item = e.tx[at + 3u] >= 0xC0u;
            const uint32_t all  = item ? c->lens[c->read] : c->cover.len;
            for (uint16_t i = 0u; i < n; i++) {
                ensure(e.tx[at + 3u + i] == (item ? item_shade(c->read) : shade(c->cover.serial)));
            }
            c->given += n;
            ensure(id == 0x49u ? c->given == all : c->given < all);
        }
        at = (uint16_t)(at + 3u + n);
    }
}

bool cb_send(void *ctx, const uint8_t *b, uint16_t len)
{
    Ctx *c = static_cast<Ctx *>(static_cast<Peer *>(ctx));
    if (c->fail) {
        return false;
    }
    host_sent(c, b, len);
    const uint16_t cid = le(&b[2]);
    if (cid == 1u && len >= 12u && b[4] == 0x03u && !c->u.cv.e.open) {
        c->any = false; /* a new channel counts from 0; for one more beside it, or a refused one, this one goes on */
    }
    if (cid == 1u && len >= 12u && (b[4] == 0x02u || b[4] == 0x04u || b[4] == 0x06u) && c->n_asks < 8u) {
        c->asks[c->n_asks++] = { b[4], b[5], le(&b[8]), le(&b[10]) };
    } else if (cid == kSdp && len >= 7u) {
        c->asked    = true;
        c->tx_id[0] = b[5];
        c->tx_id[1] = b[6];
    } else if (cid == kControl && len >= 14u && !(b[4] & 2u) && b[13] == 0x20u) {
        c->label = (uint8_t)(b[4] >> 4);
    } else if (cid == kData && len >= 8u && !(b[4] & 1u)) {
        if ((b[5] >> 6) == 0u) {
            ensure(len >= 11u && ((uint16_t)b[7] << 8 | b[8]) == len - 8u); /* an OBEX packet in one frame */
        }
        answer(c);
    }
    return true;
}

void want_item(Ctx *c, uint32_t picture)
{
#if SOFTBR_WITH_BROWSING
    const uint32_t before = c->item;
    c->item = before != 0u ? before : picture; /* the answer may come at once */
    if (!btc_cover_item(&c->u, picture)) {
        ensure(c->item == before || before == 0u);
        c->item = before;
    } else {
        ensure(before == 0u && picture >= 1u && picture <= 10000000u);
    }
#else
    (void)c;
    (void)picture;
#endif
}

void cb_cover(void *ctx, const btc_cover_event_t *e)
{
    Ctx *c = static_cast<Ctx *>(static_cast<Peer *>(ctx));
    ensure(e->item == 0u || e->item == c->item);
    switch (e->id) {
    case BTC_COVER_EVT_BEGIN:
        ensure(!c->open);
        c->open  = true;
        c->total = e->total;
        c->got   = 0u;
        break;
    case BTC_COVER_EVT_DATA:
        ensure(c->open && e->len > 0u);
        c->got += e->len;
        ensure(c->total == 0u || c->got <= c->total);
        c->sink ^= (uint8_t)(e->data[0] ^ e->data[e->len - 1u]);
        break;
    case BTC_COVER_EVT_END:
        ensure(c->open && (e->status != BTC_COVER_OK || c->total == 0u || c->got == c->total));
        c->open = false;
        break;
    case BTC_COVER_EVT_NONE:
        ensure(!c->open && (e->item == 0u || e->status != BTC_COVER_OK));
        break;
    default:
        ensure(false);
    }
    if (e->item != 0u && (e->id == BTC_COVER_EVT_END || e->id == BTC_COVER_EVT_NONE)) {
        c->item = 0u;
        const uint32_t then = c->then;
        c->then = 0u;
        if (then != 0u) {
            want_item(c, then);
        }
    }
}

#if SOFTBR_WITH_BROWSING
/* The picture of an item of the library, from a buffer of its size as the application's would be */
uint32_t cb_picture(void *ctx, uint32_t number, uint32_t at, uint8_t *to, uint32_t room, btc_picture_t *info)
{
    Ctx *c = static_cast<Ctx *>(ctx);
    ensure(number >= 1u && number <= BTC_COVER_ITEMS);
    if (number > 3u || c->lens[number] == 0u) {
        return 0u;
    }
    c->read = number;
    *info   = { c->lens[number], 200u, 200u };
    const uint32_t left = at < info->len ? info->len - at : 0u, n = left < room ? left : room;
    std::memset(to, item_shade(number), n);
    return n;
}
#endif

/* The peer answers the sink's signalling. */
void serve(Ctx *c, const Options &o)
{
    for (uint8_t i = 0u; i < c->n_asks; i++) {
        const Ask a = c->asks[i];
        if (a.code == 0x02u) { /* a: the PSM, b: the host's channel */
            const uint16_t theirs = a.a == 1u ? kSdp : kData;
            (a.a == 1u ? c->sdp : c->data) = a.b;
            if (a.a != 1u) {
                c->tx = c->rx = 0u;
            }
            const uint8_t rsp[12] = { 0x03u, a.ident, 8u, 0u, (uint8_t)theirs, (uint8_t)(theirs >> 8), (uint8_t)a.b, (uint8_t)(a.b >> 8) };
            pdu(c, 1u, rsp, sizeof(rsp));
        } else if (a.code == 0x04u) { /* a: the peer's channel */
            const uint16_t ours = a.a == kSdp ? c->sdp : c->data;
            const uint8_t rsp[10] = { 0x05u, a.ident, 6u, 0u, (uint8_t)ours, (uint8_t)(ours >> 8) };
            pdu(c, 1u, rsp, sizeof(rsp));
            configure(c, ours, o.b, a.a == kSdp ? (uint8_t)4u : (uint8_t)sizeof(o.b));
        } else {
            const uint8_t rsp[8] = { 0x07u, a.ident, 4u, 0u, (uint8_t)a.a, (uint8_t)(a.a >> 8), (uint8_t)a.b, (uint8_t)(a.b >> 8) };
            pdu(c, 1u, rsp, sizeof(rsp));
        }
    }
    c->n_asks = 0u;
}

/* The answer about the record: this part of it, the state after it. */
void record(Ctx *c, const uint8_t *p, uint16_t n, uint8_t state)
{
    uint8_t b[5u + 2u + 300u + 17u] = { 0x07u, c->tx_id[0], c->tx_id[1], 0u, 0u, (uint8_t)(n >> 8), (uint8_t)n };
    std::memcpy(&b[7], p, n);
    b[7u + n] = state;
    const uint16_t rest = (uint16_t)(3u + n + state);
    b[3] = (uint8_t)(rest >> 8);
    b[4] = (uint8_t)rest;
    c->asked = false;
    pdu(c, c->sdp, b, (uint16_t)(5u + rest));
}

const uint8_t kRecord[] = { 0x35, 0x16, 0x35, 0x14, 0x09, 0x00, 0x0D, 0x35, 0x0F, 0x35, 0x0D, 0x35, 0x06, 0x19, 0x01, 0x00, 0x09,
                            (uint8_t)(kPsm >> 8), (uint8_t)kPsm, 0x35, 0x03, 0x19, 0x00, 0x08 };

/* Another track: the answer to the question about it, with this handle of a picture. */
void track(Ctx *c, uint8_t which)
{
    uint8_t p[13u + 9u + 16u] = { (uint8_t)((c->label << 4) | 2u), 0x11u, 0x0Eu, 0x0Cu, 0x48u, 0x00u, 0x00u, 0x19u, 0x58u, 0x20u, 0u, 0u,
                                  16u, 1u, 0u, 0u, 0u, 8u, 0u, 0x6Au, 0u, 7u, '0', '0', '0', '0', '0', '0', (uint8_t)('0' + which % 10u) };
    if (which % 10u == 0u) { /* none */
        p[12] = 9u;
        p[21] = 0u;
    }
    pdu(c, c->control, p, (uint16_t)(13u + p[12]));
}

void picture(Ctx *c, uint16_t len)
{
    answer(c);
    std::free(c->jpeg);
    c->jpeg         = len ? static_cast<uint8_t *>(std::malloc(len)) : nullptr;
    c->cover.jpeg   = c->jpeg;
    c->cover.len    = c->jpeg ? len : 0u;
    c->cover.width  = c->cover.height = 200u;
    c->cover.serial = c->cover.serial + 1u;
    if (c->jpeg) {
        std::memset(c->jpeg, shade(c->cover.serial), len);
    }
}

/* What a controller asks: bits of `how`: 0 and 1: a session, a request, the first part of one, the end of a session or of
 * a picture; 2: the handle comes before the type; 3 and 4: which of the two is there; 5 to 7: what for, and whose.
 * item: not the track's, but that of item 0 to 7 of the library. */
uint16_t request(Ctx *c, uint8_t how, bool item, uint8_t *p)
{
    static const char *const types[4] = { "x-bt/img-thm", "x-bt/img-img", "x-bt/img-properties", "x-bt/img" };
    uint16_t n = 3u;
    if ((how & 3u) == 0u) {
        const uint8_t hello[] = { 0x15u, 0x00u, (uint8_t)(how >> 5), 0xFFu, 0x46u, 0x00u, 0x13u, 0x71u, 0x63u, 0xDDu, 0x54u, 0x4Au, 0x7Eu,
                                  0x11u, 0xE2u, 0xB4u, 0x7Cu, 0x00u, 0x50u, 0xC2u, 0x49u, 0x00u, 0x48u };
        p[0] = 0x80u;
        std::memcpy(&p[n], hello, sizeof(hello));
        n = (uint16_t)(n + sizeof(hello));
    } else if ((how & 3u) == 3u && !(how & 0x18u)) {
        p[0] = (how & 0x20u) ? 0x81u : 0xFFu;
    } else {
        p[0] = (how & 3u) == 3u ? 0x03u : 0x83u;
        for (uint8_t i = 0u; i < 2u; i++) {
            if ((i == 0u) == ((how & 4u) != 0u)) {
                if (how & 8u) {
                    p[n]      = 0x30u;
                    p[n + 1u] = 0u;
                    p[n + 2u] = 19u;
                    std::memset(&p[n + 3u], 0, 16u);
                    uint32_t v = c->cover.serial - ((how & 0x80u) ? 1u : 0u);
                    v = item ? BTC_COVER_SERIALS + 1u + (how >> 5) : v;
                    for (uint8_t k = 7u; k-- > 0u; v /= 10u) {
                        p[n + 3u + 2u * k + 1u] = (uint8_t)('0' + v % 10u);
                    }
                    n = (uint16_t)(n + 19u);
                }
            } else if (how & 0x10u) {
                const char    *t = types[(how >> 5) & 3u];
                const uint16_t l = (uint16_t)(std::strlen(t) + 1u);
                p[n]      = 0x42u;
                p[n + 1u] = 0u;
                p[n + 2u] = (uint8_t)(l + 3u);
                std::memcpy(&p[n + 3u], t, l);
                n = (uint16_t)(n + 3u + l);
            }
        }
    }
    p[1] = (uint8_t)(n >> 8);
    p[2] = (uint8_t)n;
    return n;
}

} /* namespace */

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    Reader        r{ data, size };
    const uint8_t mode = r.u8();
    const bool    sink = (mode & 1u) != 0u;
    static Ctx    c;
    std::free(c.jpeg);
    std::memset(static_cast<void *>(&c), 0, sizeof(c));
    picture(&c, r.u16());
    btc_upper_ops_t ops = {};
    ops.ctx            = static_cast<Peer *>(&c);
    ops.send_l2cap_pdu = cb_send;
    ops.cover          = &c.cover;
    ops.on_cover       = cb_cover;
    ops.gap_may_send   = cb_may_send;
    c.source           = !sink;
#if SOFTBR_WITH_BROWSING
    c.lib.ctx     = &c;
    c.lib.count   = [](void *, uint64_t) { return (uint32_t)0; };
    c.lib.item    = [](void *, uint64_t, uint32_t, btc_item_t *) { return false; };
    c.lib.picture = cb_picture;
    c.lens[1]     = 5000u;
    c.lens[2]     = 1u;
    ops.library   = &c.lib;
#endif
    btc_upper_init(&c.u, &ops, 53u, true);
    btc_upper_set_role(&c.u, sink ? BTC_UPPER_SINK : BTC_UPPER_SOURCE);
    open_control(&c);
    const Options o = mode_options(&c, &r);
    if (!sink) {
        open_channel(&c, BTC_L2CAP_PSM_COVER, kData, o.b, sizeof(o.b));
    }
    c.n_asks = 0u;

    for (uint32_t step = 0u; step < 512u && r.more(); step++) {
        const uint8_t op = r.u8();
        if ((op & 7u) <= 2u) {
            data_frame(&c, &r, op, 3u, [&](uint8_t *p, uint16_t len) { /* an OBEX packet, whatever it asks or answers */
                p[1] = (uint8_t)(len >> 8);
                p[2] = (uint8_t)len;
            });
        } else if ((op & 7u) == 3u && !sink) {
            uint8_t        p[64];
            const uint16_t control = (uint16_t)(((uint16_t)c.rx << 8) | ((uint16_t)c.tx << 1));
            const uint16_t len     = request(&c, r.u8(), SOFTBR_WITH_BROWSING && (op & 8u), p);
            c.tx = (uint8_t)((c.tx + 1u) & 63u);
            frame(&c, control, p, len);
        } else if ((op & 7u) == 3u) { /* what a source answers: the session, or a piece of n bytes */
            uint8_t        p[300] = { 0xA0u, 0u, 12u, 0x15u, 0u, 2u, 0x96u, 0xCBu, 1u, 2u, 3u, 4u };
            const uint8_t  n      = r.u8();
            uint16_t       len    = 12u;
            if (op & 8u) {
                p[0] = (op & 0x10u) ? 0xA0u : 0x90u;
                p[3] = (op & 0x10u) ? 0x49u : 0x48u;
                p[4] = 0u;
                p[5] = (uint8_t)(n < 253u ? n + 3u : 255u);
                len  = (uint16_t)(3u + p[5]);
                p[1] = (uint8_t)(len >> 8);
                p[2] = (uint8_t)len;
            }
            const uint16_t control = (uint16_t)(((uint16_t)c.rx << 8) | ((uint16_t)c.tx << 1));
            c.tx = (uint8_t)((c.tx + 1u) & 63u);
            frame(&c, control, p, len);
        } else if ((op & 7u) == 4u) {
            supervisory(&c, &r, op);
        } else if ((op & 7u) == 5u) {
            if (op & 0x80u) {
                control_message(&c, &r, op);
            } else {
                track(&c, (uint8_t)(op >> 3));
            }
        } else if ((op & 7u) == 6u) {
            if (op & 8u) {
                c.fail = !c.fail;
            } else if ((op & 0x30u) == 0x30u && SOFTBR_WITH_BROWSING) {
                if (sink) { /* one of the library, and what the application does after it */
                    const uint32_t which = r.u16();
                    c.then = (op & 0x40u) ? which + 1u : 0u;
                    want_item(&c, (op & 0x80u) ? which * 153u : which);
                } else {
                    answer(&c);
                    const uint8_t n = (uint8_t)(1u + (op >> 6) % 3u);
                    c.lens[n]       = r.u16();
                }
            } else if (op & 0x10u) {
                picture(&c, r.u16());
            } else if (c.sdp != 0u) { /* the record: the right one, or what comes */
                if (op & 0x20u) {
                    uint8_t        p[256];
                    const uint16_t n = r.u8();
                    for (uint16_t i = 0u; i < n; i++) {
                        p[i] = i < sizeof(kRecord) && !(op & 0x40u) ? (uint8_t)(kRecord[i] ^ (r.u8() & r.u8() & r.u8())) : r.u8();
                    }
                    record(&c, p, n, (op & 0x80u) ? (uint8_t)(r.u8() % 17u) : (uint8_t)0u);
                } else {
                    record(&c, kRecord, sizeof(kRecord), 0u);
                }
            }
        } else if (op & 8u) {
            signalling(&c, &r, op);
        } else if (op & 0x10u) { /* music in the way, or not any more */
            c.hold = !c.hold;
        } else if (op & 0x20u) {
            btc_cover_resume(&c.u);
            ensure(c.hold || c.fail || !btc_cover_due(&c.u));
        } else {
            for (uint8_t i = 0u; i <= (op >> 6) * 2u; i++) {
                btc_upper_on_tick(&c.u);
            }
        }
        for (uint8_t i = 0u; i < 8u && c.n_asks != 0u && !(mode & 2u); i++) {
            serve(&c, o);
        }
        c.n_asks = 0u;
    }
    btc_upper_reset(&c.u);
    ensure(!c.open && c.item == 0u); /* the end of the link ends it */
    return 0;
}
