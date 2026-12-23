/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for AVRCP browsing (btc_browse.cpp) and L2CAP's enhanced retransmission mode under it
 * (btc_ertm.cpp): a source with a library and a sink that browses, over a channel opened with real signalling.
 *
 * Caller contract (from btc_l2cap_avdtp.cpp and btc_host.cpp):
 *  - Everything of the peer comes through btc_upper_on_l2cap_pdu(), whole PDUs of at most 672 bytes, each in a buffer
 *    of exactly its size so that ASan catches any read behind it.
 *  - The input gives payloads; numbers and checksum of a frame are made right here (else hardly any frame would get
 *    past the checksum), or right but for bits that the input turns over.
 *  - Checked besides the sanitizers: a message of ours fits the peer's MTU, a list never brings more items than asked
 *    for, a request ends once, the library is asked for items that it has only.
 */
#include "btc_avrcp.h"
#include "btc_browse.h"
#include "btc_l2cap_avdtp.h"

#include <stddef.h>
#include <stdint.h>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace {

constexpr uint16_t kControl = 0x0072u, kBrowse = 0x0074u; /* the peer's channels */

struct Reader {
    const uint8_t *p;
    size_t         n, pos = 0u;
    bool    more() const { return pos < n; }
    uint8_t u8() { return pos < n ? p[pos++] : (uint8_t)0u; }
    uint16_t u16() { const uint8_t lo = u8(); return (uint16_t)(lo | (u8() << 8)); }
};

struct Ctx {
    btc_upper_t u;
    btc_library_t lib;
    bool        fail;
    bool        hold;              /* browse_may_send says no */
    uint8_t     ident;             /* of the host's last configuration request */
    uint16_t    control, browse;   /* the host's channels */
    uint8_t     tx, rx;            /* the peer's numbers */
    uint16_t    mtu;
    uint32_t    asked, items;
    bool        open_request;
    uint32_t    folders[4];        /* how many items each of the library's folders has */
    char        text[300];
    volatile uint8_t sink;
};

void ensure(bool ok)
{
    if (!ok) {
        std::abort();
    }
}

void pdu(Ctx *c, uint16_t cid, const uint8_t *p, uint16_t len)
{
    uint8_t *b = static_cast<uint8_t *>(std::malloc(4u + len));
    if (!b) {
        return;
    }
    b[0] = (uint8_t)len;
    b[1] = (uint8_t)(len >> 8);
    b[2] = (uint8_t)cid;
    b[3] = (uint8_t)(cid >> 8);
    if (len > 0u) {
        std::memcpy(&b[4], p, len);
    }
    btc_upper_on_l2cap_pdu(&c->u, b, (uint16_t)(4u + len));
    std::free(b);
}

bool cb_send(void *ctx, const uint8_t *b, uint16_t len)
{
    Ctx *c = static_cast<Ctx *>(ctx);
    if (c->fail) {
        return false;
    }
    ensure(len >= 4u && (uint16_t)(b[0] | (b[1] << 8)) == len - 4u);
    const uint16_t cid = (uint16_t)(b[2] | (b[3] << 8));
    if (cid == 1u && len >= 12u) {
        if (b[4] == 0x03u && b[12] == 0u && b[13] == 0u) {
            (b[10] == (uint8_t)kControl ? c->control : c->browse) = (uint16_t)(b[8] | (b[9] << 8));
        } else if (b[4] == 0x04u) {
            c->ident = b[5];
        }
    } else if (cid == kBrowse && len >= 8u && !(b[4] & 1u)) {
        c->rx = (uint8_t)(((b[4] >> 1) + 1u) & 63u);
        ensure((b[5] >> 6) != 1u || (uint16_t)(b[6] | (b[7] << 8)) <= c->mtu);
        ensure((b[5] >> 6) != 0u || len - 8u <= c->mtu);
    }
    return true;
}

uint32_t cb_count(void *ctx, uint64_t folder)
{
    return static_cast<Ctx *>(ctx)->folders[folder & 3u];
}

bool cb_item(void *ctx, uint64_t folder, uint32_t i, btc_item_t *o)
{
    Ctx *c = static_cast<Ctx *>(ctx);
    ensure(i < c->folders[folder & 3u]);
    o->uid         = i + 1u;
    o->folder      = (i & 1u) != 0u;
    o->playable    = (i & 2u) != 0u;
    o->name        = &c->text[(i * 37u) % sizeof(c->text)];
    o->artist      = (i & 4u) ? c->text : nullptr;
    o->album       = &c->text[sizeof(c->text) - 1u - i % 200u];
    o->duration_ms = i * 7919u;
    return i % 11u != 10u; /* one that has gone */
}

bool cb_may_send(void *ctx)
{
    return !static_cast<Ctx *>(ctx)->hold;
}

void cb_browse(void *ctx, const btc_browse_event_t *e)
{
    Ctx *c = static_cast<Ctx *>(ctx);
    if (e->id == BTC_BROWSE_EVT_ITEM) {
        ensure(e->item && c->open_request && ++c->items <= c->asked);
        for (const char *s : { e->item->name, e->item->artist, e->item->album }) {
            c->sink ^= s ? (uint8_t)strnlen(s, BTC_ITEM_TEXT + 1u) : (uint8_t)0u;
            ensure(!s || strnlen(s, BTC_ITEM_TEXT) < BTC_ITEM_TEXT);
        }
    } else if (e->id != BTC_BROWSE_EVT_CHANGED) {
        ensure(c->open_request);
        c->open_request = false;
        ensure(e->id != BTC_BROWSE_EVT_LISTED || e->value == c->items);
    }
}

void request(Ctx *c, Reader *r)
{
    btc_browse_request_t q = {};
    const uint8_t        w = r->u8();
    q.op          = (btc_browse_op_t)(w % 7u);
    q.now_playing = (w & 0x80u) != 0u;
    q.first       = r->u8();
    q.count       = r->u8();
    q.uid         = r->u8();
    if (c->open_request) {
        ensure(!btc_upper_browse(&c->u, &q));
        return;
    }
    c->asked        = q.op == BTC_BROWSE_LIST ? q.count : 0u;
    c->items        = 0u;
    c->open_request = true; /* the answer may come at once */
    if (!btc_upper_browse(&c->u, &q)) {
        c->open_request = false;
    }
}

/* The peer's side of a channel: asked for by it, or the answer to the host's request; then the configuration. */
void open_channel(Ctx *c, uint16_t psm, uint16_t theirs, const uint8_t *options, uint8_t n)
{
    const uint8_t req[8] = { 0x02u, 0x11u, 4u, 0u, (uint8_t)psm, (uint8_t)(psm >> 8), (uint8_t)theirs, (uint8_t)(theirs >> 8) };
    pdu(c, 1u, req, sizeof(req));
    const uint16_t ours = theirs == kControl ? c->control : c->browse;
    uint8_t conf[32] = { 0x04u, 0x12u, (uint8_t)(4u + n), 0u, (uint8_t)ours, (uint8_t)(ours >> 8), 0u, 0u };
    std::memcpy(&conf[8], options, n);
    pdu(c, 1u, conf, (uint16_t)(8u + n));
    const uint8_t rsp[10] = { 0x05u, c->ident, 6u, 0u, (uint8_t)ours, (uint8_t)(ours >> 8), 0u, 0u, 0u, 0u };
    pdu(c, 1u, rsp, sizeof(rsp));
}

/* A frame of the mode with a right checksum. */
void frame(Ctx *c, uint16_t control, const uint8_t *p, uint16_t len)
{
    uint8_t b[4u + 2u + 700u];
    len = len > 660u ? (uint16_t)660u : len;
    const uint16_t n = (uint16_t)(len + 4u);
    b[0] = (uint8_t)n;
    b[1] = (uint8_t)(n >> 8);
    b[2] = (uint8_t)c->browse;
    b[3] = (uint8_t)(c->browse >> 8);
    b[4] = (uint8_t)control;
    b[5] = (uint8_t)(control >> 8);
    if (len > 0u) {
        std::memcpy(&b[6], p, len);
    }
    const uint16_t crc = btc_ertm_crc(0u, b, (uint16_t)(6u + len));
    b[6u + len] = (uint8_t)crc;
    b[7u + len] = (uint8_t)(crc >> 8);
    pdu(c, c->browse, &b[4], n);
}

} /* namespace */

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    Reader        r{ data, size };
    const uint8_t mode = r.u8();
    static Ctx    c;
    std::memset(static_cast<void *>(&c), 0, sizeof(c));
    for (uint32_t &f : c.folders) {
        f = r.u8();
    }
    std::memset(c.text, 'x', sizeof(c.text) - 1u);
    for (size_t i = 0u; i < sizeof(c.text) - 1u; i += 3u) {
        c.text[i] = (char)r.u8();
    }
    c.lib = { &c, (mode & 8u) ? c.text : nullptr, cb_count, cb_item, [](void *, uint64_t uid) { return (uid & 4u) == 0u; }, 1u };
    btc_upper_ops_t ops = {};
    ops.ctx            = &c;
    ops.send_l2cap_pdu = cb_send;
    ops.library        = &c.lib;
    ops.on_browse      = cb_browse;
    ops.browse_may_send = cb_may_send;
    btc_upper_init(&c.u, &ops, 53u, true);
    btc_upper_set_role(&c.u, (mode & 1u) ? BTC_UPPER_SINK : BTC_UPPER_SOURCE);
    const uint8_t mtu[4] = { 0x01u, 0x02u, 0xA0u, 0x02u };
    open_channel(&c, 0x0017u, kControl, mtu, sizeof(mtu));
    /* the browsing channel: MTU, window, tries and frame size of the peer */
    c.mtu = (uint16_t)(48u + r.u16() % 700u);
    const uint16_t mps = (uint16_t)(48u + r.u16() % 700u);
    const uint8_t  rfc[15] = { 0x01u, 0x02u, (uint8_t)c.mtu, (uint8_t)(c.mtu >> 8), 0x04u, 0x09u, 0x03u,
                               (uint8_t)(1u + r.u8() % 63u), (uint8_t)(r.u8() % 12u), 0u, 0u, 0u, 0u, (uint8_t)mps, (uint8_t)(mps >> 8) };
    open_channel(&c, 0x001Bu, kBrowse, rfc, sizeof(rfc));

    for (uint32_t step = 0u; step < 512u && r.more(); step++) {
        const uint8_t op = r.u8();
        if ((op & 7u) <= 3u) { /* a frame in order; bit 6: the peer has not seen our last ones, bit 7: a bit of it turned */
            uint16_t len = r.u16();
            len = (uint16_t)(len % 661u);
            len = len > r.n - r.pos ? (uint16_t)(r.n - r.pos) : len;
            uint16_t control = (uint16_t)((((op >> 4) & 3u) << 14) | ((uint16_t)c.rx << 8) | ((uint16_t)c.tx << 1));
            uint8_t  p[661];
            std::memcpy(p, r.p + r.pos, len);
            r.pos += len;
            if ((op & 8u) && len >= 6u) { /* a message of the profile, whatever it is: header and length made right */
                const uint8_t label = c.u.br.label;
                p[0] = (mode & 1u) ? (uint8_t)((label << 4) | 2u) : (uint8_t)(p[0] & 0xF0u);
                p[1] = 0x11u;
                p[2] = 0x0Eu;
                p[4] = (uint8_t)((len - 6u) >> 8);
                p[5] = (uint8_t)(len - 6u);
            }
            c.tx = (uint8_t)((c.tx + 1u) & 63u);
            if (op & 0x80u) {
                control = (uint16_t)(control ^ (1u << (r.u8() & 15u)));
            }
            frame(&c, control, p, len);
        } else if ((op & 7u) == 4u) { /* a supervisory frame; most say what has come */
            uint16_t control = (uint16_t)(0x0001u | ((op >> 1) & 0x0Cu) | ((op & 0x20u) ? 0x10u : 0u) | ((op & 0x40u) ? 0x80u : 0u) |
                                          ((uint16_t)c.rx << 8));
            if (op & 0x80u) {
                control = (uint16_t)(control ^ (r.u8() << 8));
            }
            frame(&c, control, nullptr, 0u);
        } else if ((op & 7u) == 5u) { /* the control channel: PlayItem, SetAddressedPlayer, events, their answers */
            uint8_t p[13u + 16u] = { (uint8_t)(op & 0xF0u), 0x11u, 0x0Eu, r.u8(), 0x48u, 0x00u, 0x00u, 0x19u, 0x58u, r.u8(), 0u, 0u, 0u };
            if (op & 8u) {
                p[0] = (uint8_t)(p[0] | 2u);
            }
            const uint8_t n = (uint8_t)(r.u8() % 17u);
            p[12] = n;
            for (uint8_t i = 0u; i < n; i++) {
                p[13u + i] = r.u8();
            }
            pdu(&c, c.control, p, (uint16_t)(13u + n));
        } else if ((op & 7u) == 6u) {
            if (op & 8u) {
                c.fail = !c.fail;
            } else if (op & 0x10u) {
                c.lib.serial = (uint16_t)(c.lib.serial + 1u);
                c.folders[r.u8() & 3u] = r.u8();
            } else {
                request(&c, &r);
            }
        } else if (op & 8u) { /* signalling, as it comes */
            uint8_t       p[24];
            const uint8_t n = (uint8_t)(r.u8() % 21u);
            p[0] = r.u8();
            p[1] = (op & 0x10u) ? c.ident : r.u8();
            p[2] = n;
            p[3] = 0u;
            for (uint8_t i = 0u; i < n; i++) {
                p[4u + i] = r.u8();
            }
            pdu(&c, 1u, p, (uint16_t)(4u + n));
        } else if (op & 0x10u) { /* music in the way, or not any more */
            c.hold = !c.hold;
        } else if (op & 0x20u) {
            btc_browse_resume(&c.u);
            ensure(c.hold || c.fail || !btc_browse_due(&c.u));
        } else {
            btc_upper_on_tick(&c.u);
        }
    }
    btc_upper_reset(&c.u);
    ensure(!c.open_request); /* the end of the link ends it */
    return 0;
}
