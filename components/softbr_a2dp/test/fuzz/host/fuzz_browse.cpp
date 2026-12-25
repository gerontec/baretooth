/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for AVRCP browsing (btc_browse.cpp) and L2CAP's enhanced retransmission mode under it
 * (btc_ertm.cpp): a source with a library and a sink that browses, over a channel opened with real signalling.
 * fuzz_browse_cover is the same with SOFTBR_WITH_COVER_ART: items have pictures (the pictures: fuzz_cover_items).
 *
 * Caller contract (from btc_l2cap_avdtp.cpp and btc_host.cpp):
 *  - Everything of the peer comes through btc_upper_on_l2cap_pdu(), whole PDUs of at most 672 bytes, each in a buffer
 *    of exactly its size so that ASan catches any read behind it.
 *  - The input gives payloads; numbers and checksum of a frame are made right (ertm_fuzz.h; else hardly any frame would
 *    get past the checksum), or right but for bits that the input turns over.
 *  - Checked besides the sanitizers: a message of ours fits the peer's MTU, a list never brings more items than asked
 *    for, a request ends once, the library is asked for items that it has only.
 */
#include "ertm_fuzz.h"
#include "btc_avrcp.h"
#include "btc_browse.h"

#include <initializer_list>

namespace {

struct Ctx : Peer {
    btc_library_t lib;
    uint32_t    asked, items;
    bool        open_request;
    bool        searched;
    uint32_t    folders[4];        /* how many items each of the library's folders has */
    char        text[300];
    volatile uint8_t sink;
};

bool cb_send(void *ctx, const uint8_t *b, uint16_t len)
{
    Peer *c = static_cast<Peer *>(ctx);
    if (c->fail) {
        return false;
    }
    host_sent(c, b, len);
    return true;
}

uint32_t cb_count(void *ctx, uint64_t folder)
{
    ensure(folder != BTC_FOLDER_RESULTS || static_cast<Ctx *>(ctx)->searched);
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
    o->picture     = i * 60013u;
    return i % 11u != 10u; /* one that has gone */
}

/* What a search finds is the folder with BTC_FOLDER_RESULTS & 3u. */
uint32_t cb_search(void *ctx, uint64_t folder, const char *text)
{
    Ctx         *c = static_cast<Ctx *>(ctx);
    const size_t n = strnlen(text, BTC_ITEM_TEXT);
    ensure(folder < BTC_FOLDER_RESULTS && n < BTC_ITEM_TEXT);
    c->searched = true;
    return c->folders[BTC_FOLDER_RESULTS & 3u] = (uint32_t)n * 3u;
}

void cb_browse(void *ctx, const btc_browse_event_t *e)
{
    Ctx *c = static_cast<Ctx *>(static_cast<Peer *>(ctx));
    if (e->id == BTC_BROWSE_EVT_ITEM) {
        ensure(e->item && c->open_request && ++c->items <= c->asked);
        ensure(e->item->picture <= (SOFTBR_WITH_COVER_ART ? 10000000u : 0u));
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
    q.op    = (btc_browse_op_t)(w & 7u);
    q.in    = (btc_browse_in_t)((w >> 4) & 3u); /* one of them is none */
    q.first = r->u8();
    q.count = r->u8();
    q.uid   = r->u8();
    q.text  = (w & 0x40u) ? nullptr : &c->text[q.first];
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
    c.lib = { &c, (mode & 8u) ? c.text : nullptr, cb_count, cb_item, [](void *, uint64_t uid) { return (uid & 4u) == 0u; },
              (mode & 0x10u) ? nullptr : cb_search,
              (mode & 0x20u) ? nullptr : [](void *, uint64_t uid) { return (uid & 2u) == 0u; }, nullptr, 1u, 0u };
    btc_upper_ops_t ops = {};
#if SOFTBR_WITH_COVER_ART
    static const btc_cover_t cover = {};
    ops.cover     = &cover;
    ops.on_cover  = [](void *, const btc_cover_event_t *) {};
    c.lib.picture = [](void *, uint32_t, uint32_t, uint8_t *, uint32_t, btc_picture_t *) { return (uint32_t)0; };
#endif
    ops.ctx            = static_cast<Peer *>(&c);
    ops.send_l2cap_pdu = cb_send;
    ops.library        = &c.lib;
    ops.on_browse      = cb_browse;
    ops.gap_may_send   = cb_may_send;
    btc_upper_init(&c.u, &ops, 53u, true);
    btc_upper_set_role(&c.u, (mode & 1u) ? BTC_UPPER_SINK : BTC_UPPER_SOURCE);
    open_control(&c);
#if SOFTBR_WITH_COVER_ART
    c.u.cv.connected = (mode & 0x40u) != 0u; /* a session for them, without its channel */
#endif
    const Options o = mode_options(&c, &r);
    open_channel(&c, 0x001Bu, kData, o.b, sizeof(o.b));

    for (uint32_t step = 0u; step < 512u && r.more(); step++) {
        const uint8_t op = r.u8();
        if ((op & 7u) <= 3u) {
            data_frame(&c, &r, op, 6u, [&](uint8_t *p, uint16_t len) { /* a message of the profile, whatever it is */
                p[0] = (mode & 1u) ? (uint8_t)((c.u.br.label << 4) | 2u) : (uint8_t)(p[0] & 0xF0u);
                p[1] = 0x11u;
                p[2] = 0x0Eu;
                p[4] = (uint8_t)((len - 6u) >> 8);
                p[5] = (uint8_t)(len - 6u);
            });
        } else if ((op & 7u) == 4u) {
            supervisory(&c, &r, op);
        } else if ((op & 7u) == 5u) { /* PlayItem, AddToNowPlaying, SetAddressedPlayer, events, their answers */
            control_message(&c, &r, op);
        } else if ((op & 7u) == 6u) {
            if (op & 8u) {
                c.fail = !c.fail;
            } else if (op & 0x10u) {
                volatile uint16_t &serial = (op & 0x20u) ? c.lib.list : c.lib.serial;
                serial = (uint16_t)(serial + 1u);
                c.folders[r.u8() & 3u] = r.u8();
            } else {
                request(&c, &r);
            }
        } else if (op & 8u) {
            signalling(&c, &r, op);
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
