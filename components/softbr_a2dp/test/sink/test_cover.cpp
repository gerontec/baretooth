/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Host tests of AVRCP cover art (btc_cover.cpp, SOFTBR_WITH_COVER_ART):
 *  1. the source's target against a scripted controller, byte by byte
 *  2. the sink's controller against a scripted target: finding the channel, the session, pictures, what goes wrong
 *  3. a source and a sink of ours: pictures of all sizes, tracks that change in the middle, frames lost
 *  4. with browsing: the pictures of the items of a library, the same three ways
 */
#include "ertm_peer.h"
#include "btc_avrcp.h"
#include "btc_player.h"

#include <functional>
#include <map>

Wire *g_wire;

static int64_t s_now_us = 1000000;
extern "C" int64_t esp_timer_get_time(void) { return s_now_us; }

static const uint16_t kSdp = 0x0078;
static const Bytes    kUuid = { 0x71, 0x63, 0xDD, 0x54, 0x4A, 0x7E, 0x11, 0xE2, 0xB4, 0x7C, 0x00, 0x50, 0xC2, 0x49, 0x00, 0x48 };
static const Bytes    kSession = { 0xCB, 0, 0, 0, 1 };

static Bytes hdr(uint8_t id, const Bytes &v) { return Bytes{ id } + be16((uint32_t)v.size() + 3u) + v; }
static Bytes obex(uint8_t code, const Bytes &rest) { return Bytes{ code } + be16((uint32_t)rest.size() + 3u) + rest; }
static Bytes type(const std::string &t) { return hdr(0x42, str(t) + Bytes{ 0 }); }
static Bytes handle(const std::string &t)
{
    Bytes b;
    for (char c : t) b = b + Bytes{ 0, (uint8_t)c };
    return hdr(0x30, b + Bytes{ 0, 0 });
}
static Bytes hello(uint16_t packet) { return Bytes{ 0x15, 0 } + be16(packet); }

static Bytes picture(size_t n, uint32_t seed)
{
    Bytes b = { 0xFF, 0xD8 };
    while (b.size() < n) {
        seed = seed * 1103515245u + 12345u;
        b.push_back((uint8_t)(seed >> 16));
    }
    b.resize(n);
    return b;
}

/* Service records */
static Bytes seq(const Bytes &b) { return Bytes{ 0x35, (uint8_t)b.size() } + b; }
static Bytes cover_stack(uint16_t psm)
{
    return seq(seq(Bytes{ 0x19, 1, 0, 0x09 } + be16(psm)) + seq({ 0x19, 0, 8 }));
}
static const Bytes kBrowseStack = seq(seq({ 0x19, 1, 0, 0x09, 0, 0x1B }) + seq({ 0x19, 0, 0x17, 0x09, 1, 4 }));

/* The body of an answer, and its Length header (0: none) */
static Bytes body(const Bytes &p, uint32_t *total = nullptr)
{
    Bytes out;
    for (size_t at = 3; at < p.size();) {
        const uint8_t id = p[at];
        const size_t  n  = id >> 6 == 3 ? 5u : id >> 6 == 2 ? 2u : (size_t)(p[at + 1] << 8 | p[at + 2]);
        if (id == 0xC3 && total) *total = (uint32_t)(p[at + 1] << 24 | p[at + 2] << 16 | p[at + 3] << 8 | p[at + 4]);
        if (id == 0x48 || id == 0x49) out.insert(out.end(), p.begin() + (long)at + 3, p.begin() + (long)(at + n));
        at += n;
    }
    return out;
}

/* The scripted peer opens the channel for pictures. */
static uint16_t cover_open(Host &h, const Bytes &options, uint16_t *result)
{
    to_host(h, 1, sig(0x02, 0x51, le16(BTC_L2CAP_PSM_COVER) + le16(kTheirs)));
    const std::vector<Bytes> r = take(1);
    *result = !r.empty() && r[0][0] == 0x03 ? rd_le(r[0], 8) : (uint16_t)0xFFFF;
    if (*result != 0 || r.size() != 2) return 0;
    const uint16_t our = rd_le(r[0], 4);
    to_host(h, 1, sig(0x05, r[1][1], le16(our) + le16(0) + le16(0) + rfc(3, 8, 10, 2000, 12000, 662)));
    to_host(h, 1, sig(0x04, 0x52, le16(our) + le16(0) + options));
    take(1);
    return our;
}

/* ---- 1. the source's target ---- */

static btc_cover_t s_cover;
static Bytes       s_jpeg;

static void set_cover(const Bytes &b, uint32_t serial, uint16_t w = 200, uint16_t h = 200)
{
    s_jpeg  = b;
    s_cover = { b.empty() ? nullptr : s_jpeg.data(), (uint32_t)b.size(), w, h, serial };
}
static void source_init(Host &h)
{
    h = Host();
    host_init(h, BTC_UPPER_SOURCE);
    h.up.ops.player_take = btc_player_take;
    h.up.ops.player_give = btc_player_give;
    h.up.ops.cover       = &s_cover;
}

/* The attribute 8 of the track, "-" when the answer has none */
static std::string attribute(Host &h, uint16_t ctl, bool named = true)
{
    const Bytes q = be32(0) + be32(0) + (named ? Bytes{ 2 } + be32(1) + be32(8) : Bytes{ 0 });
    to_host(h, ctl, vendor(0x50, 0x01, 0x20, q));
    for (const Bytes &r : take(kCtrl)) {
        if (r[9] != 0x20) continue;
        size_t at = 14;
        for (uint8_t i = 0; i < r[13]; i++) {
            const size_t n = (size_t)(r[at + 6] << 8 | r[at + 7]);
            if (r[at + 3] == 8) return std::string(r.begin() + (long)at + 8, r.begin() + (long)(at + 8 + n));
            at += 8 + n;
        }
    }
    return "-";
}

static int test_target(uint16_t their_mtu, uint16_t their_mps, uint16_t packet)
{
    static Host h;
    Wire w;
    g_wire = &w;
    source_init(h);
    set_cover(picture(15000, 1), 1);
    btc_player_track("Title", "Artist", "Album", "A genre of a long name", 1, 2, 3000, 0);
    CHECK(features_of(h)[8] == 0x08, "enhanced retransmission mode");

    /* the service record */
    const uint16_t sdp = raw_open(h, 1, kSdp);
    std::vector<Bytes> r;
    auto told = [&](const Bytes &stacks, uint8_t features) {
        to_host(h, sdp, { 0x06, 0, 9, 0, 16, 0x35, 3, 0x19, 0x11, 0x0C, 2, 0, 0x35, 6, 0x09, 0, 0x0D, 0x09, 3, 0x11, 0 });
        r = take(kSdp);
        const Bytes lists = seq(seq(Bytes{ 0x09, 0, 0x0D } + seq(stacks) + Bytes{ 0x09, 0x03, 0x11, 0x09, 0x01, features }));
        const uint32_t n = (uint32_t)lists.size();
        return r.size() == 1 && r[0] == Bytes{ 0x07, 0, 9 } + be16(n + 3u) + be16(n) + lists + Bytes{ 0 };
    };
    CHECK(told(cover_stack(BTC_L2CAP_PSM_COVER), 0x13), "OBEX on our PSM, and cover art among the features");
#if SOFTBR_WITH_BROWSING
    static btc_library_t lib;
    lib.count = [](void *, uint64_t) { return (uint32_t)0; };
    lib.item  = [](void *, uint64_t, uint32_t, btc_item_t *) { return false; };
    h.up.ops.library = &lib;
    CHECK(told(kBrowseStack + cover_stack(BTC_L2CAP_PSM_COVER), 0x53), "after the browsing channel");
    h.up.ops.library = nullptr;
#endif

    uint16_t res = 0;
    cover_open(h, mtu(their_mtu), &res);
    CHECK(res == 2, "not without the control channel");
    const uint16_t ctl = raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    Line ln;
    ln.mps = their_mps;
    ln.cid = cover_open(h, mtu(their_mtu) + rfc(3, 8, 10, 0, 0, their_mps), &res);
    CHECK(ln.cid != 0 && res == 0 && h.up.cv.e.open, "open");
    to_host(h, 1, sig(0x02, 0x53, le16(BTC_L2CAP_PSM_COVER) + le16(0x99)));
    r = take(1);
    CHECK(r.size() == 1 && rd_le(r[0], 8) == 4, "one at a time");

    auto ask = [&](const Bytes &q) {
        ln.send(h, q);
        r = ln.sdus(h);
        return r.size() == 1 && r[0].size() == (size_t)(r[0][1] << 8 | r[0][2]) && r[0].size() <= their_mtu ? r[0] : Bytes{ 0, 0, 0 };
    };
    const Bytes thm = type("x-bt/img-thm"), more = obex(0x83, kSession);
    const Bytes get = obex(0x83, kSession + thm + handle("0000001"));

    CHECK(ask(get) == obex(0xD3, {}) && attribute(h, ctl) == "", "nothing without a session, no handle either");
    CHECK(attribute(h, ctl, false) == "-", "nor among all of them");
    CHECK(ask(obex(0x80, hello(packet)))[0] == 0xC6, "whose?");
    Bytes other = kUuid;
    other[15]++;
    CHECK(ask(obex(0x80, hello(packet) + hdr(0x46, other)))[0] == 0xC6 && !h.up.cv.connected, "not that service");
    CHECK(ask(obex(0x80, { 0x15, 0, 1 }))[0] == 0xC0, "too short");
    CHECK(ask(obex(0x80, hello(packet) + Bytes{ 0x46, 0, 99, 1 }))[0] == 0xC0, "a header longer than the packet");
    CHECK(ask(obex(0x80, hello(packet) + hdr(0x46, kUuid))) == obex(0xA0, hello(662) + kSession + hdr(0x4A, kUuid)), "a session");
    CHECK(attribute(h, ctl) == "0000001" && attribute(h, ctl, false) == "0000001", "and the handle");

    /* pictures, in pieces that fit */
    const size_t room = std::min({ (size_t)their_mtu, (size_t)std::max<uint16_t>(packet, 255), (size_t)662 });
    auto whole = [&](const Bytes &q, uint32_t *total) {
        Bytes out;
        for (Bytes a = ask(q);; a = ask(more)) {
            const Bytes  part = body(a, total);
            const size_t at   = out.empty() && *total != 0 ? 8 : 3; /* the length is told once */
            if (part.empty() || (a[0] != 0x90 && a[0] != 0xA0) || (a[0] == 0x90 && a.size() != room)) return Bytes();
            if (a[at] != (a[0] == 0xA0 ? 0x49 : 0x48)) return Bytes();
            out = out + part;
            if (a[0] == 0xA0) return out;
        }
    };
    uint32_t serial = 1;
    for (size_t n : { (size_t)4, room - 12, room - 11, room - 10, 2 * room - 17, 2 * room - 16, 2 * room - 18, (size_t)15000 }) {
        set_cover(picture(n, (uint32_t)n), ++serial);
        char text[8];
        std::snprintf(text, sizeof(text), "%07u", (unsigned)serial);
        for (const std::string t : { "x-bt/img-thm", "x-bt/img-img" }) {
            uint32_t total = 0;
            const Bytes desc = t == "x-bt/img-img" ? hdr(0x71, str("<image-descriptor version=\"1.0\"/>")) : Bytes();
            if (15 + 33 + 3 + desc.size() > ln.mps && ln.mps < 60) continue;
            CHECK(whole(obex(0x83, kSession + type(t) + handle(text) + desc), &total) == s_jpeg && total == n, "the whole picture");
        }
        CHECK(ask(more) == obex(0xC0, {}), "there is no more");
    }
    const std::string xml = "<image-properties version=\"1.0\" handle=\"0000009\"><native encoding=\"JPEG\" pixel=\"200*200\" "
                            "size=\"15000\"/></image-properties>";
    uint32_t total = 0;
    CHECK(whole(obex(0x83, kSession + type("x-bt/img-properties") + handle("0000009")), &total) == str(xml) && total == 0, "properties");

    /* a request in two packets; a handle without its end; single response mode is not granted */
    CHECK(ask(obex(0x03, kSession + thm)) == obex(0x90, {}), "the rest of it");
    Bytes bare = handle("0000009");
    bare = hdr(0x30, Bytes(bare.begin() + 3, bare.end() - 2));
    Bytes a = ask(obex(0x83, kSession + bare + Bytes{ 0x97, 1 }));
    CHECK(a[0] == 0x90 && a[3] == 0xC3 && a[8] == 0x48, "the picture, no word of the mode");
    /* replaced in the middle */
    set_cover(picture(900, 5), 10);
    CHECK(ask(more) == obex(0xC4, {}) && ask(more) == obex(0xC0, {}), "gone");
    /* the handle before the type, in one packet and in two */
    const Bytes abort = obex(0xFF, kSession);
    a = ask(obex(0x83, kSession + handle("0000010") + thm));
    CHECK(a[0] == 0x90 && a[3] == 0xC3 && ask(abort) == obex(0xA0, {}), "in any order");
    CHECK(ask(obex(0x03, kSession + handle("0000010"))) == obex(0x90, {}), "the rest of it");
    a = ask(obex(0x83, kSession + thm));
    CHECK(a[0] == 0x90 && a[3] == 0xC3 && ask(abort) == obex(0xA0, {}), "in two packets too");
    CHECK(ask(obex(0x83, kSession + thm)) == obex(0xC4, {}), "nothing is left of a handle");
    /* a new handle in the middle of a picture: a request without a type, and never the old one's place in the new picture */
    set_cover(picture(4 * room, 5), 13);
    CHECK(ask(obex(0x83, kSession + thm + handle("0000013")))[0] == 0x90 && ask(more)[0] == 0x90, "in the middle");
    set_cover(picture(9, 5), 14);
    CHECK(ask(obex(0x83, kSession + handle("0000014"))) == obex(0xC0, {}) && ask(more) == obex(0xC0, {}), "of what kind?");
    set_cover(picture(4 * room, 5), 15);
    CHECK(ask(obex(0x83, kSession + thm + handle("0000015")))[0] == 0x90 && ask(more)[0] == 0x90, "in the middle again");
    set_cover(picture(9, 5), 16);
    CHECK(body(ask(obex(0x83, kSession + handle("0000016") + thm))) == s_jpeg, "the new one, from its start");
    set_cover(picture(900, 5), 10);
    CHECK(ask(obex(0x83, kSession + thm + handle("0000009"))) == obex(0xC4, {}), "the old one");
    CHECK(ask(obex(0x83, kSession + thm + handle("000001x"))) == obex(0xC4, {}), "no handle");
    CHECK(ask(obex(0x83, kSession + thm + handle("000000:"))) == obex(0xC4, {}), "nor this one, though ':' follows '9'");
    /* six digits; the frame's checksum behind them looks like the seventh */
    const Bytes six = handle("000001");
    for (uint32_t i = 0; i < 0x10000 && ln.mps == 662; i++) {
        const Bytes q = obex(0x83, kSession + thm + hdr(0x01, be16(i)) + Bytes{ 0x30, 0, 15 } + Bytes(six.begin() + 3, six.end() - 2));
        const Bytes f = ln.frame((uint16_t)(ln.tx << 1), q);
        if (f[f.size() - 2] == 0 && f.back() >= '0' && f.back() <= '9') {
            set_cover(picture(900, 5), 10u + f.back() - '0');
            CHECK(ask(q) == obex(0xC4, {}), "a handle that is too short");
            set_cover(picture(900, 5), 10);
            break;
        }
    }
    CHECK(ask(obex(0x83, kSession + handle("0000010"))) == obex(0xC0, {}), "what of it?");
    CHECK(ask(obex(0x83, kSession + type("x-bt/img-listing") + handle("0000010"))) == obex(0xC0, {}), "unknown");
    CHECK(ask(obex(0x83, kSession + type("x-bt/img-thmb") + handle("0000010"))) == obex(0xC0, {}), "nearly known");
    CHECK(ask(obex(0x83, Bytes{ 0xCB, 0, 0, 0, 2 } + thm + handle("0000010"))) == obex(0xD3, {}), "another session");
    CHECK(ask(obex(0x83, kSession + thm + Bytes{ 0x30, 0, 2 })) == obex(0xC0, {}), "a header shorter than itself");
    CHECK(ask(obex(0x82, kSession)) == obex(0xD1, {}), "nothing to put here");
    CHECK(ask(obex(0x83, kSession + thm + handle("0000010")))[0] == 0x90 && ask(obex(0xFF, kSession)) == obex(0xA0, {}) &&
              ask(more) == obex(0xC0, {}),
          "ended by the controller");
    /* a request before the answer to the last one has arrived; a new session in the middle of a picture */
    set_cover(picture(4 * room, 7), 10);
    ln.send(h, obex(0x83, kSession + thm + handle("0000010")));
    ln.send(h, more);
    r = ln.sdus(h);
    const auto from = s_jpeg.begin(), cut = from + (long)(room - 11);
    CHECK(r.size() == 1 && body(r[0]) == Bytes(from, cut), "the first is answered");
    CHECK(body(ask(more)) == Bytes(cut, cut + (long)(room - 6)), "and nothing is left out");
    const Bytes hi = obex(0x80, hello(packet) + hdr(0x46, kUuid));
    CHECK(ask(hi)[0] == 0xA0 && ask(more) == obex(0xC0, {}), "more of what?");
    set_cover({}, 11);
    CHECK(attribute(h, ctl) == "" && ask(obex(0x83, kSession + thm + handle("0000011"))) == obex(0xC4, {}), "none");
    set_cover(picture(700, 2), 12);
    CHECK(attribute(h, ctl) == "0000012", "one again");
    CHECK(ask(obex(0x81, kSession)) == obex(0xA0, {}) && attribute(h, ctl) == "" &&
              ask(obex(0x83, kSession + thm + handle("0000012"))) == obex(0xD3, {}),
          "the session ends");
    CHECK(!ln.bad, "every frame was right");
    ln.send(h, { 0x83, 0, 9, 1 });
    r = take(1);
    CHECK(r.size() == 1 && r[0][0] == 0x06 && !h.up.cv.e.open, "not OBEX: closed");
    to_host(h, 1, sig(0x07, r[0][1], le16(kTheirs) + le16(ln.cid)));

    /* the next channel begins with nothing of the last one */
    const Bytes good = mtu(their_mtu) + rfc(3, 8, 10, 0, 0, their_mps);
    auto again = [&](const Bytes &options) {
        ln     = Line();
        ln.mps = their_mps;
        ln.cid = cover_open(h, options, &res);
        return ln.cid != 0;
    };
    auto leave = [&] {
        to_host(h, 1, sig(0x06, 0x55, le16(ln.cid) + le16(kTheirs)));
        return take(1).size() == 1;
    };
    CHECK(again(good) && ask(hi)[0] == 0xA0 && attribute(h, ctl) == "0000012", "a session on another channel");
    CHECK(leave() && attribute(h, ctl) == "", "it ends with the channel");
    CHECK(again(mtu(their_mtu)) && !h.up.cv.e.open && leave(), "basic mode is refused");
    CHECK(again(mtu(their_mtu)) && !h.up.cv.e.open, "and again");
    to_host(h, 1, sig(0x04, 0x56, le16(ln.cid) + le16(0) + good));
    CHECK(h.up.cv.e.open, "a peer that then takes ours");
    take(1);
    /* it takes less from now on */
    set_cover(picture(4 * room, 7), 13);
    CHECK(ask(hi)[0] == 0xA0 && ask(obex(0x83, kSession + thm + handle("0000013"))).size() == room, "as much as fits");
    const uint16_t less = std::min<uint16_t>(their_mtu, 90);
    to_host(h, 1, sig(0x04, 0x57, le16(ln.cid) + le16(0) + mtu(less) + rfc(3, 8, 10, 0, 0, their_mps)));
    r = take(1);
    CHECK(r.size() == 1 && r[0][0] == 0x05 && rd_le(r[0], 8) == 0 && ask(more).size() == less, "then less");
    return 0;
}

/* The longest texts and a handle in one frame */
static int test_long_attributes(void)
{
    static Host h;
    Wire w;
    g_wire = &w;
    source_init(h);
    set_cover(picture(400, 1), BTC_COVER_SERIALS);
    const std::string s(200, 'x');
    btc_player_track(s.c_str(), s.c_str(), s.c_str(), s.c_str(), 4000000000u, 4000000000u, 4000000000u, 0);
    const uint16_t ctl = raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    h.up.cv.connected = true;
    to_host(h, ctl, vendor(0x50, 0x01, 0x20, be32(0) + be32(0) + Bytes{ 0 }));
    const std::vector<Bytes> r = take(kCtrl);
    CHECK(r.size() == 1 && r[0].size() == 512 && r[0][13] == 8 && holds(r[0], str("4999999")), "512 bytes");
    return 0;
}

/* ---- 2. the sink's controller ---- */

struct Got {
    int      begins = 0, ends = 0, nones = 0;
    uint8_t  status = 0;
    uint32_t total = 0;
    Bytes    data;
    bool     open = false, wrong = false;
};
static Got s_track, s_item;                 /* the pictures of tracks, and of items of the library */
static Got &s_got = s_track;
static uint32_t s_item_is;                  /* of which the last one was */
static std::function<void()> s_item_over;   /* what an application does when one has ended */
static std::function<void()> s_track_none;  /* ... and when the track has none */

static void on_cover(void *, const btc_cover_event_t *e)
{
    Got &s_got = e->item ? s_item : s_track;
    s_got.wrong |= (e->item ? s_track : s_item).open; /* never two at once */
    s_item_is = e->item ? e->item : s_item_is;
    switch (e->id) {
    case BTC_COVER_EVT_BEGIN:
        s_got.wrong |= s_got.open;
        s_got.open  = true;
        s_got.total = e->total;
        s_got.data.clear();
        s_got.begins++;
        break;
    case BTC_COVER_EVT_DATA:
        s_got.wrong |= !s_got.open || e->len == 0;
        s_got.data.insert(s_got.data.end(), e->data, e->data + e->len);
        s_got.wrong |= s_got.data.size() > (s_got.total != 0 ? s_got.total : 0x40000u); /* no more than was told */
        break;
    case BTC_COVER_EVT_END:
        s_got.wrong |= !s_got.open;
        s_got.open   = false;
        s_got.status = e->status;
        if (e->status != BTC_COVER_OK) s_got.data.clear(); /* as an application would */
        s_got.ends++;
        break;
    case BTC_COVER_EVT_NONE:
        s_got.wrong |= s_got.open;
        s_got.status = e->status;
        s_got.nones++;
        break;
    }
    if (e->item && (e->id == BTC_COVER_EVT_END || e->id == BTC_COVER_EVT_NONE) && s_item_over) {
        const std::function<void()> f = s_item_over;
        f();
    }
    if (!e->item && e->id == BTC_COVER_EVT_NONE && s_track_none) {
        const std::function<void()> f = s_track_none;
        f();
    }
}
static void sink_init(Host &h)
{
    h = Host();
    host_init(h, BTC_UPPER_SINK);
    h.up.ops.on_cover = on_cover;
    s_track = s_item = Got();
    s_item_over = s_track_none = nullptr;
}

/* The scripted phone */
struct Phone {
    Host    &h;
    Line     ln{};
    uint16_t ctl = 0, sdp = 0;
    uint8_t  tx[2] = {};

    explicit Phone(Host &host) : h(host) {}
    /* The host's request for a channel to this PSM is taken, with these options in our configuration. */
    uint16_t accept(uint16_t psm, uint16_t theirs, const Bytes &options)
    {
        std::vector<Bytes> r = take(1);
        if (r.size() != 1 || r[0][0] != 0x02 || rd_le(r[0], 4) != psm) return 0;
        const uint16_t ours = rd_le(r[0], 6);
        to_host(h, 1, sig(0x03, r[0][1], le16(theirs) + le16(ours) + le16(0) + le16(0)));
        r = take(1);
        if (r.size() != 1 || r[0][0] != 0x04) return 0;
        to_host(h, 1, sig(0x05, r[0][1], le16(ours) + le16(0) + le16(0)));
        to_host(h, 1, sig(0x04, 0x41, le16(ours) + le16(0) + options));
        r = take(1);
        return r.size() == 1 && r[0][0] == 0x05 && rd_le(r[0], 8) == 0 ? ours : (uint16_t)0;
    }
    bool control()
    {
        ctl = raw_open(h, 0x0017, kCtrl);
        take(kCtrl);
        return ctl != 0;
    }
    bool asked() /* the question for the record */
    {
        const std::vector<Bytes> r = take(kSdp);
        if (r.size() != 1 || r[0].size() < 18 || r[0][0] != 0x06) return false;
        tx[0] = r[0][1];
        tx[1] = r[0][2];
        return Bytes(r[0].begin() + 5, r[0].begin() + 17) == Bytes({ 0x35, 3, 0x19, 0x11, 0x0C, 2, 0, 0x35, 3, 0x09, 0, 0x0D });
    }
    void record(const Bytes &part, const Bytes &state)
    {
        const Bytes b = be16((uint32_t)part.size()) + part + state;
        to_host(h, sdp, Bytes{ 0x07, tx[0], tx[1] } + be16((uint32_t)b.size()) + b);
    }
    bool closes(uint16_t theirs, uint16_t ours) /* the host closes this one */
    {
        const std::vector<Bytes> r = take(1);
        if (r.size() != 1 || r[0] != sig(0x06, r[0][1], le16(theirs) + le16(ours))) return false;
        to_host(h, 1, sig(0x07, r[0][1], le16(theirs) + le16(ours)));
        return true;
    }
    bool ticks(int n)
    {
        for (int i = 0; i < n; i++) btc_upper_on_tick(&h.up);
        return true;
    }
    /* From the control channel to the picture channel */
    bool looks(int wait)
    {
        ticks(wait - 1);
        if (!take(1).empty()) return false;
        ticks(1);
        sdp = accept(1, kSdp, mtu(672));
        return sdp != 0 && asked();
    }
    bool found(int wait, const Bytes &rec)
    {
        if (!looks(wait)) return false;
        record(rec, { 0 });
        return closes(kSdp, sdp);
    }
    bool open(uint16_t psm, uint16_t mps)
    {
        ln     = Line();
        ln.mps = mps;
        ln.cid = accept(psm, kTheirs, mtu(1691) + rfc(3, 8, 10, 0, 0, mps));
        return ln.cid != 0;
    }
    Bytes came()
    {
        const std::vector<Bytes> r = ln.sdus(h);
        return r.size() == 1 ? r[0] : Bytes();
    }
    /* The question for the track: how many attributes; 0: none came. Answered with this handle ("-": without one). */
    int track(const std::string &hd)
    {
        for (const Bytes &q : take(kCtrl)) {
            if (q[9] != 0x20) continue;
            Bytes b = Bytes{ (uint8_t)(hd == "-" ? 1 : 2) } + be32(1) + be16(0x6A) + be16(2) + str("Ab");
            if (hd != "-") b = b + be32(8) + be16(0x6A) + be16((uint32_t)hd.size()) + str(hd);
            to_host(h, ctl, vendor((uint8_t)(q[0] | 2), 0x0C, 0x20, b));
            return q[21];
        }
        return 0;
    }
    int changed(const std::string &hd) /* another track */
    {
        btc_upper_avrcp_get_track(&h.up);
        return track(hd);
    }
};

static Bytes record(const Bytes &stacks) { return seq(Bytes{ 0x09, 0, 0x0D } + seq(stacks)); }

static const Bytes kAnswer = obex(0xA0, hello(0x1000) + Bytes{ 0xCB, 0x12, 0x34, 0x56, 0x78 } + hdr(0x4A, kUuid));
static const Bytes kId     = { 0xCB, 0x12, 0x34, 0x56, 0x78 };
static Bytes wants(const std::string &hd) { return obex(0x83, kId + type("x-bt/img-thm") + handle(hd)); }

static int test_controller(void)
{
    static Host h;
    static Wire w;
    w      = Wire();
    g_wire = &w;
    sink_init(h);
    Phone p(h);
    CHECK(features_of(h)[8] == 0x08, "enhanced retransmission mode");
    CHECK(p.control() && p.changed("-") == 7, "seven attributes without the channel");

    /* the record, cut at every byte: the second part follows a continuation state */
    const Bytes rec = seq(record(kBrowseStack + cover_stack(0x1021)));
    const uint16_t psm = 0x1021;
    p.ticks(3);
    CHECK(take(1).empty(), "not at once");
    p.ticks(1);
    p.sdp = p.accept(1, kSdp, mtu(48));
    CHECK(p.sdp != 0 && p.asked(), "asked where the pictures are");
    p.tx[1]++;
    p.record({ 0x35, 0 }, { 0 });
    p.tx[1]--;
    CHECK(take(1).empty(), "the answer to another question");
    for (size_t i = 0; i < rec.size(); i++) {
        if (i > 0) {
            const std::vector<Bytes> r = take(kSdp);
            CHECK(r.size() == 1 && Bytes(r[0].begin() + 17, r[0].end()) == Bytes({ 2, 0xAB, (uint8_t)i }), "goes on");
            p.tx[1] = r[0][2];
        }
        p.record({ rec[i] }, i + 1 < rec.size() ? Bytes{ 2, 0xAB, (uint8_t)(i + 1) } : Bytes{ 0 });
    }
    CHECK(p.closes(kSdp, p.sdp) && p.open(psm, 662), "found, opened");
    CHECK(p.came() == obex(0x80, hello(662) + hdr(0x46, kUuid)) && p.track("-") == 0, "a session");
    p.ln.send(h, kAnswer);
    CHECK(p.track("0000007") == 8 && p.came() == wants("0000007"), "then the track, and its picture");

    /* a picture in uneven pieces, one of them empty */
    const Bytes pic = picture(1500, 3);
    auto piece = [&](uint8_t code, size_t from, size_t to, const Bytes &before = {}) {
        p.ln.send(h, obex(code, before + hdr(code == 0xA0 ? 0x49 : 0x48, Bytes(pic.begin() + (long)from, pic.begin() + (long)to))));
    };
    const Bytes more = obex(0x83, kId);
    piece(0x90, 0, 0, Bytes{ 0xC3 } + be32(1500));
    CHECK(s_got.begins == 0 && p.came() == more, "nothing yet");
    piece(0x90, 0, 600, Bytes{ 0xC3 } + be32(1500) + Bytes{ 0x97, 1 } + hdr(0x4C, { 1, 2 }) + hdr(0x01, { 0, 0 }));
    CHECK(s_got.begins == 1 && s_got.total == 1500 && p.came() == more, "it begins");
    piece(0x90, 600, 601);
    CHECK(p.came() == more, "a byte");
    piece(0x90, 601, 1257);
    CHECK(p.came() == more, "as much as fits");
    piece(0xA0, 1257, 1500);
    CHECK(s_got.ends == 1 && s_got.status == 0 && s_got.data == pic && p.came().empty(), "all of it");
    CHECK(p.changed("0000007") == 8 && p.came().empty() && s_got.nones == 0, "the same picture is not asked for again");
    CHECK(p.changed("-") == 8 && s_got.nones == 1 && s_got.status == 0 && p.came().empty(), "a track without one");
    CHECK(p.changed("") == 8 && s_got.nones == 1, "another");

    /* the track changes: before the first piece, in the middle, at the last, and back */
    p.changed("0000008");
    CHECK(p.came() == wants("0000008"), "8");
    p.changed("0000009");
    CHECK(p.came().empty(), "its answer comes first");
    piece(0x90, 0, 100);
    CHECK(p.came() == obex(0xFF, kId) && s_got.begins == 1, "ended");
    p.ln.send(h, obex(0xA0, {}));
    CHECK(p.came() == wants("0000009"), "9");
    piece(0x90, 0, 100);
    CHECK(p.came() == more && s_got.begins == 2, "it begins");
    p.changed("-");
    CHECK(s_got.ends == 2 && s_got.status == BTC_COVER_ERR_REPLACED && p.came().empty(), "of no use");
    p.changed("0000010");
    piece(0xA0, 100, 200);
    CHECK(p.came() == wants("0000010") && s_got.nones == 1, "it was over anyway; 10");
    piece(0x90, 0, 100);
    p.came();
    p.changed("-");
    piece(0x90, 100, 200);
    CHECK(p.came() == obex(0xFF, kId), "ended");
    p.ln.send(h, obex(0xD1, {}));
    CHECK(s_got.nones == 2 && p.came().empty() && h.up.cv.step != 0, "none now, whatever it says");

    /* refused; answers without a picture */
    p.changed("0000011");
    p.came();
    p.ln.send(h, obex(0xC4, {}));
    CHECK(s_got.nones == 3 && s_got.status == 0xC4 && p.came().empty(), "not found");
    p.changed("0000012");
    p.came();
    p.ln.send(h, obex(0xA0, {}));
    CHECK(s_got.nones == 4 && s_got.status == BTC_COVER_ERR_BAD && p.came().empty(), "an empty one");
    p.changed("0000013");
    int asks = 0;
    for (Bytes q = p.came(); q[0] == 0x83; q = p.came(), asks++) p.ln.send(h, obex(0x90, {}));
    CHECK(asks == 9 && s_got.nones == 5, "nothing, for ever");
    p.ln.send(h, obex(0xA0, {}));
    CHECK(p.came().empty() && s_got.nones == 5, "not asked for again, nor told twice");
    p.changed("0000014");
    CHECK(p.came() == wants("0000014"), "14");
    piece(0x90, 0, 100);
    p.came();
    p.ln.send(h, Bytes{ 0x90, 0, 8, 0x48, 0, 9, 1, 2 });
    CHECK(s_got.status == BTC_COVER_ERR_BAD && s_got.ends == s_got.begins && p.came() == obex(0xFF, kId), "a header that is too long");
    p.ln.send(h, obex(0xA0, {}));
    CHECK(p.came().empty() && s_got.nones == 5, "it has ended, and that is all");
    CHECK(p.changed("0000014") == 8 && p.came() == wants("0000014"), "when it is told again");

    /* answers that do not acknowledge the request: the next one cannot go out yet */
    auto unheard = [&] { /* takes our frame, but not in the peer's numbers */
        const size_t n = take(kTheirs).size();
        return n == 1;
    };
    auto heard = [&] {
        p.ln.rx = (uint8_t)((p.ln.rx + 1) & 63);
        to_host(h, p.ln.cid, p.ln.frame(0x0001, {}));
        p.ticks(1);
        return p.came();
    };
    piece(0x90, 0, 100);
    CHECK(unheard(), "more, which is not acknowledged");
    piece(0x90, 100, 200);
    piece(0x90, 200, 300);
    CHECK(s_got.data.size() == 200, "a piece that was not asked for");
    CHECK(heard() == more, "asked now");
    piece(0x90, 200, 300);
    CHECK(unheard() && s_got.data == Bytes(pic.begin(), pic.begin() + 300), "nothing twice, nothing left out");
    piece(0x90, 300, 400);
    p.changed("0000015");
    CHECK(s_got.status == BTC_COVER_ERR_REPLACED && heard() == obex(0xFF, kId), "the other end is told that it is over");
    p.ln.send(h, obex(0xA0, {}));
    CHECK(p.came() == wants("0000015"), "15");

    /* the channel goes in the middle, and is looked up again a while later: three times */
    piece(0x90, 0, 100);
    p.came();
    to_host(h, 1, sig(0x06, 0x35, le16(p.ln.cid) + le16(kTheirs)));
    CHECK(s_got.status == BTC_COVER_ERR_NO_CHANNEL && s_got.ends == s_got.begins && take(1).size() == 1, "gone");
    take(kTheirs);
    CHECK(p.found(20, rec) && p.open(psm, 100) && !p.came().empty(), "found again");
    p.ln.send(h, kAnswer);
    CHECK(p.track("0000015") == 8 && p.came() == wants("0000015"), "from the start");
    piece(0xA0, 0, 600);
    CHECK(s_got.status == 0 && s_got.data.size() == 600 && !s_got.wrong && !p.ln.bad, "and all of it, in small frames");
    for (int i = 0; i < 4; i++) {
        to_host(h, 1, sig(0x06, 0x35, le16(p.ln.cid) + le16(kTheirs)));
        take(1);
        take(kTheirs);
        if (i < 3) CHECK(p.found(20, rec) && p.open(psm, 662), "found again");
    }
    CHECK(p.ticks(100) && take(1).empty(), "then left at that");
    btc_upper_reset(&h.up);
    CHECK(!s_got.open && !s_got.wrong, "reset");
    return 0;
}

/* Up to the request for picture 1 */
static bool wanted(Phone &p)
{
    if (!p.control() || !p.found(4, seq(record(cover_stack(0x1021)))) || !p.open(0x1021, 662) || p.came().empty()) return false;
    p.ln.send(p.h, kAnswer);
    return p.track("0000001") == 8 && p.came() == wants("0000001");
}

/* What a source says of a picture's length and what then comes; its answers that are none */
static int test_lengths(void)
{
    static Host h;
    static Wire w;
    const Bytes pic = picture(700, 9), more = obex(0x83, kId), stop = obex(0xFF, kId);
    auto length = [](uint32_t n) { return Bytes{ 0xC3 } + be32(n); };
    auto part   = [&](size_t from, size_t to) { return hdr(0x48, Bytes(pic.begin() + (long)from, pic.begin() + (long)to)); };
    struct Case {
        std::vector<Bytes> answers;
        uint8_t  status;
        int      begins;
        uint32_t total;
        bool     stopped; /* it would go on: ended by us */
    };
    const Case cases[] = {
        { { obex(0x90, length(700)), obex(0x90, part(0, 600)), obex(0xA0, part(600, 700)) }, 0, 1, 700, false },
        { { obex(0x90, part(0, 600) + length(700)), obex(0xA0, part(600, 700)) }, 0, 1, 700, false },
        { { obex(0xA0, part(0, 300) + part(300, 600) + length(600)) }, 0, 1, 600, false },
        { { obex(0x90, length(0) + part(0, 600)), obex(0xA0, part(600, 700)) }, 0, 1, 0, false },
        { { obex(0x90, part(0, 600)), obex(0x90, length(9) + part(600, 650)), obex(0xA0, part(650, 700)) }, 0, 1, 0, false },
        { { obex(0xA0, length(10) + part(0, 11)) }, 3, 0, 0, false },          /* more than it said, at once and later */
        { { obex(0x90, length(10) + part(0, 11)) }, 3, 0, 0, true },
        { { obex(0x90, length(10) + part(0, 10)), obex(0x90, part(10, 11)) }, 3, 1, 10, true },
        { { obex(0x90, length(10) + part(0, 9)), obex(0xA0, part(9, 11)) }, 3, 1, 10, false },
        { { obex(0x90, length(10) + part(0, 8)), obex(0xA0, part(8, 9)) }, 3, 1, 10, false }, /* less */
        { { obex(0x90, length(10) + part(0, 8)), obex(0xA0, {}) }, 3, 1, 10, false },
        { { obex(0x90, length(0x40001) + part(0, 8)) }, 3, 0, 0, true },       /* no picture of 200 x 200 is as long */
        { { obex(0x90, length(0x40000) + part(0, 8)), obex(0xC1, {}) }, 0xC1, 1, 0x40000, false },
        { { obex(0x90, part(0, 8)), obex(0x00, {}) }, 3, 1, 0, false },        /* codes that look like ours */
        { { obex(0x90, part(0, 8)), obex(0x01, {}) }, 3, 1, 0, false },
        { { obex(0x90, part(0, 8)), obex(0x02, {}) }, 3, 1, 0, false },
        { { obex(0x90, part(0, 8)), obex(0xBF, {}) }, 3, 1, 0, false },
        { { obex(0x90, part(0, 8)), obex(0xC0, {}) }, 0xC0, 1, 0, false },
        { { obex(0x44, {}) }, 3, 0, 0, false },
    };
    for (const Case &c : cases) {
        w      = Wire();
        g_wire = &w;
        sink_init(h);
        Phone p(h);
        CHECK(wanted(p), "asked for");
        for (size_t i = 0; i < c.answers.size(); i++) {
            p.ln.send(h, c.answers[i]);
            const Bytes q = p.came();
            CHECK(q == (i + 1 < c.answers.size() ? more : c.stopped ? stop : Bytes()), "goes on until then");
        }
        CHECK(!s_got.wrong && !s_got.open && s_got.begins == c.begins && s_got.ends == c.begins && s_got.nones == 1 - c.begins &&
                  s_got.status == c.status && s_got.total == c.total,
              "told once, and right");
        CHECK(c.status != 0 || s_got.data == Bytes(pic.begin(), pic.begin() + (long)s_got.data.size()), "the picture");
    }
    /* one that never ends */
    w      = Wire();
    g_wire = &w;
    sink_init(h);
    Phone p(h);
    CHECK(wanted(p), "asked for");
    size_t n = 0;
    Bytes  q = more;
    for (; q == more && n < 1000000; n += 600) {
        p.ln.send(h, obex(0x90, part(0, 600)));
        q = p.came();
    }
    CHECK(q == stop && n == (0x40000u / 600u + 1u) * 600u && s_got.status == BTC_COVER_ERR_BAD && s_got.ends == 1 && !s_got.wrong,
          "not for ever");
    return 0;
}

/* The question's channel ends late: the pictures' own is asked for, or there, by then. */
static int test_late_end(void)
{
    static Host h;
    static Wire w;
    for (int when = 0; when < 3; when++) {
        w      = Wire();
        g_wire = &w;
        sink_init(h);
        Phone p(h);
        CHECK(p.control() && p.looks(4), "asks");
        p.record(seq(record(cover_stack(0x1021))), { 0 });
        std::vector<Bytes> r = take(1);
        CHECK(r.size() == 1 && r[0][0] == 0x06, "the question's channel is closed");
        const Bytes end = sig(0x07, r[0][1], le16(kSdp) + le16(p.sdp));
        p.ticks(1);
        if (when == 0) to_host(h, 1, end);
        CHECK(p.open(0x1021, 662), "one request for the pictures' channel");
        if (when == 1) to_host(h, 1, end);
        CHECK(p.came() == obex(0x80, hello(662) + hdr(0x46, kUuid)), "a session");
        p.ln.send(h, kAnswer);
        CHECK(p.track("0000001") == 8 && p.came() == wants("0000001"), "a picture");
        if (when == 2) to_host(h, 1, end);
        p.ln.send(h, obex(0xA0, hdr(0x49, picture(99, 1))));
        CHECK(s_got.ends == 1 && s_got.status == 0 && s_got.data == picture(99, 1) && take(1).empty() &&
                  count_chans(h, BTC_CHAN_ROLE_SDP_COVER) == 0 && count_chans(h, BTC_CHAN_ROLE_COVER) == 1,
              "it stays");
    }
    /* it ends before there was an answer: looked up again */
    w      = Wire();
    g_wire = &w;
    sink_init(h);
    Phone p(h);
    CHECK(p.control() && p.looks(4), "asks");
    to_host(h, 1, sig(0x06, 0x37, le16(p.sdp) + le16(kSdp)));
    CHECK(take(1).size() == 1 && p.found(20, seq(record(cover_stack(0x1021)))) && p.open(0x1021, 662), "later");
    return 0;
}

/* Phones without pictures, or that never answer */
static int test_no_pictures(void)
{
    static Host h;
    static Wire w;
    const Bytes none[] = { { 0x35, 0 },
                           {},
                           seq(record(kBrowseStack)),
                           seq(record(cover_stack(0x1022))),            /* no PSM is even */
                           seq(record(cover_stack(0x0001))),            /* these are for something else */
                           seq(record(cover_stack(0x0019))),
                           seq(record({ 0x35, 5, 0x35, 3, 0x19, 0, 8 })), /* OBEX over nothing */
                           seq(seq({ 0x09, 0, 0x0E }) + seq({ 1, 2 })),
                           seq(seq({ 0x09 }) + Bytes{ 0, 0x0D } + seq(cover_stack(0x1021))) }; /* a record of one byte */
    for (const Bytes &rec : none) {
        w      = Wire();
        g_wire = &w;
        sink_init(h);
        Phone p(h);
        CHECK(p.control() && p.found(4, rec) && p.ticks(200) && take(1).empty(), "none, and not asked again");
    }
    /* every cut of a good record, and one with a wrong byte anywhere: no harm */
    const Bytes good = seq(record(kBrowseStack) + record(kBrowseStack + cover_stack(0x1021)));
    for (size_t i = 0; i < 2 * good.size(); i++) {
        w      = Wire();
        g_wire = &w;
        sink_init(h);
        Phone p(h);
        Bytes rec = good;
        if (i < good.size()) rec.resize(i); else rec[i - good.size()] ^= 0x15;
        CHECK(p.control() && p.found(4, rec), "answered");
        const std::vector<Bytes> r = take(1);
        CHECK(i >= good.size() || r.empty(), "cut");
        CHECK(r.empty() || (r[0][0] == 0x02 && r[0][4] % 2 == 1), "a PSM");
    }
    { /* an error in place of the record, a refused question, a refused channel, a refused session */
        w      = Wire();
        g_wire = &w;
        sink_init(h);
        Phone p(h);
        CHECK(p.control() && p.ticks(4), "asks");
        std::vector<Bytes> r = take(1);
        CHECK(r.size() == 1 && r[0][0] == 2, "a channel for the question");
        to_host(h, 1, sig(0x03, r[0][1], le16(0) + le16(rd_le(r[0], 6)) + le16(4) + le16(0)));
        CHECK(p.found(20, seq(record(cover_stack(0x1021)))), "no room at first");
        r = take(1);
        CHECK(r.size() == 1 && rd_le(r[0], 4) == 0x1021, "the channel");
        to_host(h, 1, sig(0x03, r[0][1], le16(0) + le16(rd_le(r[0], 6)) + le16(4) + le16(0)));
        CHECK(p.found(20, seq(record(cover_stack(0x1021)))) && p.open(0x1021, 662) && !p.came().empty(), "later");
        p.ln.send(h, obex(0xC3, hello(255) + kId));
        CHECK(p.closes(kTheirs, p.ln.cid) && p.ticks(200) && take(1).empty() && take(kCtrl).size() < 60, "refused: left at that");
    }
    /* answers longer than they are, longer than ours may be, and without an end */
    for (int i = 0; i < 4; i++) {
        w      = Wire();
        g_wire = &w;
        sink_init(h);
        Phone p(h);
        CHECK(p.control() && p.looks(4), "asks");
        const Bytes rec = seq(record(cover_stack(0x1021)));
        if (i < 2) {
            const Bytes b = be16((uint32_t)rec.size() + (i == 0 ? 1u : 40u)) + rec + Bytes{ 0 };
            to_host(h, p.sdp, Bytes{ 0x07, p.tx[0], p.tx[1] } + be16((uint32_t)b.size()) + b);
        } else if (i == 2) {
            p.record(rec + Bytes(300 - rec.size(), 0), { 1, 1 });
            CHECK(p.asked(), "goes on");
            p.record(Bytes(300, 0), { 1, 2 });
            CHECK(p.asked(), "goes on");
            p.record(Bytes(63, 0), { 0 });
        } else {
            p.record({}, { 1, 1 });
        }
        CHECK(p.closes(kSdp, p.sdp) && p.ticks(200) && take(1).empty(), "no pictures");
    }
    /* no channel is left for the question: for a moment, for good */
    for (int wait : { 10, 200 }) {
        w      = Wire();
        g_wire = &w;
        sink_init(h);
        Phone p(h);
        CHECK(p.control(), "up");
        uint16_t last = 0;
        for (uint16_t i = 1; i < BTC_L2CAP_MAX_CHANS; i++) last = raw_open(h, 1, (uint16_t)(0x90 + i));
        CHECK(last != 0 && p.ticks(wait) && take(1).empty(), "all of them are taken");
        to_host(h, 1, sig(0x06, 0x36, le16(last) + le16(0x90 + BTC_L2CAP_MAX_CHANS - 1)));
        CHECK(take(1).size() == 1, "one is free");
        CHECK(wait == 200 ? p.ticks(100) && take(1).empty() : p.looks(1), "asked as soon as it can, if it still wants to know");
    }
    { /* silence: three more tries, each given up */
        w      = Wire();
        g_wire = &w;
        sink_init(h);
        Phone p(h);
        CHECK(p.control(), "up");
        int asks = 0;
        for (int i = 0; i < 400; i++) {
            p.ticks(1);
            for (const Bytes &q : take(1)) asks += q[0] == 0x02;
        }
        CHECK(asks == 4 && s_got.nones == 0, "four times");
    }
    { /* the control channel goes: so does the other one */
        w      = Wire();
        g_wire = &w;
        sink_init(h);
        Phone p(h);
        CHECK(p.control() && p.found(4, seq(record(cover_stack(0x1021)))) && p.open(0x1021, 662), "open");
        p.came();
        p.ln.send(h, kAnswer);
        CHECK(p.track("-") == 8 && s_got.nones == 1 && p.came().empty(), "the first track has none");
        CHECK(p.changed("0000001") == 8 && !p.came().empty(), "a picture");
        p.ln.send(h, obex(0x90, hdr(0x48, { 1 })));
        p.came();
        to_host(h, 1, sig(0x06, 0x36, le16(p.ctl) + le16(kCtrl)));
        CHECK(s_got.status == BTC_COVER_ERR_NO_CHANNEL && s_got.ends == 1, "ended");
        const std::vector<Bytes> r = take(1);
        CHECK(r.size() == 2 && r[0][0] == 0x07 && r[1][0] == 0x06, "closed");
        CHECK(p.ticks(100) && take(1).empty(), "and nothing more");
    }
    for (const bool pictures : { true, false }) { /* a sink that does not want pictures, nor says so in its record */
        w      = Wire();
        g_wire = &w;
        sink_init(h);
        h.up.ops.on_cover = pictures ? on_cover : nullptr;
        Phone p(h);
        const uint16_t sdp = raw_open(h, 1, kSdp);
        to_host(h, sdp, { 0x06, 0, 9, 0, 13, 0x35, 3, 0x19, 0x11, 0x0F, 2, 0, 0x35, 3, 0x09, 3, 0x11, 0 });
        const std::vector<Bytes> r = take(kSdp);
        CHECK(r.size() == 1 && holds(r[0], { 0x09, 3, 0x11, 0x09, (uint8_t)(pictures ? 2 : 0), SOFTBR_WITH_BROWSING ? 0x41 : 0x01 }),
              "the controller's features");
        CHECK(pictures || (p.control() && p.ticks(100) && take(1).empty() && features_of(h)[8] == 0), "asks for nothing");
    }
    return 0;
}

/* ---- 3. both of ours ---- */

static int test_both(uint32_t percent, uint32_t seed)
{
    static Host src, snk;
    static Wire w;
    w      = Wire();
    g_wire = &w;
    source_init(src);
    sink_init(snk);
    src.peer = &snk;
    snk.peer = &src;
    set_cover(picture(9000, seed), 1);
    btc_player_track("One", "", "", "", 1, 9, 1000, 0);
    btc_upper_start_initiator(&src.up);
    pump();
    CHECK(src.avrcp && snk.avrcp, "AVRCP is up");
    src.lose_percent = snk.lose_percent = percent;
    src.lose_seed = seed;
    snk.lose_seed = seed + 1000u;
    auto tick = [&] {
        s_now_us += 500000;
        btc_upper_on_tick(&src.up);
        btc_upper_on_tick(&snk.up);
    };
    auto run = [&](int ticks) {
        for (int i = 0; i < ticks; i++) {
            pump();
            tick();
        }
        pump();
    };
    const size_t sizes[] = { 9000, 2, 648, 649, 650, 651, 652, 653, 654, 655, 0, 20000, 1303, 1304, 1305 };
    uint32_t serial = 1;
    for (size_t n : sizes) {
        s_got.data.clear();
        const int nones = s_got.nones;
        if (serial > 1) {
            set_cover(n ? picture(n, seed + serial) : Bytes(), serial);
            btc_player_track("Next", "", "", "", serial, 9, 1000, 0);
        }
        serial++;
        for (int i = 0; i < 400 && (s_got.data != s_jpeg || s_got.open || (n == 0 && s_got.nones == nones)); i++) run(1);
        CHECK(!s_got.wrong && s_got.data == s_jpeg && !s_got.open && (n == 0 || s_got.total == n), "the picture");
        CHECK(n == 0 || s_got.status == 0, "all of it");
        /* another track before the end, now and then */
        if (seed % 3u == 0u) {
            set_cover(picture(5000, serial), 100u + serial);
            btc_player_track("Short", "", "", "", serial, 9, 1000, 0);
            for (uint32_t i = 0; i < 1u + (seed + serial) % 40u && !w.q.empty(); i++) pump(1);
            btc_upper_on_tick(&src.up);
            pump((int)((seed + serial) % 23u));
        }
    }
    CHECK(count_chans(snk, BTC_CHAN_ROLE_COVER) == 1 && count_chans(src, BTC_CHAN_ROLE_COVER) == 1, "one channel");
    /* the player has no track any more, also while a picture comes; then the same one again */
    src.lose_percent = snk.lose_percent = 0;
    run(40);
    for (const bool early : { false, true }) {
        set_cover(picture(20000, seed + serial), serial);
        btc_player_track("Last", "", "", "", serial, 9, 1000, 0);
        serial++;
        const int begins = s_got.begins, nones = s_got.nones;
        for (int i = 0; i < 100000 && !(early ? s_got.begins > begins : s_got.data == s_jpeg && !s_got.open); i++) {
            if (w.q.empty()) tick(); else pump(1);
        }
        CHECK(s_got.open == early, "a picture");
        btc_player_no_track();
        run(4);
        CHECK(!s_got.open && s_got.nones == nones + 1 && !s_got.wrong && s_got.status == 0, "none");
        btc_player_track("Last", "", "", "", 7, 9, 1000, 0);
        run(40);
        CHECK(!s_got.open && s_got.data == s_jpeg && s_got.nones == nones + 1, "and again");
    }
    return 0;
}

static bool s_may;
static int  s_sent;

static int test_pace(void)
{
    static Host h;
    Wire w;
    g_wire = &w;
    source_init(h);
    set_cover(picture(5000, 1), 1);
    h.up.ops.gap_may_send = [](void *) { return s_may; };
    h.up.ops.gap_sent     = [](void *) { s_sent++; };
    raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    uint16_t res = 0;
    Line ln;
    ln.cid = cover_open(h, mtu(662) + rfc(3, 8, 10, 0, 0, 662), &res);
    s_may  = false;
    ln.send(h, obex(0x80, hello(662) + hdr(0x46, kUuid)));
    CHECK(take(kTheirs).empty() && btc_cover_due(&h.up), "the answer waits for a gap in the music");
    btc_cover_resume(&h.up);
    btc_upper_on_tick(&h.up);
    CHECK(take(kTheirs).empty() && btc_cover_due(&h.up), "and waits");
    s_may = true;
    const auto send = h.up.ops.send_l2cap_pdu;
    h.up.ops.send_l2cap_pdu = [](void *, const uint8_t *, uint16_t) { return false; };
    btc_cover_resume(&h.up);
    CHECK(btc_cover_due(&h.up) && s_sent == 0, "there is no room for it");
    h.up.ops.send_l2cap_pdu = send;
    btc_cover_resume(&h.up);
    CHECK(ln.sdus(h).size() == 1 && !btc_cover_due(&h.up) && !ln.bad && s_sent == 1, "and goes");
    return 0;
}

#if SOFTBR_WITH_BROWSING
/* ---- 4. the pictures of items ---- */

static std::map<uint32_t, Bytes> s_pics;
static uint32_t s_pic_room; /* the least room there was */
static uint32_t s_pic_read; /* bytes read */
static bool     s_pic_none; /* asked for number 0, which stands for none */
static bool     s_pic_beyond; /* asked for what is behind its end */

static uint32_t lib_picture(void *, uint32_t number, uint32_t at, uint8_t *to, uint32_t room, btc_picture_t *info)
{
    const auto i = s_pics.find(number);
    s_pic_none |= number == 0u;
    if (i == s_pics.end()) return 0;
    const uint32_t len = (uint32_t)i->second.size(), n = at < len ? std::min(len - at, room) : 0u;
    if (at >= len) {
        s_pic_beyond = true;
        return 0; /* and says nothing about it */
    }
    *info = { len, 200, 200 };
    std::memcpy(to, i->second.data() + at, n);
    s_pic_read += n;
    if (n < len - at) s_pic_room = std::min(s_pic_room, room);
    return n;
}

/* Two lists: the root with a folder and tracks, and a folder that has another picture for each of its tracks */
static uint32_t s_items, s_items_picture;
static btc_library_t items_library(void)
{
    static btc_library_t l;
    l         = btc_library_t{};
    l.name    = "Test player";
    l.count   = [](void *, uint64_t folder) { return folder == BTC_FOLDER_ROOT ? s_items : 0u; };
    l.item    = [](void *, uint64_t, uint32_t i, btc_item_t *o) {
        o->uid     = 100u + i;
        o->folder  = i == 0u;
        o->name    = "An item";
        o->picture = i % 3u == 0u ? 0u : s_items_picture + i; /* some have none */
        return i < s_items;
    };
    l.play    = [](void *, uint64_t) { return true; };
    l.picture = lib_picture;
    l.serial  = 1;
    return l;
}

static int test_item_target(uint16_t their_mtu, uint16_t packet)
{
    static Host h;
    static btc_library_t lib;
    Wire w;
    g_wire = &w;
    source_init(h);
    s_items = 0;
    lib     = items_library();
    h.up.ops.library = &lib;
    set_cover(picture(300, 1), 7);
    raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    uint16_t res = 0;
    Line ln;
    ln.cid = cover_open(h, mtu(their_mtu) + rfc(3, 8, 10, 0, 0, 662), &res);
    std::vector<Bytes> r;
    auto ask = [&](const Bytes &q) {
        ln.send(h, q);
        r = ln.sdus(h);
        return r.size() == 1 && r[0].size() == (size_t)(r[0][1] << 8 | r[0][2]) && r[0].size() <= their_mtu ? r[0] : Bytes{ 0, 0, 0 };
    };
    const Bytes thm = type("x-bt/img-thm"), more = obex(0x83, kSession);
    const size_t room = std::min({ (size_t)their_mtu, (size_t)std::max<uint16_t>(packet, 255), (size_t)662 });
    auto get = [&](const std::string &hd) { return ask(obex(0x83, kSession + thm + handle(hd))); };
    auto whole = [&](const Bytes &first, uint32_t *total) {
        Bytes out;
        for (Bytes a = first;; a = ask(more)) {
            const Bytes part = body(a, total);
            if (part.empty() || (a[0] != 0x90 && a[0] != 0xA0) || (a[0] == 0x90 && a.size() != room)) return Bytes();
            out = out + part;
            if (a[0] == 0xA0) return out;
        }
    };
    char text[8] = "x";
    btc_cover_item_handle(&h.up, 7, text);
    CHECK(text[0] == '\0', "no handle without a session");
    CHECK(ask(obex(0x80, hello(packet) + hdr(0x46, kUuid)))[0] == 0xA0, "a session");
    for (const auto &x : { std::make_pair(7u, "5000007"), std::make_pair(1u, "5000001"), std::make_pair(4999999u, "9999999"),
                           std::make_pair(0u, ""), std::make_pair(5000000u, ""), std::make_pair(0xFFFFFFFFu, "") }) {
        btc_cover_item_handle(&h.up, x.first, text);
        CHECK(std::string(text) == x.second, "its handle");
    }
    s_pics.clear();
    s_pic_room = ~0u;
    uint32_t number = 0;
    for (size_t n : { (size_t)4, room - 12, room - 11, room - 10, 2 * room - 17, 2 * room - 16, 2 * room - 18, (size_t)15000 }) {
        s_pics[++number] = picture(n, (uint32_t)n);
        btc_cover_item_handle(&h.up, number, text);
        uint32_t total = 0;
        CHECK(whole(get(text), &total) == s_pics[number] && total == n, "the whole picture");
        CHECK(ask(more) == obex(0xC0, {}), "there is no more");
    }
    CHECK(s_pic_room >= room - 11, "asked for as much as fits");
    s_pics[4999999] = picture(5, 9);
    uint32_t total = 0;
    CHECK(whole(get("9999999"), &total) == s_pics[4999999], "the last number");
    CHECK(whole(get("0000007"), &total) == s_jpeg && s_jpeg != s_pics[7], "the track's is another one");
    CHECK(get("50000019") == obex(0xC4, {}) && get("500000") == obex(0xC4, {}), "not one of seven digits");
    CHECK(get("5000000") == obex(0xC4, {}) && get("5000099") == obex(0xC4, {}) && !s_pic_none, "there is none");
    set_cover(picture(40, 2), BTC_COVER_SERIALS);
    CHECK(whole(get("4999999"), &total) == s_jpeg, "the last of the tracks' own");
    s_pic_read = 0;
    const std::string xml = "<image-properties version=\"1.0\" handle=\"5000008\"><native encoding=\"JPEG\" pixel=\"200*200\" "
                            "size=\"15000\"/></image-properties>";
    CHECK(whole(ask(obex(0x83, kSession + type("x-bt/img-properties") + handle("5000008"))), &total) == str(xml), "properties");
    CHECK(ask(obex(0x83, kSession + type("x-bt/img-properties") + handle("5000099"))) == obex(0xC4, {}), "of none");
    CHECK(s_pic_read == 0, "nothing of the picture is read for them");
    /* another picture, or none, in the middle; and a library that says too much */
    for (int k = 0; k < 3; k++) {
        s_pics[8] = picture(15000, 15000);
        CHECK(get("5000008")[0] == 0x90 && ask(more)[0] == 0x90, "in the middle");
        if (k == 0) s_pics[8] = picture(15001, 1);
        if (k == 1) s_pics.erase(8);
        if (k == 2) s_pics[8].resize(400);
        CHECK(ask(more) == obex(0xC4, {}) && ask(more) == obex(0xC0, {}), "gone");
    }
    static uint32_t too_many;
    lib.picture = [](void *, uint32_t, uint32_t, uint8_t *, uint32_t space, btc_picture_t *info) {
        *info = { 20000, 200, 200 };
        return too_many == 1u ? space + 1u : 0u;
    };
    for (too_many = 0; too_many < 2; too_many++) CHECK(get("5000001") == obex(0xC4, {}), "more than there is room for, or nothing");
    lib.picture = [](void *, uint32_t, uint32_t, uint8_t *, uint32_t, btc_picture_t *info) {
        *info = { 2, 200, 200 };
        return 3u;
    };
    CHECK(get("5000001") == obex(0xC4, {}), "more than the picture has");
    lib.picture = nullptr;
    btc_cover_item_handle(&h.up, 7, text);
    CHECK(text[0] == '\0' && get("5000001") == obex(0xC4, {}), "a library without pictures");
    h.up.ops.library = nullptr;
    btc_cover_item_handle(&h.up, 7, text);
    CHECK(text[0] == '\0' && get("5000001") == obex(0xC4, {}), "no library");
    return 0;
}

/* The properties in several pieces, when the peer takes only short packets: they are a text of their own length */
static int test_properties_in_pieces(void)
{
    static btc_library_t lib;
    auto xml = [](const char *hd, unsigned w, unsigned len) {
        return "<image-properties version=\"1.0\" handle=\"" + std::string(hd) + "\"><native encoding=\"JPEG\" pixel=\"" + std::to_string(w) +
               "*" + std::to_string(w) + "\" size=\"" + std::to_string(len) + "\"/></image-properties>";
    };
    const std::string big = xml("5000001", 200, 15000);
    for (const uint16_t their : { (uint16_t)48, (uint16_t)(big.size() - 2 + 6) }) {
        static Host h;
        Wire w;
        g_wire = &w;
        source_init(h);
        lib = items_library();
        h.up.ops.library = &lib;
        raw_open(h, 0x0017, kCtrl);
        take(kCtrl);
        uint16_t res = 0;
        Line ln;
        ln.cid = cover_open(h, mtu(their) + rfc(3, 8, 10, 0, 0, 662), &res);
        auto ask = [&](const Bytes &q) {
            ln.send(h, q);
            const std::vector<Bytes> r = ln.sdus(h);
            return r.size() == 1 && r[0].size() <= their ? r[0] : Bytes{ 0, 0, 0 };
        };
        const Bytes more = obex(0x83, kSession);
        auto props = [&](const char *hd) { return ask(obex(0x83, kSession + type("x-bt/img-properties") + handle(hd))); };
        auto whole = [&](Bytes a) {
            std::string out;
            for (;; a = ask(more)) {
                if (a.size() < 7 || (a[0] != 0x90 && a[0] != 0xA0)) return std::string("bad");
                out.append(a.begin() + 6, a.end());
                if (a[0] == 0xA0) return out;
            }
        };
        CHECK(ask(obex(0x80, hello(255) + hdr(0x46, kUuid)))[0] == 0xA0, "a session");
        /* a picture that is shorter than the text about it */
        s_pics.clear();
        s_pics[1] = picture(5, 1);
        s_pics[2] = picture(15000, 2);
        set_cover(picture(4, 1), 9);
        s_pic_beyond = false;
        CHECK(whole(props("5000001")) == xml("5000001", 200, 5) && whole(props("5000002")) == xml("5000002", 200, 15000), "items");
        CHECK(!s_pic_beyond, "never asked for what is behind the end");
        const std::string own = whole(props("0000009"));
        CHECK(own.find("size=\"4\"") != std::string::npos, "the track's");
        /* it gets shorter in between, down to less than what has gone out */
        Bytes a = props("5000002");
        size_t sent = a.size() - 6;
        while (sent + a.size() - 6 < big.size()) {
            a = ask(more);
            sent += a.size() - 6;
        }
        CHECK(a[0] == 0x90 && sent < big.size() && sent + 4 > big.size() - 38, "nearly all of it");
        s_pics[2] = picture(5, 2);
        CHECK(ask(more) == obex(0xC4, {}) && ask(more) == obex(0xC0, {}), "another one: from the start");
        CHECK(whole(props("5000002")) == xml("5000002", 200, 5), "which works");
    }
    return 0;
}

static int test_item_controller(void)
{
    static Host h;
    static Wire w;
    w      = Wire();
    g_wire = &w;
    sink_init(h);
    Phone p(h);
    CHECK(!btc_cover_item(&h.up, 5000008), "no channel yet");
    CHECK(wanted(p), "up to picture 1");
    const Bytes pic = picture(1100, 3), more = obex(0x83, kId), abort = obex(0xFF, kId);
    auto piece = [&](uint8_t code, size_t from, size_t to) {
        p.ln.send(h, obex(code, hdr(code == 0xA0 ? 0x49 : 0x48, Bytes(pic.begin() + (long)from, pic.begin() + (long)to))));
    };
    auto all = [&](Got &g) {
        const int ends = g.ends;
        piece(0x90, 0, 600);
        const bool goes_on = p.came() == more && g.open;
        piece(0xA0, 600, 1100);
        return goes_on && g.ends == ends + 1 && g.status == 0 && g.data == pic;
    };
    /* asked for while the track's comes: after it */
    CHECK(!btc_cover_item(&h.up, 0) && !btc_cover_item(&h.up, 10000001), "no such number");
    CHECK(btc_cover_item(&h.up, 5000008) && !btc_cover_item(&h.up, 5000009) && p.came().empty(), "one at a time");
    CHECK(all(s_track) && p.came() == wants("5000007") && s_item.begins == 0, "then the item's");
    CHECK(all(s_item) && s_item_is == 5000008 && s_track.ends == 1 && p.came().empty(), "all of it");
    /* the first and the last handle there can be */
    CHECK(btc_cover_item(&h.up, 1) && p.came() == wants("0000000") && all(s_item) && s_item_is == 1, "handle 0");
    CHECK(btc_cover_item(&h.up, 10000000) && p.came() == wants("9999999") && all(s_item), "handle 9999999");
    /* another track meanwhile: the item's goes on, the track's follows, before the next item's */
    CHECK(btc_cover_item(&h.up, 21) && p.came() == wants("0000020"), "20");
    piece(0x90, 0, 600);
    CHECK(p.came() == more && p.changed("0000002") == 8 && p.came().empty() && s_item.open, "is not disturbed");
    s_item_over = [&] { (void)btc_cover_item(&h.up, 22); };
    piece(0xA0, 600, 1100);
    CHECK(s_item.data == pic && s_item.status == 0 && p.came() == wants("0000002"), "the track's");
    s_item_over = nullptr;
    CHECK(all(s_track) && p.came() == wants("0000021"), "then the one asked for in the callback");
    p.changed("0000003");
    p.changed("-");
    CHECK(s_track.nones == 0, "in its turn");
    CHECK(all(s_item) && s_item_is == 22 && s_track.nones == 1 && s_track.status == 0 && p.came().empty(), "no picture any more");
    /* refused, bad, silent */
    CHECK(btc_cover_item(&h.up, 31) && p.came() == wants("0000030"), "30");
    p.ln.send(h, obex(0xC4, {}));
    CHECK(s_item.nones == 1 && s_item.status == 0xC4 && s_item_is == 31 && s_track.nones == 1 && p.came().empty(), "not found");
    CHECK(btc_cover_item(&h.up, 32) && p.came() == wants("0000031"), "31");
    piece(0x90, 0, 600);
    CHECK(p.came() == more && s_item.open, "it begins");
    s_item_over = [&] { (void)btc_cover_item(&h.up, 33); };
    p.ln.send(h, Bytes{ 0x90, 0, 8, 0x48, 0, 9, 1, 2 });
    s_item_over = nullptr;
    CHECK(s_item.status == BTC_COVER_ERR_BAD && !s_item.open && p.came() == abort, "a header that is too long");
    CHECK(!btc_cover_item(&h.up, 34), "33 waits");
    p.ln.send(h, obex(0xA0, {}));
    CHECK(p.came() == wants("0000032") && all(s_item) && s_item_is == 33, "after the end of the bad one");
    CHECK(s_item.nones == 1 && !s_item.wrong && !s_track.wrong, "nothing else was told");
    /* the track changes while an item comes that is refused, or breaks off */
    CHECK(btc_cover_item(&h.up, 35) && p.came() == wants("0000034") && p.changed("0000004") == 8, "34");
    p.ln.send(h, obex(0xC4, {}));
    CHECK(s_item.nones == 2 && p.came() == wants("0000004") && all(s_track) && p.came().empty(), "the track's after it");
    CHECK(btc_cover_item(&h.up, 36) && p.came() == wants("0000035"), "35");
    p.ln.send(h, Bytes{ 0x90, 0, 8, 0x48, 0, 9, 1, 2 });
    CHECK(p.came() == abort && s_item.nones == 3, "bad");
    p.ln.send(h, obex(0xA0, {}));
    CHECK(p.changed("0000004") == 8 && p.came().empty(), "the track's is there already");
    /* asked for when the application hears that the track has none */
    s_track_none = [&] { (void)btc_cover_item(&h.up, 37); };
    CHECK(p.changed("-") == 8, "none");
    s_track_none = nullptr;
    CHECK(p.came() == wants("0000036") && p.ticks(2) && p.came().empty() && all(s_item) && s_item_is == 37, "once");
    /* the channel goes: in the middle of one, and while one waits */
    for (int k = 0; k < 2; k++) {
        if (k == 1) {
            CHECK(p.found(20, seq(record(cover_stack(0x1021)))) && p.open(0x1021, 662) && !p.came().empty(), "found again");
            CHECK(!btc_cover_item(&h.up, 41), "not without a session");
            p.ln.send(h, kAnswer);
            CHECK(btc_cover_item(&h.up, 39) && p.came() == wants("0000038") && all(s_item), "nothing is left of the track before");
            CHECK(p.track("0000005") == 8 && p.came() == wants("0000005"), "5");
        }
        const int nones = s_item.nones, ends = s_item.ends;
        CHECK(btc_cover_item(&h.up, 41), "40");
        if (k == 0) {
            p.came();
            piece(0x90, 0, 600);
            p.came();
            CHECK(p.changed("0000006") == 8, "another track");
        }
        s_item_over = [&] { s_item.wrong |= btc_cover_item(&h.up, 42); };
        to_host(h, 1, sig(0x06, 0x35, le16(p.ln.cid) + le16(kTheirs)));
        s_item_over = nullptr;
        take(1);
        take(kTheirs);
        CHECK(s_item.nones == nones + k && s_item.ends == ends + 1 - k && s_item.status == BTC_COVER_ERR_NO_CHANNEL, "told");
        CHECK(!s_item.open && !s_track.open && !s_item.wrong && !btc_cover_item(&h.up, 43), "gone");
    }
    /* the control channel goes, and the other one with it, only later */
    CHECK(p.found(20, seq(record(cover_stack(0x1021)))) && p.open(0x1021, 662) && !p.came().empty(), "found again");
    p.ln.send(h, kAnswer);
    CHECK(p.track("0000007") == 8 && p.came() == wants("0000007") && all(s_track), "7");
    CHECK(btc_cover_item(&h.up, 44) && p.came() == wants("0000043") && p.changed("0000008") == 8, "43");
    {
        const int before = s_item.nones;
        s_item_over = [&] { s_item.wrong |= btc_cover_item(&h.up, 45); };
        to_host(h, 1, sig(0x06, 0x36, le16(p.ctl) + le16(kCtrl)));
        s_item_over = nullptr;
        CHECK(s_item.nones == before + 1 && s_item.status == BTC_COVER_ERR_NO_CHANNEL && !s_item.wrong, "told, and no other taken");
        CHECK(!btc_cover_item(&h.up, 46), "nor now");
        std::vector<Bytes> last = take(1);
        CHECK(last.size() == 2 && last[1][0] == 0x06, "ours to close");
        to_host(h, 1, sig(0x07, last[1][1], le16(kTheirs) + le16(p.ln.cid)));
        CHECK(p.control() && p.found(4, seq(record(cover_stack(0x1021)))) && p.open(0x1021, 662) && !p.came().empty(), "and all again");
        p.ln.send(h, kAnswer);
        CHECK(btc_cover_item(&h.up, 47) && p.came() == wants("0000046") && all(s_item) && s_item_is == 47, "46");
        to_host(h, 1, sig(0x06, 0x35, le16(p.ln.cid) + le16(kTheirs)));
        take(1);
    }
    /* no answer at all */
    CHECK(p.found(20, seq(record(cover_stack(0x1021)))) && p.open(0x1021, 662) && !p.came().empty(), "found again");
    p.ln.send(h, kAnswer);
    CHECK(p.track("-") == 8 && btc_cover_item(&h.up, 51) && p.came() == wants("0000050"), "50");
    const int nones = s_item.nones;
    p.ticks(20);
    CHECK(s_item.nones == nones, "it may take its time");
    p.ticks(1);
    CHECK(s_item.nones == nones + 1 && s_item.status == BTC_COVER_ERR_NO_CHANNEL && s_item_is == 51, "but not for ever");
    btc_upper_reset(&h.up);
    CHECK(s_item.nones == nones + 1 && !s_item.wrong && !s_track.wrong, "told once");
    return 0;
}

/* A list with pictures from our source, and each of them, while tracks come and go */
static std::vector<btc_browse_event_id_t> s_events;
static std::vector<std::pair<uint64_t, uint32_t>> s_listed; /* the UID and the picture */

static int test_items_of_both(uint32_t percent, uint32_t seed)
{
    static Host src, snk;
    static Wire w;
    static btc_library_t lib;
    w      = Wire();
    g_wire = &w;
    source_init(src);
    sink_init(snk);
    s_items         = 14;
    s_items_picture = seed % 2u ? 1u : 4999980u;
    lib             = items_library();
    src.up.ops.library   = &lib;
    snk.up.ops.on_browse = [](void *, const btc_browse_event_t *e) {
        s_events.push_back(e->id);
        if (e->item) s_listed.push_back({ e->item->uid, e->item->picture });
    };
    src.peer = &snk;
    snk.peer = &src;
    set_cover(picture(3000, seed), 1);
    btc_player_track("One", "", "", "", 1, 9, 1000, 0);
    btc_upper_start_initiator(&src.up);
    pump();
    CHECK(src.avrcp && snk.avrcp, "AVRCP is up");
    auto run = [&](const std::function<bool()> &done) {
        for (int i = 0; i < 400 && !done(); i++) {
            pump();
            s_now_us += 500000;
            btc_upper_on_tick(&src.up);
            btc_upper_on_tick(&snk.up);
        }
        pump();
        return done();
    };
    auto browse = [&](btc_browse_op_t op, btc_browse_event_id_t is, uint32_t count = 0) {
        btc_browse_request_t r{};
        r.op    = op;
        r.count = count;
        s_events.clear();
        s_listed.clear();
        return btc_upper_browse(&snk.up, &r) && run([&] { return !s_events.empty() && s_events.back() == is; });
    };
    /* before the pictures' channel is there the items have none */
    CHECK(browse(BTC_BROWSE_OPEN, BTC_BROWSE_EVT_OPENED) && browse(BTC_BROWSE_LIST, BTC_BROWSE_EVT_LISTED, 100), "listed");
    if (!snk.up.cv.connected) CHECK(s_listed.size() == s_items && s_listed[1].second == 0, "no pictures yet");
    CHECK(run([&] { return s_track.data == s_jpeg && !s_track.open; }), "the track's picture");
    src.lose_percent = snk.lose_percent = percent;
    src.lose_seed = seed;
    snk.lose_seed = seed + 1000u;
    CHECK(browse(BTC_BROWSE_LIST, BTC_BROWSE_EVT_LISTED, 100) && s_listed.size() == s_items, "listed with them");
    const auto listed = s_listed;
    s_pics.clear();
    for (uint32_t i = 0; i < s_items; i++) {
        CHECK(listed[i].first == 100u + i, "in order");
        CHECK(listed[i].second == (i % 3u == 0u ? 0u : 5000001u + s_items_picture + i), "its number"); /* the handle, and 1 */
        if (i % 3u != 0u) s_pics[s_items_picture + i] = picture(2u + (seed * 131u + i * 977u) % 5000u, seed + i);
    }
    s_pics.erase(s_items_picture + 5u); /* the application has no longer got this one */
    uint32_t serial = 2;
    for (uint32_t i = 0; i < s_items; i++) {
        if (listed[i].second == 0) continue;
        const int over = s_item.ends + s_item.nones;
        CHECK(btc_cover_item(&snk.up, listed[i].second), "asked for");
        if ((seed + i) % 4u == 0u) {
            pump((int)((seed + i) % 9u));
            set_cover(picture(700u + i, i), serial);
            btc_player_track("Next", "", "", "", serial++, 9, 1000, 0);
        }
        CHECK(run([&] { return s_item.ends + s_item.nones > over; }) && s_item_is == listed[i].second, "answered");
        if (i == 5u) {
            CHECK(s_item.nones == 1 && s_item.status == 0xC4, "there is none any more");
        } else {
            CHECK(s_item.status == 0 && s_item.data == s_pics[s_items_picture + i], "the item's own");
        }
        CHECK(!s_item.wrong && !s_track.wrong, "in good order");
    }
    CHECK(run([&] { return s_track.data == s_jpeg && !s_track.open; }), "and the track that plays has its own");
    CHECK(count_chans(snk, BTC_CHAN_ROLE_COVER) == 1 && count_chans(snk, BTC_CHAN_ROLE_BROWSE) == 1, "two channels");
    return 0;
}
#endif

int main()
{
#if SOFTBR_WITH_BROWSING
    if (test_item_target(662, 662) != 0 || test_item_target(335, 255) != 0 || test_item_target(300, 1000) != 0 ||
        test_properties_in_pieces() != 0 || test_item_controller() != 0) {
        return 1;
    }
    for (uint32_t run = 0; run < 40u; run++) {
        const uint32_t percent = 5u * (run % 4u);
        if (test_items_of_both(percent, run) != 0) {
            std::printf("%u %% lost, seed %u\n", percent, run);
            return 1;
        }
    }
#endif
    if (test_target(662, 662, 662) != 0 || test_target(1000, 662, 65535) != 0 || test_target(335, 100, 255) != 0 ||
        test_target(48, 48, 1000) != 0 || test_target(662, 662, 100) != 0 || test_long_attributes() != 0 || test_controller() != 0 ||
        test_lengths() != 0 || test_late_end() != 0 || test_no_pictures() != 0 || test_pace() != 0 || test_both(0, 1) != 0) {
        return 1;
    }
    for (uint32_t run = 0; run < 60u; run++) {
        const uint32_t percent = 5u * (run % 4u);
        if (test_both(percent, run) != 0) {
            std::printf("%u %% lost, seed %u\n", percent, run);
            return 1;
        }
    }
    std::printf("=== AVRCP cover art ===\n  target, controller, both, lost frames: ALL PASS\n");
    return 0;
}
