/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Host tests of AVRCP browsing (btc_browse.cpp, SOFTBR_WITH_BROWSING):
 *  1. how the channel comes about: features, service record, configuration, who may open it
 *  2. the source's target against a scripted controller, byte by byte
 *  3. the sink's controller against a scripted target
 *  4. a source and a sink of ours: the whole library read, folders, playing, changes, small frames, frames lost
 */
#include <algorithm>
#include <map>
#include "ertm_peer.h"
#include "sink_harness.h"
#include "btc_avrcp.h"
#include "btc_player.h"

Wire *g_wire;

static int64_t s_now_us = 1000000;
extern "C" int64_t esp_timer_get_time(void) { return s_now_us; }

static const uint8_t  kPlays = 0x01;

static Bytes be64(uint64_t v) { return be32((uint32_t)(v >> 32)) + be32((uint32_t)v); }
static Bytes text(const std::string &s) { return Bytes{ 0x00, 0x6A } + be16((uint32_t)s.size()) + str(s); }
static Bytes attr(uint32_t id, const std::string &v) { return be32(id) + text(v); }

/* ---- the library ---- */

struct Item {
    uint64_t    uid;
    bool        folder, playable;
    std::string name, artist, album;
    uint32_t    ms;
};
struct Library {
    std::map<uint64_t, std::vector<Item>> folders;
    std::vector<uint64_t>                 played, added;
    std::vector<std::string>              searched; /* the folder and the text */
    size_t                                room = 1000;
    btc_library_t                         lib{};
};

static void library_init(Library &l)
{
    l = Library();
    l.folders[BTC_FOLDER_ROOT] = { { 100, true, false, "Albums", "", "", 0 },
                                   { 101, true, true, "Everything", "", "", 0 },
                                   { 1, false, true, "One track", "Someone", "", 61000 } };
    for (uint32_t a = 0; a < 5; a++) {
        l.folders[100].push_back({ 200u + a, true, true, "Album " + std::to_string(a), "", "", 0 });
        for (uint32_t t = 0; t < 3u + 20u * a; t++) {
            const Item it = { 0x100000000ull * (a + 1u) + t + 1u, false, true, "Track " + std::to_string(t), "Artist " +
                              std::to_string(a), "Album " + std::to_string(a), t * 1000u };
            l.folders[200u + a].push_back(it);
            l.folders[101].push_back(it);
        }
    }
    l.folders[BTC_FOLDER_NOW_PLAYING] = l.folders[201];
    l.lib.ctx   = &l;
    l.lib.name  = "Test player";
    l.lib.count = [](void *c, uint64_t f) { return (uint32_t) static_cast<Library *>(c)->folders[f].size(); };
    l.lib.item  = [](void *c, uint64_t f, uint32_t i, btc_item_t *o) {
        const std::vector<Item> &v = static_cast<Library *>(c)->folders[f];
        if (i >= v.size()) return false;
        o->uid  = v[i].uid; /* only what there is, as an application would */
        o->name = v[i].name.c_str();
        if (v[i].folder) o->folder = true;
        if (v[i].playable) o->playable = true;
        if (!v[i].artist.empty()) o->artist = v[i].artist.c_str();
        if (!v[i].album.empty()) o->album = v[i].album.c_str();
        if (v[i].ms) o->duration_ms = v[i].ms;
        return true;
    };
    l.lib.play = [](void *c, uint64_t uid) {
        static_cast<Library *>(c)->played.push_back(uid);
        return uid != 1u; /* the one that cannot be played */
    };
    l.lib.serial = 7;
}

/* Search and the playing list: a library may be without them, as it is above. */
static void library_find(Library &l, uint64_t folder, const std::string &text)
{
    const std::vector<Item> in = l.folders[folder];
    std::vector<Item>      &out = l.folders[BTC_FOLDER_RESULTS];
    for (const Item &i : in) {
        const auto have = [&](const Item &o) { return o.uid == i.uid; };
        if (i.name.find(text) != std::string::npos && std::none_of(out.begin(), out.end(), have)) out.push_back(i);
        if (i.folder) library_find(l, i.uid, text);
    }
}
static void library_more(Library &l)
{
    l.lib.search = [](void *c, uint64_t folder, const char *text) {
        Library &b = *static_cast<Library *>(c);
        b.searched.push_back(std::to_string(folder) + " " + text);
        b.folders[BTC_FOLDER_RESULTS].clear();
        library_find(b, folder, text);
        return (uint32_t)b.folders[BTC_FOLDER_RESULTS].size();
    };
    l.lib.add = [](void *c, uint64_t uid) {
        Library &b = *static_cast<Library *>(c);
        if (b.folders[BTC_FOLDER_NOW_PLAYING].size() >= b.room) return false;
        b.added.push_back(uid);
        b.folders[BTC_FOLDER_NOW_PLAYING].push_back({ uid, false, true, "Added " + std::to_string(uid), "", "", 0 });
        return true;
    };
}

/* ---- what a sink is told ---- */

struct Told {
    btc_browse_event_id_t id;
    uint8_t               status;
    uint32_t              value;
    Item                  item;
};
static std::vector<Told> s_told;

static void on_browse(void *, const btc_browse_event_t *e)
{
    Told t = { e->id, e->status, e->value, {} };
    if (e->item) {
        t.item = { e->item->uid, e->item->folder, e->item->playable, e->item->name ? e->item->name : "",
                   e->item->artist ? e->item->artist : "", e->item->album ? e->item->album : "", e->item->duration_ms };
    }
    s_told.push_back(t);
}
static bool same(const Item &a, const Item &b)
{
    return a.uid == b.uid && a.folder == b.folder && a.playable == b.playable && a.name == b.name &&
           a.artist == b.artist && a.album == b.album && a.ms == b.ms;
}
static bool last(btc_browse_event_id_t id, uint8_t status, uint32_t value)
{
    return !s_told.empty() && s_told.back().id == id && s_told.back().status == status && s_told.back().value == value;
}

/* The scripted peer opens the browsing channel, with what it asks for in its configuration. *ours: the number of our
 * request, which then has no answer yet. */
static uint16_t browse_open(Host &h, const Bytes &options, uint16_t *result = nullptr, uint8_t *ours = nullptr)
{
    to_host(h, 1, sig(0x02, 0x51, le16(0x001B) + le16(kTheirs)));
    std::vector<Bytes> r = take(1);
    const uint16_t res = !r.empty() && r[0][0] == 0x03 ? rd_le(r[0], 8) : 0xFFFF;
    if (result) *result = res;
    if (res != 0 || r.size() != 2) return 0;
    const uint16_t our = rd_le(r[0], 4);
    /* its configuration: 662 bytes, enhanced retransmission mode */
    if (r[1][0] != 0x04 || Bytes(r[1].begin() + 4, r[1].end()) !=
                               le16(kTheirs) + le16(0) + Bytes{ 0x01, 0x02 } + le16(662) + rfc(3, 8, 10, 0, 0, 662)) {
        return 0;
    }
    if (ours) {
        *ours = r[1][1];
    } else {
        to_host(h, 1, sig(0x05, r[1][1], le16(our) + le16(0) + le16(0) + rfc(3, 8, 10, 2000, 12000, 662)));
    }
    to_host(h, 1, sig(0x04, 0x52, le16(our) + le16(0) + options));
    return our;
}
static void source_init(Host &h, Library *l)
{
    h = Host();
    host_init(h, BTC_UPPER_SOURCE);
    h.up.ops.player_take = btc_player_take;
    h.up.ops.player_give = btc_player_give;
    h.up.ops.library     = l ? &l->lib : nullptr;
}
static void sink_init(Host &h)
{
    h = Host();
    host_init(h, BTC_UPPER_SINK);
    h.up.ops.on_browse = on_browse;
    s_told.clear();
}

/* ---- 1. the channel ---- */

static uint16_t control_open(Host &h, Wire &w, Library *l)
{
    g_wire = &w;
    source_init(h, l);
    const uint16_t c = raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    return c;
}

/* What both sides ask for, in every order. */
static int test_configuration(Library &l)
{
    static Host h;
    const Bytes good = mtu(335) + rfc(3, 4, 20, 0, 0, 100);
    uint8_t     ours = 0;
    /* a second request before our own is answered: what makes no sense is not kept, and what was agreed is void */
    for (const Bytes &wrong : { rfc(3, 2, 3, 0, 0, 0), rfc(3, 2, 3, 0, 0, 1), rfc(3, 2, 3, 0, 0, 2), rfc(3, 0, 3, 0, 0, 100),
                                rfc(0, 0, 0, 0, 0, 0) }) {
        for (const uint16_t more : { 0, 1 }) { /* 1: another part follows, which never comes */
            Wire w;
            control_open(h, w, &l);
            const uint16_t cid = browse_open(h, good, nullptr, &ours);
            std::vector<Bytes> r = take(1);
            CHECK(cid != 0 && r.size() == 1 && rd_le(r[0], 8) == 0 && !h.up.br.e.open, "agreed");
            to_host(h, 1, sig(0x04, 0x54, le16(cid) + le16(more) + wrong));
            r = take(1);
            CHECK(r.size() == 1 && r[0][0] == 0x05 && rd_le(r[0], 8) == (more ? 0 : 1), "not this");
            to_host(h, 1, sig(0x05, ours, le16(cid) + le16(0) + le16(0) + rfc(3, 8, 10, 2000, 12000, 662)));
            CHECK(h.up.br.e.open == (more != 0), "open with what was agreed, if it was not taken back");
            if (!more) {
                to_host(h, 1, sig(0x04, 0x55, le16(cid) + le16(0) + good));
                r = take(1);
                CHECK(r.size() == 1 && rd_le(r[0], 8) == 0, "agreed again");
            }
            CHECK(h.up.br.e.open && h.up.br.e.cfg.mps == 100 && h.up.br.e.cfg.window == 4 && h.up.br.e.cfg.tries == 20,
                  "with the good values");
        }
    }
    /* a good second one counts; an open channel keeps its own */
    Wire w;
    control_open(h, w, &l);
    uint16_t cid = browse_open(h, good, nullptr, &ours);
    to_host(h, 1, sig(0x04, 0x54, le16(cid) + le16(0) + rfc(3, 5, 6, 0, 0, 200)));
    to_host(h, 1, sig(0x05, ours, le16(cid) + le16(0) + le16(0)));
    CHECK(h.up.br.e.open && h.up.br.e.cfg.mps == 200 && h.up.br.e.cfg.window == 5 && h.up.br.e.cfg.tries == 6, "the later one");
    take(1);
    to_host(h, 1, sig(0x04, 0x55, le16(cid) + le16(0) + rfc(3, 5, 6, 0, 0, 100)));
    std::vector<Bytes> r = take(1);
    CHECK(r.size() == 1 && r[0] == sig(0x05, 0x55, le16(kTheirs) + le16(0) + le16(2)), "no change while it is open");
    to_host(h, 1, sig(0x04, 0x56, le16(cid) + le16(0) + mtu(400) + rfc(3, 5, 6, 0, 0, 200)));
    r = take(1);
    CHECK(r.size() == 1 && rd_le(r[0], 8) == 0 && h.up.br.e.open, "but the same again");

    /* a peer that has to think about ours, or takes less */
    const Bytes less = mtu(400) + rfc(3, 2, 10, 0, 0, 120);
    for (const bool takes : { true, false }) {
        Wire v;
        control_open(h, v, &l);
        cid = browse_open(h, good, nullptr, &ours);
        take(1);
        to_host(h, 1, sig(0x05, ours, le16(cid) + le16(0) + le16(4)));
        CHECK(take(1).empty() && !h.up.br.e.open && count_chans(h, BTC_CHAN_ROLE_BROWSE, BTC_CHAN_CONFIG) == 1, "pending");
        to_host(h, 1, sig(0x05, ours, le16(cid) + le16(0) + le16(1) + less));
        r = take(1);
        CHECK(r.size() == 1 && r[0] == sig(0x04, r[0][1], le16(kTheirs) + le16(0) + mtu(400) + rfc(3, 2, 10, 0, 0, 120)),
              "then that");
        to_host(h, 1, sig(0x05, r[0][1], le16(cid) + le16(0) + le16(takes ? 0 : 1) + less));
        r = take(1);
        CHECK(h.up.br.e.open == takes && r.size() == (takes ? 0u : 1u) && (takes || r[0][0] == 0x06), "once");
        if (!takes) { /* the next channel asks for the usual */
            to_host(h, 1, sig(0x07, r[0][1], le16(kTheirs) + le16(cid)));
            CHECK(browse_open(h, good) != 0 && h.up.br.e.open, "from the start");
        }
    }
    for (const Bytes &silly : { rfc(3, 0, 10, 0, 0, 120), rfc(3, 9, 10, 0, 0, 120), rfc(3, 2, 10, 0, 0, 47),
                                rfc(3, 2, 10, 0, 0, 663), rfc(4, 2, 10, 0, 0, 120), mtu(47), Bytes{ 0x04, 0x09, 3 }, Bytes{},
                                Bytes{ 0x04, 0x08, 3, 2, 10, 0, 0, 0, 0, 120 } }) {
        Wire v;
        control_open(h, v, &l);
        cid = browse_open(h, good, nullptr, &ours);
        take(1);
        to_host(h, 1, sig(0x05, ours, le16(cid) + le16(0) + le16(1) + silly));
        r = take(1);
        CHECK(r.size() == 1 && r[0][0] == 0x06, "nothing we could do");
    }
    {
        Wire v;
        control_open(h, v, &l);
        cid = browse_open(h, good, nullptr, &ours);
        take(1);
        to_host(h, 1, sig(0x05, ours, le16(cid) + le16(0) + le16(2) + less));
        r = take(1);
        CHECK(r.size() == 1 && r[0][0] == 0x06, "a refusal without a way out, whatever else it says");
    }
    /* the end of a channel that the peer does not know any more */
    Wire v;
    control_open(h, v, &l);
    cid = browse_open(h, good);
    to_host(h, cid, { 1, 0, 0, 0 });
    take(1);
    to_host(h, cid, Line().frame(0x8000, { 1 })); /* damaged: made for another channel */
    to_host(h, 1, sig(0x01, 0x66, le16(2) + le16(kTheirs) + le16(cid)));
    CHECK(h.up.br.e.open, "still there");
    Line ln;
    ln.cid = cid;
    to_host(h, cid, ln.frame(0x8000, { 1 }));
    r = take(1);
    CHECK(r.size() == 1 && r[0][0] == 0x06 && count_chans(h, BTC_CHAN_ROLE_BROWSE, BTC_CHAN_WAIT_DISCONN_RSP) == 1, "closed");
    to_host(h, 1, sig(0x01, r[0][1], le16(0)));
    to_host(h, 1, sig(0x01, r[0][1], le16(1) + le16(kTheirs) + le16(cid)));
    to_host(h, 1, sig(0x01, r[0][1], le16(2) + le16(kTheirs + 1) + le16(cid + 1)));
    CHECK(count_chans(h, BTC_CHAN_ROLE_BROWSE, BTC_CHAN_WAIT_DISCONN_RSP) == 1, "another reason, another channel");
    to_host(h, 1, sig(0x01, r[0][1], le16(2) + le16(kTheirs) + le16(cid)));
    CHECK(count_chans(h, BTC_CHAN_ROLE_BROWSE, BTC_CHAN_WAIT_DISCONN_RSP) == 0 && browse_open(h, good) != 0, "a new one");
    return 0;
}

static int test_channel(void)
{
    static Library l;
    static Host    h;
    library_init(l);
    const Bytes no = sig(0x0B, 0x61, le16(2) + le16(0) + Bytes{ 0, 0, 0, 0 });
    const Bytes yes = sig(0x0B, 0x61, le16(2) + le16(0) + Bytes{ 8, 0, 0, 0 });
    const Bytes ask_avrcp = { 0x06, 0, 1, 0, 15, 0x35, 0x03, 0x19, 0x11, 0x0C, 0x02, 0x00, 0x35, 0x05, 0x0A, 0, 0, 0xFF, 0xFF, 0 };
    const Bytes channel = { 0x35, 0x10, 0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x1B,
                            0x35, 0x06, 0x19, 0x00, 0x17, 0x09, 0x01, 0x04 };
    const uint8_t cover = SOFTBR_WITH_COVER_ART; /* then the pictures' channel stands behind it */
    const Bytes browsing = Bytes{ 0x09, 0x00, 0x0D, 0x35, (uint8_t)(cover ? 0x21 : 0x12) } + channel;
    uint16_t res = 0;
    for (const bool with : { false, true }) {
        Wire w;
        g_wire = &w;
        source_init(h, with ? &l : nullptr);
        CHECK(features_of(h) == (with ? yes : no), "the mode is offered with a library only");
        const uint16_t sdp = raw_open(h, 0x0001, 0x0060);
        to_host(h, sdp, ask_avrcp);
        const std::vector<Bytes> r = take(0x0060);
        CHECK(r.size() == 1 && r[0][0] == 0x07 && holds(r[0], browsing) == with &&
                  holds(r[0], { 0x09, 0x03, 0x11, 0x09, cover, (uint8_t)(with ? 0x53 : 0x13) }),
              "the record has the channel and the feature");
        CHECK(browse_open(h, mtu(335) + rfc(3, 8, 10, 0, 0, 335), &res) == 0 && res == 2, "not before AVCTP");
        CHECK(raw_open(h, 0x0017, kCtrl) != 0, "AVCTP");
        take(kCtrl);
        const uint16_t cid = browse_open(h, mtu(335) + rfc(3, 4, 20, 0, 0, 100), &res);
        CHECK((cid != 0) == with && res == (with ? 0 : 2), "then, with a library");
        if (!with) continue;
        const std::vector<Bytes> c = take(1);
        CHECK(c.size() == 1 && c[0] == sig(0x05, 0x52, le16(kTheirs) + le16(0) + le16(0) + rfc(3, 4, 20, 2000, 12000, 100)),
              "its configuration taken, with our timers");
        CHECK(count_chans(h, BTC_CHAN_ROLE_BROWSE) == 1 && h.up.br.e.open && h.up.br.mtu == 335, "open");
        CHECK(browse_open(h, {}, &res) == 0 && res == 4, "one is enough");
        /* the control channel goes, and this one with it */
        const uint16_t ctl = open_cid(h, BTC_CHAN_ROLE_AVCTP);
        to_host(h, 1, sig(0x06, 0x53, le16(ctl) + le16(kCtrl)));
        const std::vector<Bytes> d = take(1);
        CHECK(d.size() == 2 && d[1][0] == 0x06 && rd_le(d[1], 4) == kTheirs && !h.up.br.e.open, "closed with it");
        /* and the next one starts from nothing */
        to_host(h, 1, sig(0x07, d[1][1], le16(kTheirs) + le16(cid)));
        raw_open(h, 0x0017, kCtrl);
        take(kCtrl);
        CHECK(browse_open(h, mtu(335)) != 0, "a new one");
        const std::vector<Bytes> n = take(1);
        CHECK(n.size() == 1 && n[0][0] == 0x05 && rd_le(n[0], 8) == 1 && !h.up.br.e.open, "its configuration is not the old one");
    }

    /* A peer that asks for another mode is told once; the second time the channel goes. */
    for (const Bytes &wrong : { mtu(335), mtu(335) + rfc(0, 0, 0, 0, 0, 0), mtu(335) + rfc(4, 8, 10, 0, 0, 335),
                                mtu(335) + rfc(3, 0, 10, 0, 0, 335), mtu(335) + rfc(3, 64, 10, 0, 0, 335),
                                mtu(335) + rfc(3, 8, 10, 0, 0, 47), Bytes{ 0x04, 0x02, 0x03, 0x08 } }) {
        for (const bool learns : { true, false }) {
            Wire w;
            g_wire = &w;
            source_init(h, &l);
            raw_open(h, 0x0017, kCtrl);
            take(kCtrl);
            const uint16_t cid = browse_open(h, wrong);
            std::vector<Bytes> r = take(1);
            CHECK(cid != 0 && r.size() == 1 &&
                      r[0] == sig(0x05, 0x52, le16(kTheirs) + le16(0) + le16(1) + rfc(3, 8, 10, 2000, 12000, 662)),
                  "not this one, but that");
            CHECK(!h.up.br.e.open, "and nothing is open");
            to_host(h, 1, sig(0x04, 0x54, le16(cid) + le16(0) + (learns ? mtu(335) + rfc(3, 8, 10, 0, 0, 335) : wrong)));
            r = take(1);
            CHECK(r.size() == 1 && r[0][0] == (learns ? 0x05 : 0x06) && h.up.br.e.open == learns, "taken, or closed");
        }
    }
    /* and one that does not take ours */
    Wire w;
    g_wire = &w;
    source_init(h, &l);
    raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    to_host(h, 1, sig(0x02, 0x51, le16(0x001B) + le16(kTheirs)));
    std::vector<Bytes> r = take(1);
    CHECK(r.size() == 2, "a channel");
    to_host(h, 1, sig(0x05, r[1][1], le16(rd_le(r[0], 4)) + le16(0) + le16(1) + rfc(0, 0, 0, 0, 0, 0)));
    r = take(1);
    CHECK(r.size() == 1 && r[0][0] == 0x06, "closed: there is no other mode");

    if (test_configuration(l) != 0) return 1;
    g_wire = &w;

    /* a sink has no library, whatever its owner says */
    sink_init(h);
    h.up.ops.library = &l.lib;
    raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    {
        const uint16_t sdp = raw_open(h, 0x0001, 0x0060);
        to_host(h, sdp, { 0x06, 0, 1, 0, 15, 0x35, 0x03, 0x19, 0x11, 0x0F, 0x02, 0x00, 0x35, 0x05, 0x0A, 0, 0, 0xFF, 0xFF, 0 });
        r = take(0x0060);
        CHECK(r.size() == 1 && r[0][0] == 0x07 && holds(r[0], Bytes{ 0x09, 0x00, 0x0D, 0x35, 0x12 } + channel) &&
                  holds(r[0], Bytes{ 0x09, 0x03, 0x11, 0x09, 0x00, 0x41 }),
              "the controller's record has the channel too");
    }
    Line ln;
    ln.cid = browse_open(h, mtu(335) + rfc(3, 8, 10, 0, 0, 335));
    take(1);
    ln.send(h, { 0x10, 0x11, 0x0E, 0x70, 0, 2, 0, 1 });
    r = ln.sdus(h);
    CHECK(r.size() == 1 && r[0] == Bytes({ 0x12, 0x11, 0x0E, 0xA0, 0, 1, 0 }), "no such command");
    return 0;
}

/* ---- 2. the target ---- */

static uint8_t s_label;
static Bytes   ask(Host &h, Line &ln, uint8_t pdu, const Bytes &params)
{
    s_label = (uint8_t)((s_label + 1) & 15);
    ln.send(h, Bytes{ (uint8_t)(s_label << 4), 0x11, 0x0E, pdu } + be16((uint32_t)params.size()) + params);
    const std::vector<Bytes> r = ln.sdus(h);
    if (r.size() != 1 || r[0].size() < 6 || r[0][0] != ((s_label << 4) | 2) || r[0][1] != 0x11 || r[0][2] != 0x0E ||
        (size_t)((r[0][4] << 8) | r[0][5]) != r[0].size() - 6) {
        return {};
    }
    return Bytes{ r[0][3] } + Bytes(r[0].begin() + 6, r[0].end());
}
#define ASK(pdu, params, want, msg) CHECK(ask(h, ln, pdu, params) == (want), msg)

static Bytes put(const Item &i, uint32_t attrs)
{
    if (i.folder) {
        const Bytes b = be64(i.uid) + Bytes{ 0, (uint8_t)(i.playable ? 1 : 0) } + text(i.name);
        return Bytes{ 2 } + be16((uint32_t)b.size()) + b;
    }
    Bytes   a;
    uint8_t n = 0;
    const std::string ms = i.ms ? std::to_string(i.ms) : "";
    const std::pair<uint32_t, const std::string *> all[] = { { 1, &i.name }, { 2, &i.artist }, { 3, &i.album }, { 7, &ms } };
    for (const auto &x : all) {
        if ((attrs & (1u << x.first)) && !x.second->empty()) {
            a = a + attr(x.first, *x.second);
            n++;
        }
    }
    const Bytes b = be64(i.uid) + Bytes{ 0 } + text(i.name) + Bytes{ n } + a;
    return Bytes{ 3 } + be16((uint32_t)b.size()) + b;
}
static Bytes list(uint8_t scope, uint32_t from, uint32_t to, const Bytes &attrs) { return Bytes{ scope } + be32(from) + be32(to) + attrs; }

static int test_target(uint16_t their_mtu, uint16_t their_mps)
{
    static Library l;
    static Host    h;
    Wire w;
    g_wire = &w;
    library_init(l);
    source_init(h, &l);
    btc_player_no_track();
    btc_player_status(kPlays, 0);
    const uint16_t ctl = raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    Line ln;
    ln.mps = 662;
    ln.cid = browse_open(h, mtu(their_mtu) + rfc(3, 63, 10, 0, 0, their_mps));
    take(1);
    CHECK(ln.cid != 0, "open");
    const Bytes none = { 0xFF }, all = { 0 };
    const Bytes player = be16(1) + Bytes{ 1 } + be32(0) + Bytes{ 1, 0, 0, 0, 0, 0, 0xB7, 0x01, 0x4C, 0x0A, 0, 0, 0, 0, 0, 0, 0 } +
                         text("Test player");
    ASK(0x71, list(0, 0, 9, none), (Bytes{ 0x71, 4 } + be16(7) + be16(1) + Bytes{ 1 } + be16((uint32_t)player.size()) + player),
        "one player");
    ASK(0x71, list(0, 1, 9, none), (Bytes{ 0x71, 0x0B }), "and no second");
    ASK(0x70, be16(2), (Bytes{ 0x70, 0x11 }), "not that one");
    ASK(0x70, Bytes{ 0 }, (Bytes{ 0x70, 0x01 }), "cut short");
    ASK(0x70, be16(1), (Bytes{ 0x70, 4 } + be16(7) + be32(3) + be16(0x6A) + Bytes{ 0 }), "ours, at its root");
    ASK(0x75, Bytes{ 0 }, (Bytes{ 0x75, 4 } + be16(7) + be32(1)), "one player");
    ASK(0x75, Bytes{ 1 }, (Bytes{ 0x75, 4 } + be16(7) + be32(3)), "three items");
    ASK(0x75, Bytes{ 3 }, (Bytes{ 0x75, 4 } + be16(7) + be32(23)), "playing");
    ASK(0x75, Bytes{ 2 }, (Bytes{ 0x75, 0x0A }), "no search");
    ASK(0x75, Bytes{}, (Bytes{ 0x75, 0x01 }), "of what?");
    const std::vector<Item> &root = l.folders[BTC_FOLDER_ROOT];
    ASK(0x71, list(1, 0, 9, none), (Bytes{ 0x71, 4 } + be16(7) + be16(3) + put(root[0], 0) + put(root[1], 0) + put(root[2], 0)),
        "the root, without attributes");
    ASK(0x71, list(1, 2, 2, all), (Bytes{ 0x71, 4 } + be16(7) + be16(1) + put(root[2], 0xFF)), "its last with all of them");
    ASK(0x71, list(1, 2, 2, Bytes{ 2 } + be32(7) + be32(99)), (Bytes{ 0x71, 4 } + be16(7) + be16(1) + put(root[2], 1u << 7)), "with one");
    ASK(0x71, list(1, 2, 2, Bytes{ 2 } + be32(7)), (Bytes{ 0x71, 0x01 }), "a list cut short");
    ASK(0x71, list(1, 2, 2, Bytes{ 1, 0, 0, 0 }), (Bytes{ 0x71, 0x01 }), "by one");
    ASK(0x71, list(1, 2, 1, none), (Bytes{ 0x71, 0x0B }), "backwards");
    ASK(0x71, list(1, 3, 3, none), (Bytes{ 0x71, 0x0B }), "behind the end");
    ASK(0x71, list(2, 0, 3, none), (Bytes{ 0x71, 0x0A }), "no search");
    ASK(0x71, list(9, 0, 3, none), (Bytes{ 0x71, 0x0A }), "no such scope");
    ASK(0x71, Bytes{ 1 }, (Bytes{ 0x71, 0x01 }), "cut short");
    ASK(0x72, be16(6) + Bytes{ 1 } + be64(100), (Bytes{ 0x72, 0x05 }), "an older library");
    ASK(0x72, be16(7) + Bytes{ 0 } + be64(0), (Bytes{ 0x72, 0x09 }), "nothing above the root");
    ASK(0x72, be16(7) + Bytes{ 1 } + be64(200), (Bytes{ 0x72, 0x09 }), "not in here");
    ASK(0x72, be16(7) + Bytes{ 1 } + be64(1), (Bytes{ 0x72, 0x08 }), "a track");
    ASK(0x72, be16(7) + Bytes{ 2 } + be64(100), (Bytes{ 0x72, 0x07 }), "neither up nor down");
    ASK(0x72, be16(7) + Bytes{ 1 }, (Bytes{ 0x72, 0x01 }), "cut short");
    ASK(0x72, be16(7) + Bytes{ 1 } + be64(100), (Bytes{ 0x72, 4 } + be32(5)), "the albums");
    ASK(0x72, be16(7) + Bytes{ 1 } + be64(204), (Bytes{ 0x72, 4 } + be32(83)), "the last");
    ASK(0x73, Bytes{ 1 } + be64(0x500000003ull) + be16(7) + all,
        (Bytes{ 0x73, 4, 4 } + attr(1, "Track 2") + attr(2, "Artist 4") + attr(3, "Album 4") + attr(7, "2000")), "a track's attributes");
    ASK(0x73, Bytes{ 1 } + be64(0x500000003ull) + be16(7) + Bytes{ 1 } + be32(3), (Bytes{ 0x73, 4, 1 } + attr(3, "Album 4")), "one");
    ASK(0x73, Bytes{ 1 } + be64(0x500000003ull) + be16(6) + all, (Bytes{ 0x73, 0x05 }), "an older library");
    ASK(0x73, Bytes{ 1 } + be64(1) + be16(7) + all, (Bytes{ 0x73, 0x09 }), "not in here");
    ASK(0x73, Bytes{ 0 } + be64(1) + be16(7) + all, (Bytes{ 0x73, 0x0A }), "a player has none");
    ASK(0x73, Bytes{ 1 } + be64(1) + be16(7) + none, (Bytes{ 0x73, 0x01 }), "none at all");
    ASK(0x73, Bytes{ 3 } + be64(0x200000001ull) + be16(7) + Bytes{ 1 } + be32(1), (Bytes{ 0x73, 4, 1 } + attr(1, "Track 0")),
        "of the list that plays");
    ASK(0x80, be16(0x6A) + text("x"), (Bytes{ 0x80, 0x0F }), "no search");
    ASK(0x33, Bytes{}, (Bytes{ 0xA0, 0x00 }), "no such command");

    /* The album in as many answers as it takes: every item once, as many in each as fit */
    const std::vector<Item> &album = l.folders[204];
    uint32_t at = 0, answers = 0;
    while (at < album.size()) {
        const Bytes a = ask(h, ln, 0x71, list(1, at, 1000, all));
        CHECK(a.size() > 6 && a[1] == 4 && a.size() + 5 <= std::min<size_t>(their_mtu, 662), "fits");
        const uint32_t n = (uint32_t)((a[4] << 8) | a[5]);
        Bytes want = Bytes{ 0x71, 4 } + be16(7) + be16(n);
        CHECK(n > 0 && at + n <= album.size(), "some");
        for (uint32_t i = 0; i < n; i++) want = want + put(album[at + i], 0xFF);
        CHECK(a == want, "these");
        at += n;
        answers++;
        CHECK(at == album.size() || a.size() + 5 + put(album[at], 0xFF).size() > std::min<size_t>(their_mtu, 662), "no room for another");
    }
    CHECK(answers > 5, "in several");

    /* Texts that are too long are cut at a character; an attribute that finds no room is left out, the item is not */
    std::string wide;
    for (int i = 0; i < 100; i++) wide += "\xC3\xA9";
    l.folders[204] = { { 9, false, true, wide, std::string(300, 'a'), std::string(300, 'b'), 5 } };
    const Item cut = { 9, false, true, wide.substr(0, 126), std::string(127, 'a'), their_mtu < 500 ? "" : std::string(127, 'b'), 5 };
    const Bytes a = ask(h, ln, 0x71, list(1, 0, 0, Bytes{ 3 } + be32(2) + be32(3) + be32(7)));
    CHECK((a == Bytes{ 0x71, 4 } + be16(7) + be16(1) + put(cut, (1u << 2) | (1u << 3) | (1u << 7))), "cut, and what fits");

    /* An answer as long as the MTU allows, and one that is a byte longer */
    for (const uint32_t more : { 0u, 1u }) {
        const size_t room = std::min<size_t>(their_mtu, 662);
        l.folders[204].clear();
        size_t used = 6u + 5u;
        for (uint64_t id = 20; used < room; id++) {
            const size_t left = room - used, whole = 3u + 8u + 1u + 4u + 1u; /* without a name */
            const size_t name = left > whole * 2u + 100u ? 100u : left > whole + 127u ? left - whole * 2u : left - whole + more;
            l.folders[204].push_back({ id, false, true, std::string(name, 'n'), "", "", 0 });
            used += whole + name;
        }
        const std::vector<Item> &v = l.folders[204];
        const size_t fits = v.size() - more;
        Bytes want = Bytes{ 0x71, 4 } + be16(7) + be16((uint32_t)fits);
        for (size_t i = 0; i < fits; i++) want = want + put(v[i], 0);
        CHECK(used == room + more && ask(h, ln, 0x71, list(1, 0, 99, none)) == want, "to the last byte");
    }
    /* an item without a number is none, and ends the list */
    l.folders[204] = { { 9, false, true, "a", "", "", 0 }, { 0, false, true, "b", "", "", 0 }, { 11, false, true, "c", "", "", 0 } };
    ASK(0x71, list(1, 0, 9, none), (Bytes{ 0x71, 4 } + be16(7) + be16(1) + put(l.folders[204][0], 0)), "up to there");
    ASK(0x71, list(1, 1, 9, none), (Bytes{ 0x71, 0x03 }), "and from there on nothing");

    /* the control channel: players and items */
    auto control = [&](uint8_t pdu, const Bytes &p) {
        s_label = (uint8_t)((s_label + 1) & 15);
        to_host(h, ctl, vendor((uint8_t)(s_label << 4), 0x00, pdu, p));
        const std::vector<Bytes> r = take(kCtrl);
        return r.size() == 1 && r[0].size() == 14 && r[0][9] == pdu ? Bytes{ r[0][3], r[0][13] } : Bytes();
    };
    CHECK(control(0x60, be16(1)) == Bytes({ 0x09, 4 }) && control(0x60, be16(3)) == Bytes({ 0x0A, 0x11 }) &&
              control(0x60, Bytes{ 1 }) == Bytes({ 0x0A, 0x01 }),
          "SetAddressedPlayer");
    CHECK(control(0x74, Bytes{ 1 } + be64(9) + be16(7)) == Bytes({ 0x09, 4 }) && l.played == std::vector<uint64_t>{ 9 }, "PlayItem");
    CHECK(control(0x74, Bytes{ 3 } + be64(0x200000002ull) + be16(7)) == Bytes({ 0x09, 4 }) && l.played.back() == 0x200000002ull,
          "from the list that plays");
    CHECK(control(0x74, Bytes{ 1 } + be64(9) + be16(8)) == Bytes({ 0x0A, 0x05 }), "another library");
    CHECK(control(0x74, Bytes{ 1 } + be64(10) + be16(7)) == Bytes({ 0x0A, 0x09 }), "not in here");
    CHECK(control(0x74, Bytes{ 0 } + be64(9) + be16(7)) == Bytes({ 0x0A, 0x0A }), "of the players?");
    CHECK(control(0x74, Bytes{ 1 } + be64(9)) == Bytes({ 0x0A, 0x01 }), "cut short");
    CHECK(control(0x90, Bytes{ 1 } + be64(9) + be16(7)) == Bytes({ 0x0A, 0x00 }), "adding to the list: not here");
    CHECK(l.played.size() == 2, "nothing else was played");
    ASK(0x70, be16(1), (Bytes{ 0x70, 4 } + be16(7) + be32(3) + be16(0x6A) + Bytes{ 0 }), "back at the root");
    CHECK(control(0x74, Bytes{ 1 } + be64(100) + be16(7)) == Bytes({ 0x0A, 0x0C }), "a folder that cannot be played");
    CHECK(control(0x74, Bytes{ 1 } + be64(101) + be16(7)) == Bytes({ 0x09, 4 }), "one that can");
    CHECK(control(0x74, Bytes{ 1 } + be64(1) + be16(7)) == Bytes({ 0x0A, 0x03 }), "the player says no");

    /* events */
    auto reg = [&](uint8_t ev) {
        s_label = (uint8_t)((s_label + 1) & 15);
        to_host(h, ctl, vendor((uint8_t)(s_label << 4), 0x03, 0x31, Bytes{ ev } + be32(0)));
        const std::vector<Bytes> r = take(kCtrl);
        return r.size() == 1 && r[0][3] == 0x0F ? Bytes(r[0].begin() + 13, r[0].end()) : Bytes();
    };
    to_host(h, ctl, vendor(0x00, 0x01, 0x10, { 3 }));
    const std::vector<Bytes> caps = take(kCtrl);
    CHECK(caps.size() == 1 && holds(caps[0], { 9, 10, 11, 12 }), "its events");
    CHECK(reg(9) == Bytes{ 9 } && reg(10) == Bytes{ 10 } && reg(11) == Bytes{ 11 } + be16(1) + be16(7) && reg(12) == Bytes{ 12 } + be16(7),
          "as they are now");
    l.folders[BTC_FOLDER_ROOT].pop_back();
    l.lib.serial = 8;
    btc_upper_on_tick(&h.up);
    std::vector<Bytes> r = take(kCtrl);
    std::sort(r.begin(), r.end(), [](const Bytes &x, const Bytes &y) { return x[13] < y[13]; });
    CHECK(r.size() == 2 && r[0][3] == 0x0D && r[0][13] == 9 && r[1][3] == 0x0D && Bytes(r[1].begin() + 13, r[1].end()) == Bytes{ 12 } + be16(8),
          "another library: told once");
    btc_upper_on_tick(&h.up);
    CHECK(take(kCtrl).empty(), "once");
    ASK(0x75, Bytes{ 1 }, (Bytes{ 0x75, 4 } + be16(8) + be32(2)), "and it is another one");
    btc_player_track("Track 1", nullptr, nullptr, nullptr, 0, 0, 0, 0x200000002ull);
    CHECK(reg(2) == Bytes{ 2 } + be64(0x200000002ull), "the track that plays has its number");

    /* what is no browsing command */
    ln.send(h, { 0x30, 0x12, 0x34, 0x70, 0, 0 });
    r = ln.sdus(h);
    CHECK(r.size() == 1 && r[0] == Bytes({ 0x33, 0x12, 0x34 }), "another profile");
    ln.send(h, { 0x30, 0x11 });
    ln.send(h, { 0x34, 0x11, 0x0E, 0x70, 0, 2, 0, 1 }); /* a fragment */
    ln.send(h, { 0x32, 0x11, 0x0E, 0x70, 0, 2, 0, 1 }); /* an answer to nothing */
    ln.send(h, { 0x30, 0x11, 0x0E, 0x70 });
    CHECK(ln.sdus(h).empty() && h.up.br.e.open, "passed over");
    ASK(0x70, Bytes{}, (Bytes{ 0x70, 0x01 }), "goes on");
    ln.send(h, { 0x30, 0x11, 0x0E, 0x70, 0, 200, 0, 1 });
    r = ln.sdus(h);
    CHECK(r.size() == 1 && r[0] == Bytes({ 0x32, 0x11, 0x0E, 0x70, 0, 1, 1 }), "longer than it is");

    /* folders within folders, to the last that fits */
    l.folders[BTC_FOLDER_ROOT] = { { 300, true, false, "0", "", "", 0 } };
    for (uint32_t i = 0; i < BTC_BROWSE_DEPTH; i++) l.folders[300 + i] = { { 301u + i, true, false, "x", "", "", 0 } };
    for (uint32_t i = 0; i < BTC_BROWSE_DEPTH; i++) {
        ASK(0x72, be16(8) + Bytes{ 1 } + be64(300 + i), (Bytes{ 0x72, 4 } + be32(1)), "down");
    }
    ASK(0x72, be16(8) + Bytes{ 1 } + be64(300 + BTC_BROWSE_DEPTH), (Bytes{ 0x72, 0x03 }), "no deeper");
    for (uint32_t i = 0; i < BTC_BROWSE_DEPTH; i++) {
        ASK(0x72, be16(8) + Bytes{ 0 } + be64(0), (Bytes{ 0x72, 4 } + be32(1)), "up");
    }
    ASK(0x72, be16(8) + Bytes{ 0 } + be64(0), (Bytes{ 0x72, 0x09 }), "at the root");
    CHECK(!ln.bad, "every frame as it should be");

    /* a peer that breaks the rules of the mode */
    to_host(h, ln.cid, ln.frame((uint16_t)(0x8000 | (ln.tx << 1)), { 1, 2, 3 })); /* the end of nothing */
    r = take(1);
    CHECK(r.size() == 1 && r[0][0] == 0x06 && !h.up.br.e.open, "closed");
    return 0;
}

/* ---- 2b. search and the playing list ---- */

static int test_target_search(void)
{
    static Library l;
    static Host    h;
    Wire w;
    g_wire = &w;
    library_init(l);
    library_more(l);
    l.lib.list = 5;
    source_init(h, &l);
    btc_player_no_track();
    const uint16_t ctl = raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    Line ln;
    ln.mps = 662;
    ln.cid = browse_open(h, mtu(662) + rfc(3, 63, 10, 0, 0, 662));
    take(1);
    CHECK(ln.cid != 0, "open");
    const Bytes none = { 0xFF }, all = { 0 };
    auto control = [&](uint8_t pdu, const Bytes &p) {
        s_label = (uint8_t)((s_label + 1) & 15);
        to_host(h, ctl, vendor((uint8_t)(s_label << 4), 0x00, pdu, p));
        const std::vector<Bytes> r = take(kCtrl);
        return r.size() == 1 && r[0].size() == 14 && r[0][9] == pdu ? Bytes{ r[0][3], r[0][13] } : Bytes();
    };
    auto can = [&]() { /* octet 7 of what the player can do */
        const Bytes a = ask(h, ln, 0x71, list(0, 0, 0, none));
        return a.size() > 9 + 8 + 7 ? a[9 + 8 + 7] : 0;
    };
    const auto search = l.lib.search;
    const auto add    = l.lib.add;
    CHECK(can() == 0x7C, "both");
    l.lib.search = nullptr;
    CHECK(can() == 0x6C, "only adding");
    ASK(0x80, text("x"), (Bytes{ 0x80, 0x0F }), "no search");
    ASK(0x75, Bytes{ 2 }, (Bytes{ 0x75, 0x0A }), "so there is no such list");
    l.lib.search = search;
    l.lib.add    = nullptr;
    CHECK(can() == 0x5C && control(0x90, Bytes{ 1 } + be64(1) + be16(7)) == Bytes({ 0x0A, 0x00 }), "only a search");
    const std::vector<Item> now = l.folders[BTC_FOLDER_NOW_PLAYING];
    auto has_list = [&]() { /* octet 8: the playing list */
        const Bytes a = ask(h, ln, 0x71, list(0, 0, 0, none));
        return a.size() > 9 + 8 + 8 && (a[9 + 8 + 8] & 0x02) != 0;
    };
    CHECK(has_list(), "it has a playing list");
    l.folders[BTC_FOLDER_NOW_PLAYING].clear();
    CHECK(!has_list(), "none, and nothing can be put there");
    l.lib.add = add;
    CHECK(has_list(), "an empty one that takes items");
    l.folders[BTC_FOLDER_NOW_PLAYING] = now;

    /* before the first one */
    const Bytes gone[3] = { { 0x71, 0x14 }, { 0x75, 0x14 }, { 0x73, 0x14 } };
    const Bytes one = Bytes{ 2 } + be64(0x100000002ull) + be16(7);
    auto results = [&](bool there) { /* all four ways to ask for them */
        const size_t played = l.played.size();
        const Bytes a = ask(h, ln, 0x71, list(2, 0, 0, none)), b = ask(h, ln, 0x75, { 2 }), c = ask(h, ln, 0x73, one + all),
                    d = control(0x74, one);
        return there ? a[1] == 4 && b[1] == 4 && c[1] == 4 && d == Bytes({ 0x09, 4 }) && l.played.size() == played + 1
                     : a == gone[0] && b == gone[1] && c == gone[2] && d == Bytes({ 0x0A, 0x14 }) && l.played.size() == played;
    };
    CHECK(results(false), "nothing was searched");
    for (const Bytes &bad : { Bytes{}, be16(0x6A), be16(0x6A) + be16(0), be16(0x6A) + be16(2) + str("x"), be16(4) + be16(1) + str("x"),
                              be16(0x6A) + Bytes{ 0 } }) {
        ASK(0x80, bad, (Bytes{ 0x80, 0x01 }), "for what?");
    }
    ASK(0x80, (be16(0x6A) + be16(3) + Bytes{ 0, 'a', 'b' }), (Bytes{ 0x80, 0x01 }), "it ends before it begins");
    ASK(0x80, text(std::string(130, '\x80')), (Bytes{ 0x80, 0x01 }), "nothing left when it is cut");
    CHECK(l.searched.empty() && results(false), "the library was not asked");

    /* what it finds is a list like the others */
    ASK(0x80, text("Track 1"), (Bytes{ 0x80, 4 } + be16(7) + be32(1 + 11 + 11 + 11 + 11)), "in all of it");
    CHECK(l.searched == std::vector<std::string>{ "0 Track 1" } && results(true), "from the root down");
    const std::vector<Item> found = l.folders[BTC_FOLDER_RESULTS];
    ASK(0x75, Bytes{ 2 }, (Bytes{ 0x75, 4 } + be16(7) + be32(45)), "as many as it said");
    ASK(0x71, list(2, 1, 2, all), (Bytes{ 0x71, 4 } + be16(7) + be16(2) + put(found[1], 0xFF) + put(found[2], 0xFF)), "some of them");
    ASK(0x71, list(2, 45, 50, none), (Bytes{ 0x71, 0x0B }), "behind the end");
    ASK(0x73, one + all, (Bytes{ 0x73, 4, 4 } + attr(1, "Track 1") + attr(2, "Artist 0") + attr(3, "Album 0") + attr(7, "1000")), "one of them");
    ASK(0x73, Bytes{ 2 } + be64(0x100000001ull) + be16(7) + all, (Bytes{ 0x73, 0x09 }), "not one of them");
    ASK(0x73, Bytes{ 2 } + be64(0x100000002ull) + be16(6) + all, (Bytes{ 0x73, 0x05 }), "an older library");
    ASK(0x80, be16(3) + be16(5) + str("Album"), (Bytes{ 0x80, 4 } + be16(7) + be32(6)), "ASCII is UTF-8 as well");
    ASK(0x80, text("nowhere"), (Bytes{ 0x80, 4 } + be16(7) + be32(0)), "nothing");
    ASK(0x71, list(2, 0, 9, none), (Bytes{ 0x71, 0x0B }), "an empty list, not a missing one");
    ASK(0x75, Bytes{ 2 }, (Bytes{ 0x75, 4 } + be16(7) + be32(0)), "of none");

    /* how long it counts */
    ASK(0x80, text("Track 1"), (Bytes{ 0x80, 4 } + be16(7) + be32(45)), "again");
    ASK(0x72, be16(7) + Bytes{ 1 } + be64(999), (Bytes{ 0x72, 0x09 }), "no such folder");
    ASK(0x70, be16(2), (Bytes{ 0x70, 0x11 }), "no such player");
    CHECK(results(true), "still there");
    ASK(0x72, be16(7) + Bytes{ 1 } + be64(100), (Bytes{ 0x72, 4 } + be32(5)), "another folder");
    CHECK(results(false), "whose results are none yet");
    ASK(0x80, text("Album 3"), (Bytes{ 0x80, 4 } + be16(7) + be32(1)), "in there");
    CHECK(l.searched.back() == "100 Album 3", "the folder it is in");
    ASK(0x72, be16(7) + Bytes{ 0 } + be64(0), (Bytes{ 0x72, 4 } + be32(3)), "up");
    ASK(0x71, list(2, 0, 9, none), gone[0], "not of this folder");
    ASK(0x80, text("Track 1"), (Bytes{ 0x80, 4 } + be16(7) + be32(45)), "again");
    ASK(0x70, be16(1), (Bytes{ 0x70, 4 } + be16(7) + be32(3) + be16(0x6A) + Bytes{ 0 }), "the player again");
    CHECK(results(false), "from the start");
    ASK(0x80, text("Track 1"), (Bytes{ 0x80, 4 } + be16(7) + be32(45)), "again");

    /* a text that is too long is cut at a character */
    std::string wide = "x";
    for (int i = 0; i < 90; i++) wide += "\xC3\xA9";
    ASK(0x80, text(wide), (Bytes{ 0x80, 4 } + be16(7) + be32(0)), "cut");
    CHECK(l.searched.back() == "0 " + wide.substr(0, 127), "to 127 bytes");
    ASK(0x80, text(wide.substr(1)), (Bytes{ 0x80, 4 } + be16(7) + be32(0)), "cut");
    CHECK(l.searched.back() == "0 " + wide.substr(1, 126), "or the character before");

    /* the playing list */
    ASK(0x80, text("Track 1"), (Bytes{ 0x80, 4 } + be16(7) + be32(45)), "again");
    l.played.clear();
    const size_t had = l.folders[BTC_FOLDER_NOW_PLAYING].size();
    CHECK(control(0x90, one) == Bytes({ 0x09, 4 }) && control(0x90, Bytes{ 1 } + be64(1) + be16(7)) == Bytes({ 0x09, 4 }) &&
              control(0x90, Bytes{ 1 } + be64(101) + be16(7)) == Bytes({ 0x09, 4 }) &&
              control(0x90, Bytes{ 3 } + be64(0x200000001ull) + be16(7)) == Bytes({ 0x09, 4 }),
          "one that was found, one of the folder, a whole folder, one that is in it already");
    CHECK(l.added == std::vector<uint64_t>({ 0x100000002ull, 1, 101, 0x200000001ull }) && l.played.empty() &&
              l.folders[BTC_FOLDER_NOW_PLAYING].size() == had + 4,
          "added, not played");
    CHECK(control(0x90, Bytes{ 1 } + be64(100) + be16(7)) == Bytes({ 0x0A, 0x0C }) &&
              control(0x90, Bytes{ 1 } + be64(77) + be16(7)) == Bytes({ 0x0A, 0x09 }) &&
              control(0x90, Bytes{ 1 } + be64(1) + be16(6)) == Bytes({ 0x0A, 0x05 }) &&
              control(0x90, Bytes{ 0 } + be64(1) + be16(7)) == Bytes({ 0x0A, 0x0A }) &&
              control(0x90, Bytes{ 1 } + be64(1) + Bytes{ 0 }) == Bytes({ 0x0A, 0x01 }),
          "a folder that cannot be played, no such item, an older library, no such list, cut short");
    l.room = had + 4;
    CHECK(control(0x90, one) == Bytes({ 0x0A, 0x0E }) && l.added.size() == 4, "full");

    /* another playing list: the numbers of items stay */
    auto reg = [&](uint8_t ev) {
        s_label = (uint8_t)((s_label + 1) & 15);
        to_host(h, ctl, vendor((uint8_t)(s_label << 4), 0x03, 0x31, Bytes{ ev } + be32(0)));
        const std::vector<Bytes> r = take(kCtrl);
        return r.size() == 1 && r[0][3] == 0x0F;
    };
    auto told = [&]() { /* at a tick; without the source's own questions */
        btc_upper_on_tick(&h.up);
        Bytes e;
        for (const Bytes &x : take(kCtrl)) {
            if (x[3] == 0x0D) e.push_back(x[13]);
        }
        std::sort(e.begin(), e.end());
        return e;
    };
    CHECK(reg(9) && reg(12) && told().empty(), "nothing has changed since the start");
    l.lib.list++;
    CHECK(told() == Bytes{ 9 } && results(true), "told, and what was found is still there");
    CHECK(told().empty() && reg(9) && told().empty(), "once, also for one that asks again");
    l.lib.serial = 8;
    CHECK(told() == Bytes({ 9, 12 }), "the library: both");
    ASK(0x71, list(2, 0, 9, none), gone[0], "and nothing is found in it yet");
    ASK(0x80, text("Track 1"), (Bytes{ 0x80, 4 } + be16(8) + be32(45)), "again");
    to_host(h, 1, sig(0x06, 0x57, le16(ln.cid) + le16(kTheirs)));
    take(1);
    CHECK(!h.up.br.e.open, "closed");
    ln.cid = browse_open(h, mtu(662) + rfc(3, 63, 10, 0, 0, 662));
    ln.tx = ln.rx = 0;
    take(1);
    CHECK(ln.cid != 0, "and opened again");
    ASK(0x71, list(2, 0, 9, none), gone[0], "from the start");
    CHECK(!ln.bad, "every frame as it should be");
    return 0;
}

/* ---- 3. the controller ---- */

static bool request(Host &h, btc_browse_op_t op, uint32_t first = 0, uint32_t count = 0, uint64_t uid = 0,
                    btc_browse_in_t in = BTC_IN_FOLDER, const char *text = nullptr)
{
    const btc_browse_request_t r = { op, in, first, count, uid, text };
    return btc_upper_browse(&h.up, &r);
}
static Bytes a_player(uint16_t id, uint8_t status, uint8_t octet7)
{
    const Bytes b = be16(id) + Bytes{ 1 } + be32(0) + Bytes{ status } + Bytes(7, 0) + Bytes{ octet7 } + Bytes(8, 0) + text("P");
    return Bytes{ 1 } + be16((uint32_t)b.size()) + b;
}

static int test_controller(void)
{
    static Host h;
    Wire w;
    g_wire = &w;
    sink_init(h);
    CHECK(features_of(h) == sig(0x0B, 0x61, le16(2) + le16(0) + Bytes{ 8, 0, 0, 0 }), "the mode is offered");
    CHECK(request(h, BTC_BROWSE_LIST, 0, 5) && last(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_ERR_NO_CHANNEL, 0) &&
              request(h, BTC_BROWSE_PLAY, 0, 0, 1) && last(BTC_BROWSE_EVT_PLAYS, BTC_BROWSE_ERR_NO_CHANNEL, 0) &&
              request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, "x") && last(BTC_BROWSE_EVT_FOUND, BTC_BROWSE_ERR_NO_CHANNEL, 0) &&
              request(h, BTC_BROWSE_ADD, 0, 0, 1) && last(BTC_BROWSE_EVT_ADDED, BTC_BROWSE_ERR_NO_CHANNEL, 0) &&
              request(h, BTC_BROWSE_OPEN) && last(BTC_BROWSE_EVT_OPENED, BTC_BROWSE_ERR_NO_CHANNEL, 0),
          "nothing is open");
    s_told.clear();
    const uint16_t ctl = raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    to_host(h, ctl, vendor(0x02, 0x0D, 0x31, Bytes{ 0x0C } + be16(0x0104)));
    take(kCtrl);
    CHECK(s_told.empty(), "a change of what nobody has looked at");

    /* a peer without the mode, then one that has it but does not serve the channel */
    auto features = [&](uint8_t mask) {
        const std::vector<Bytes> r = take(1);
        if (r.size() != 1 || r[0][0] != 0x0A || Bytes(r[0].begin() + 4, r[0].end()) != le16(2)) return false;
        to_host(h, 1, sig(0x0B, r[0][1], le16(2) + le16(0) + Bytes{ mask, 0, 0, 0 }));
        return true;
    };
    CHECK(request(h, BTC_BROWSE_OPEN) && !request(h, BTC_BROWSE_OPEN), "one at a time");
    CHECK(features(0x00) && last(BTC_BROWSE_EVT_OPENED, BTC_BROWSE_ERR_NO_CHANNEL, 0) && take(1).empty(), "it has no such mode");
    CHECK(request(h, BTC_BROWSE_OPEN) && s_told.size() == 2 && take(1).empty(), "which is known then");
    btc_upper_reset(&h.up);
    s_told.clear();
    raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    CHECK(request(h, BTC_BROWSE_OPEN) && features(0x08), "it has");
    std::vector<Bytes> r = take(1);
    CHECK(r.size() == 1 && r[0][0] == 0x02 && rd_le(r[0], 4) == 0x001B, "the channel is asked for");
    to_host(h, 1, sig(0x03, r[0][1], le16(0) + le16(rd_le(r[0], 6)) + le16(2) + le16(0)));
    CHECK(last(BTC_BROWSE_EVT_OPENED, BTC_BROWSE_ERR_NO_CHANNEL, 0), "it does not serve it");

    /* no answer at all: given up, and asked for anew the next time */
    CHECK(request(h, BTC_BROWSE_OPEN), "again");
    r = take(1);
    CHECK(r.size() == 1 && r[0][0] == 0x02, "asked for");
    s_told.clear();
    for (int i = 0; i < 21; i++) btc_upper_on_tick(&h.up);
    CHECK(last(BTC_BROWSE_EVT_OPENED, BTC_BROWSE_ERR_NO_ANSWER, 0) && s_told.size() == 1, "no answer");
    r = take(1);
    CHECK(r.empty() && count_chans(h, BTC_CHAN_ROLE_BROWSE, BTC_CHAN_WAIT_DISCONN_RSP) == 0, "there is nothing to close");
    to_host(h, 1, sig(0x03, 0x77, le16(0x99) + le16(0x43) + le16(0) + le16(0)));
    r = take(1);
    CHECK(r.size() == 1 && r[0] == sig(0x06, r[0][1], le16(0x99) + le16(0x43)), "a late answer: the peer's end is closed");
    to_host(h, 1, sig(0x03, 0x77, le16(0) + le16(0x43) + le16(4) + le16(0)));
    CHECK(take(1).empty() && s_told.size() == 1 && request(h, BTC_BROWSE_OPEN), "asked for at once the next time");

    /* now it opens */
    Line ln;
    auto opens = [&](uint16_t mps) {
        std::vector<Bytes> q = take(1);
        if (q.size() != 1 || q[0][0] != 0x02) return false;
        ln      = Line();
        ln.mps  = mps;
        ln.cid  = rd_le(q[0], 6);
        to_host(h, 1, sig(0x03, q[0][1], le16(kTheirs) + le16(ln.cid) + le16(0) + le16(0)));
        q = take(1);
        if (q.size() != 1 || q[0][0] != 0x04) return false;
        to_host(h, 1, sig(0x04, 0x33, le16(ln.cid) + le16(0) + mtu(662) + rfc(3, 8, 10, 0, 0, 662)));
        to_host(h, 1, sig(0x05, q[0][1], le16(ln.cid) + le16(0) + le16(0) + rfc(3, 8, 10, 2000, 12000, mps)));
        return take(1).size() == 1;
    };
    uint8_t label = 0xFF;
    /* the command that came: its PDU and parameters */
    auto came = [&]() {
        const std::vector<Bytes> q = ln.sdus(h);
        if (q.size() != 1 || q[0].size() < 6 || (q[0][0] & 15) != 0 || q[0][1] != 0x11 || q[0][2] != 0x0E) return Bytes();
        if (label == (q[0][0] >> 4)) return Bytes(); /* a new one each time */
        label = (uint8_t)(q[0][0] >> 4);
        return Bytes{ q[0][3] } + Bytes(q[0].begin() + 6, q[0].end());
    };
    auto answer = [&](uint8_t pdu, const Bytes &p) {
        ln.send(h, Bytes{ (uint8_t)((label << 4) | 2), 0x11, 0x0E, pdu } + be16((uint32_t)p.size()) + p);
    };
    CHECK(opens(100), "open");
    const Bytes players = Bytes{ 0x71, 0 } + be32(0) + be32(7) + Bytes{ 0xFF };
    CHECK(came() == players, "which players are there");
    answer(0x71, Bytes{ 4 } + be16(1) + be16(3) + a_player(5, 1, 0x00) + a_player(6, 2, 0x08) + a_player(0x1234, 1, 0x08));
    CHECK(came() == Bytes{ 0x70 } + be16(0x1234), "the one that plays and can be browsed");
    s_told.clear();
    answer(0x70, Bytes{ 4 } + be16(0x0102) + be32(40) + be16(0x6A) + Bytes{ 1 } + be16(2) + str("xy"));
    CHECK(last(BTC_BROWSE_EVT_OPENED, 4, 40) && s_told.size() == 1, "forty items");
    ln.sdus(h);

    CHECK(request(h, BTC_BROWSE_ENTER, 0, 0, 77) && came() == Bytes{ 0x72 } + be16(0x0102) + Bytes{ 1 } + be64(77),
          "into a folder that is known from before");
    answer(0xA0, { 0x04 });
    CHECK(last(BTC_BROWSE_EVT_MOVED, 3, 0), "a rejection is no success, whatever it says");
    ln.sdus(h);

    /* a list of what comes in several answers */
    const Item f = { 77, true, true, "Folder", "", "", 0 }, t = { 0xFEDCBA9876543210ull, false, true, "Track", "Me", "It", 123456 };
    const Item bare = { 3, false, true, "", "", "", 0 };
    CHECK(request(h, BTC_BROWSE_LIST, 2, 4) && !request(h, BTC_BROWSE_LIST, 2, 4), "four from the third on");
    const Bytes three = Bytes{ 3 } + be32(2) + be32(3) + be32(7);
    CHECK((came() == Bytes{ 0x71, 1 } + be32(2) + be32(5) + three), "asked");
    s_told.clear();
    answer(0x71, Bytes{ 4 } + be16(0x0103) + be16(2) + put(f, 0) + put(t, 0xFF));
    CHECK(s_told.size() == 2 && s_told[0].value == 2 && same(s_told[0].item, f) && s_told[1].value == 3 && same(s_told[1].item, t),
          "the first two");
    CHECK((came() == Bytes{ 0x71, 1 } + be32(4) + be32(5) + three), "and the others");
    answer(0x71, Bytes{ 4 } + be16(0x0103) + be16(3) + put(bare, 0xFF) + put(f, 0) + put(t, 0));
    CHECK(s_told.size() == 5 && same(s_told[2].item, bare) && last(BTC_BROWSE_EVT_LISTED, 4, 4), "no more than asked for");
    ln.sdus(h);
    CHECK(request(h, BTC_BROWSE_LIST, 0, 9, 0, BTC_IN_PLAYING), "the list that plays");
    CHECK((came() == Bytes{ 0x71, 3 } + be32(0) + be32(8) + three), "asked");
    answer(0x71, Bytes{ 4 } + be16(0x0103) + be16(1) + put(t, 0xFF));
    came();
    answer(0x71, { 0x0B });
    CHECK(last(BTC_BROWSE_EVT_LISTED, 4, 1), "which has one");
    ln.sdus(h);
    CHECK(!request(h, BTC_BROWSE_LIST, 0, 0) && !request(h, BTC_BROWSE_LIST, 0xFFFFFFFF, 2), "no such lists");
    CHECK(request(h, BTC_BROWSE_LIST, 0, 9), "a list");
    came();
    answer(0x71, Bytes{ 4 } + be16(0x0103) + be16(0));
    CHECK(last(BTC_BROWSE_EVT_LISTED, 4, 0) && ln.sdus(h).empty(), "an answer without items ends it");

    /* bad answers: every cut of a good one, and a wrong label */
    const Bytes good = Bytes{ 4 } + be16(0x0103) + be16(2) + put(t, 0xFF) + put(f, 0);
    for (size_t n = 0; n <= good.size(); n++) {
        CHECK(request(h, BTC_BROWSE_LIST, 0, 2), "a list");
        came();
        s_told.clear();
        const uint8_t right = label;
        label = (uint8_t)((label + 1) & 15);
        answer(0x71, good);
        CHECK(s_told.empty(), "not the answer");
        label = right;
        answer(0x71, Bytes(good.begin(), good.begin() + (long)n));
        for (int i = 0; i < 3 && (s_told.empty() || s_told.back().id != BTC_BROWSE_EVT_LISTED); i++) {
            if (!came().empty()) answer(0x71, { 0x0B });
        }
        CHECK(!s_told.empty() && s_told.back().id == BTC_BROWSE_EVT_LISTED, "ends");
        ln.sdus(h);
    }

    /* folders */
    CHECK(request(h, BTC_BROWSE_ENTER, 0, 0, 77) && came() == Bytes{ 0x72 } + be16(0x0103) + Bytes{ 1 } + be64(77), "down");
    answer(0x72, Bytes{ 4 } + be32(9));
    CHECK(last(BTC_BROWSE_EVT_MOVED, 4, 9), "nine in there");
    ln.sdus(h);
    CHECK(request(h, BTC_BROWSE_LEAVE) && came() == Bytes{ 0x72 } + be16(0x0103) + Bytes{ 0 } + be64(0), "up");
    answer(0x72, { 0x09 });
    CHECK(last(BTC_BROWSE_EVT_MOVED, 9, 0), "no");
    ln.sdus(h);
    CHECK(request(h, BTC_BROWSE_LEAVE), "up");
    came();
    answer(0xA0, { 0x00 });
    CHECK(last(BTC_BROWSE_EVT_MOVED, 0, 0), "does not know the command");
    ln.sdus(h);

    /* playing: the player has to be addressed first */
    auto commands = [&]() { /* the questions about track and battery left out */
        std::vector<Bytes> q = take(kCtrl);
        q.erase(std::remove_if(q.begin(), q.end(), [](const Bytes &x) { return x[9] != 0x60 && x[9] != 0x74 && x[9] != 0x90; }), q.end());
        return q;
    };
    auto control = [&](uint8_t ctype, uint8_t st) {
        const std::vector<Bytes> q = commands();
        if (q.size() != 1) return Bytes();
        to_host(h, ctl, vendor((uint8_t)(q[0][0] | 2), ctype, q[0][9], { st }));
        return Bytes{ q[0][3], q[0][9] } + Bytes(q[0].begin() + 13, q[0].end());
    };
    const Bytes play = Bytes{ 0x00, 0x74, 1 } + be64(t.uid) + be16(0x0103);
    CHECK(request(h, BTC_BROWSE_PLAY, 0, 0, t.uid) && control(0x0A, 0x13) == play, "asked");
    CHECK(control(0x09, 4) == Bytes({ 0x00, 0x60, 0x12, 0x34 }) && control(0x09, 4) == play, "addressed, and once more");
    CHECK(last(BTC_BROWSE_EVT_PLAYS, 4, 0), "plays");
    const Bytes play5 = Bytes{ 0x00, 0x74, 3 } + be64(5) + be16(0x0103);
    CHECK(request(h, BTC_BROWSE_PLAY, 0, 0, 5, BTC_IN_PLAYING) && control(0x0A, 0x13) == play5 &&
              control(0x09, 4) == Bytes({ 0x00, 0x60, 0x12, 0x34 }) && control(0x0A, 0x13) == play5 &&
              last(BTC_BROWSE_EVT_PLAYS, 0x13, 0) && commands().empty(),
          "another player may have been picked since; tried once for each request");
    CHECK(request(h, BTC_BROWSE_PLAY, 0, 0, 5, BTC_IN_PLAYING) && control(0x0A, 0x13) == play5 &&
              control(0x0A, 0x11) == Bytes({ 0x00, 0x60, 0x12, 0x34 }) && last(BTC_BROWSE_EVT_PLAYS, 0x11, 0) &&
              commands().empty(),
          "it cannot be addressed");
    CHECK(request(h, BTC_BROWSE_PLAY, 0, 0, 5) && !control(0x08, 0).empty() && last(BTC_BROWSE_EVT_PLAYS, 0, 0), "not implemented");

    /* a search */
    char what[300] = "beat";
    CHECK(!request(h, BTC_BROWSE_SEARCH) && !request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, ""), "for nothing");
    CHECK(request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, what) && came() == Bytes{ 0x80 } + text("beat"), "asked");
    CHECK(!request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, what), "one at a time");
    s_told.clear();
    answer(0x71, Bytes{ 4 } + be16(1) + be16(0));
    CHECK(s_told.empty(), "that is another answer");
    answer(0x80, Bytes{ 4 } + be16(0x0110) + be32(12));
    CHECK(last(BTC_BROWSE_EVT_FOUND, 4, 12) && s_told.size() == 1, "twelve");
    ln.sdus(h);
    const Bytes ask_found = Bytes{ 0x71, 2 } + be32(3) + be32(4) + three;
    CHECK(request(h, BTC_BROWSE_LIST, 3, 2, 0, BTC_IN_RESULTS) && came() == ask_found, "two of them");
    answer(0x71, Bytes{ 4 } + be16(0x0110) + be16(2) + put(t, 0xFF) + put(bare, 0));
    CHECK(last(BTC_BROWSE_EVT_LISTED, 4, 2) && s_told[1].value == 3 && same(s_told[1].item, t), "these");
    ln.sdus(h);
    CHECK(request(h, BTC_BROWSE_LIST, 0, 2, 0, BTC_IN_RESULTS) && !came().empty(), "the first");
    answer(0x71, { 0x14 });
    CHECK(last(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_ERR_NO_RESULTS, 0), "they count no longer");
    ln.sdus(h);
    const std::pair<Bytes, uint8_t> refused[] = { { { 0x0F }, 0x0F }, { Bytes{ 4 } + be16(1) + Bytes{ 0, 0, 1 }, 3 } };
    for (const auto &x : refused) {
        CHECK(request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, what) && !came().empty(), "asked");
        answer(0x80, x.first);
        CHECK(last(BTC_BROWSE_EVT_FOUND, x.second, 0), "no search, half an answer");
        ln.sdus(h);
    }
    CHECK(request(h, BTC_BROWSE_PLAY, 0, 0, 9) && control(0x09, 4) == Bytes({ 0x00, 0x74, 1 }) + be64(9) + be16(0x0110) &&
              last(BTC_BROWSE_EVT_PLAYS, 4, 0), "nothing was read from the half one");
    s_told.clear();
    CHECK(request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, what) && came() == Bytes{ 0x80 } + text("beat"), "asked");
    answer(0x80, { 0x13 });
    CHECK(s_told.empty() && control(0x09, 4) == Bytes({ 0x00, 0x60, 0x12, 0x34 }) && came() == Bytes{ 0x80 } + text("beat"),
          "only when it is addressed: once more");
    answer(0x80, { 0x13 });
    CHECK(last(BTC_BROWSE_EVT_FOUND, 0x13, 0) && commands().empty(), "tried once");
    ln.sdus(h);
    CHECK(request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, what) && !came().empty(), "asked");
    answer(0x80, { 0x13 });
    CHECK(control(0x0A, 0x11) == Bytes({ 0x00, 0x60, 0x12, 0x34 }) && last(BTC_BROWSE_EVT_FOUND, 0x11, 0), "it cannot be addressed");
    /* a text that is nothing when it is cut, and one that does not fit into the peer's packets */
    s_told.clear();
    CHECK(!request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, std::string(130, '\x80').c_str()) && s_told.empty(), "for nothing");
    const uint16_t their = h.up.br.mtu;
    h.up.br.mtu = 48;
    CHECK(request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, std::string(38, 'a').c_str()) &&
              came() == Bytes{ 0x80 } + text(std::string(38, 'a')), "it just fits");
    answer(0x80, Bytes{ 4 } + be16(0x0110) + be32(1));
    ln.sdus(h);
    s_told.clear();
    CHECK(request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, std::string(39, 'a').c_str()) && ln.sdus(h).empty() &&
              last(BTC_BROWSE_EVT_FOUND, 3, 0) && s_told.size() == 1, "too long for this device");
    h.up.br.mtu = their;
    CHECK(request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, what) && !came().empty(), "asked");
    answer(0xA0, { 0x00 });
    CHECK(last(BTC_BROWSE_EVT_FOUND, 0, 0), "it does not know that");
    ln.sdus(h);
    const Bytes item = be64(t.uid) + be16(0x0110);
    const Bytes item2 = be64(t.uid) + be16(0x0111); /* after the next search */
    const Bytes play_found = Bytes{ 0x00, 0x74, 2 } + item, add_found = Bytes{ 0x00, 0x90, 2 } + item2,
                add_here = Bytes{ 0x00, 0x90, 1 } + item2;
    CHECK(request(h, BTC_BROWSE_PLAY, 0, 0, t.uid, BTC_IN_RESULTS) && control(0x09, 4) == play_found &&
              last(BTC_BROWSE_EVT_PLAYS, 4, 0),
          "plays one of them, with the number of the library from the search");
    /* too long, and the caller's text is gone before the queue has room */
    std::string wide;
    for (int i = 0; i < 90; i++) wide += "\xC3\xA9";
    snprintf(what, sizeof(what), "%s", wide.c_str());
    CHECK(request(h, BTC_BROWSE_LIST, 0, 1), "a list");
    for (int i = 0; i < 21; i++) btc_upper_on_tick(&h.up);
    CHECK(last(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_ERR_NO_ANSWER, 0) && !btc_ertm_idle(&h.up.br.e), "neither an answer nor an acknowledgement");
    CHECK(request(h, BTC_BROWSE_SEARCH, 0, 0, 0, BTC_IN_FOLDER, what) && h.up.br.unsent, "it has to wait");
    memset(what, 'z', sizeof(what) - 1u);
    CHECK(came()[0] == 0x71 && h.up.br.unsent, "the list, which is acknowledged now");
    to_host(h, ln.cid, ln.frame(0x0081, {})); /* and the answer to its poll */
    btc_upper_on_tick(&h.up);
    const Bytes q = came();
    CHECK(q == Bytes{ 0x80 } + text(wide.substr(0, 126)), "as it was, cut at a character");
    answer(0x80, Bytes{ 4 } + be16(0x0111) + be32(1));
    CHECK(last(BTC_BROWSE_EVT_FOUND, 4, 1), "one");
    ln.sdus(h);

    /* into the playing list */
    CHECK(request(h, BTC_BROWSE_ADD, 0, 0, t.uid, BTC_IN_RESULTS) && control(0x09, 4) == add_found &&
              last(BTC_BROWSE_EVT_ADDED, 4, 0),
          "added");
    CHECK(request(h, BTC_BROWSE_ADD, 0, 0, t.uid) && control(0x0A, 0x13) == add_here &&
              control(0x09, 4) == Bytes({ 0x00, 0x60, 0x12, 0x34 }) && control(0x0A, 0x0E) == add_here &&
              last(BTC_BROWSE_EVT_ADDED, BTC_BROWSE_ERR_LIST_FULL, 0),
          "addressed first, then full");
    s_told.clear();
    CHECK(request(h, BTC_BROWSE_ADD, 0, 0, t.uid) && commands().size() == 1, "asked");
    to_host(h, ctl, vendor(0x02, 0x09, 0x74, { 4 }));
    answer(0x71, Bytes{ 4 } + be16(1) + be16(1) + put(t, 0xFF));
    CHECK(s_told.empty(), "the answers to other commands");
    ln.sdus(h);
    to_host(h, ctl, vendor(0x02, 0x08, 0x90, {}));
    CHECK(last(BTC_BROWSE_EVT_ADDED, 0, 0), "not implemented");
    CHECK(request(h, BTC_BROWSE_PLAY, 0, 0, t.uid) && commands().size() == 1, "asked");
    s_told.clear();
    to_host(h, ctl, vendor(0x02, 0x09, 0x90, { 4 }));
    CHECK(s_told.empty(), "and the other way round");
    to_host(h, ctl, vendor(0x02, 0x09, 0x74, { 4 }));
    CHECK(last(BTC_BROWSE_EVT_PLAYS, 4, 0), "plays");

    /* a player that can be browsed only when it is addressed */
    CHECK(request(h, BTC_BROWSE_OPEN) && came() == players, "which players are there");
    answer(0x71, Bytes{ 4 } + be16(1) + be16(1) + a_player(0x1234, 1, 0x08));
    CHECK(came() == Bytes{ 0x70 } + be16(0x1234), "this one");
    s_told.clear();
    answer(0x70, { 0x13 });
    CHECK(s_told.empty() && control(0x09, 4) == Bytes({ 0x00, 0x60, 0x12, 0x34 }) && came() == Bytes{ 0x70 } + be16(0x1234),
          "addressed, and once more");
    answer(0x70, { 0x13 });
    CHECK(last(BTC_BROWSE_EVT_OPENED, 0x13, 0) && commands().empty() && request(h, BTC_BROWSE_OPEN), "once");
    CHECK(came() == players, "from the start");
    answer(0x71, Bytes{ 4 } + be16(1) + be16(1) + a_player(0x1234, 1, 0x08));
    came();
    answer(0x70, Bytes{ 4 } + be16(0x0103) + be32(40) + be16(0x6A) + Bytes{ 0 });
    CHECK(last(BTC_BROWSE_EVT_OPENED, 4, 40), "open");
    ln.sdus(h);

    /* a queue that stays full */
    h.lose_percent = 100;
    s_told.clear();
    CHECK(request(h, BTC_BROWSE_PLAY, 0, 0, 5), "asked");
    for (int i = 0; i < 21; i++) btc_upper_on_tick(&h.up);
    CHECK(last(BTC_BROWSE_EVT_PLAYS, BTC_BROWSE_ERR_NO_ANSWER, 0) && s_told.size() == 1, "given up");
    h.lose_percent = 0;
    take(kCtrl);

    /* the library changes */
    to_host(h, ctl, vendor(0x02, 0x0D, 0x31, Bytes{ 0x0C } + be16(0x0104)));
    CHECK(last(BTC_BROWSE_EVT_CHANGED, 4, 0), "told");
    to_host(h, ctl, vendor(0x02, 0x0D, 0x31, { 0x09 }));
    CHECK(last(BTC_BROWSE_EVT_CHANGED, 4, 1), "and the list that plays");
    take(kCtrl);

    /* no answer; then the link goes in the middle of a request */
    CHECK(request(h, BTC_BROWSE_LIST, 0, 5), "a list");
    came();
    s_told.clear();
    for (int i = 0; i < 21; i++) btc_upper_on_tick(&h.up);
    CHECK(s_told.size() == 1 && last(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_ERR_NO_ANSWER, 0) && h.up.br.e.open, "no answer");
    ln.sdus(h);
    CHECK(request(h, BTC_BROWSE_LIST, 0, 5), "goes on");
    came();
    answer(0x71, Bytes{ 4 } + be16(0x0104) + be16(1) + put(f, 0));
    btc_upper_reset(&h.up);
    CHECK(s_told.size() == 3 && last(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_ERR_NO_CHANNEL, 1), "the link went, one item came");
    CHECK(request(h, BTC_BROWSE_LIST, 0, 5) && s_told.size() == 4 && !ln.bad, "nothing is open");

    /* players of which none can be browsed */
    take(kTheirs);
    raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    CHECK(request(h, BTC_BROWSE_OPEN) && features(0x08) && opens(662) && came() == players, "once more");
    answer(0x71, Bytes{ 4 } + be16(1) + be16(1) + a_player(5, 1, 0x00));
    CHECK(last(BTC_BROWSE_EVT_OPENED, BTC_BROWSE_ERR_NOT_BROWSABLE, 0), "none");
    ln.sdus(h);
    CHECK(request(h, BTC_BROWSE_OPEN) && came() == players, "the channel is still there");
    to_host(h, 1, sig(0x06, 0x35, le16(ln.cid) + le16(kTheirs)));
    CHECK(last(BTC_BROWSE_EVT_OPENED, BTC_BROWSE_ERR_NO_CHANNEL, 0), "until it is not");

    /* one that was in use */
    take(1);
    take(kTheirs);
    CHECK(request(h, BTC_BROWSE_OPEN) && opens(662) && came() == players, "a new one");
    answer(0x71, Bytes{ 4 } + be16(1) + be16(1) + a_player(5, 1, 0x08));
    came();
    answer(0x70, Bytes{ 4 } + be16(1) + be32(1) + be16(0x6A) + Bytes{ 0 });
    CHECK(last(BTC_BROWSE_EVT_OPENED, 4, 1), "with a player");
    ln.sdus(h);
    to_host(h, 1, sig(0x06, 0x36, le16(ln.cid) + le16(kTheirs)));
    CHECK(request(h, BTC_BROWSE_LIST, 0, 1) && last(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_ERR_NO_CHANNEL, 0), "gone with it");

    /* one that we close, and a request before the peer has let go of it */
    take(1);
    take(kTheirs);
    CHECK(request(h, BTC_BROWSE_OPEN) && opens(662) && came() == players, "one more");
    to_host(h, ln.cid, ln.frame(0x8000, { 1 }));
    r = take(1);
    CHECK(r.size() == 1 && r[0][0] == 0x06 && last(BTC_BROWSE_EVT_OPENED, BTC_BROWSE_ERR_NO_CHANNEL, 0), "nonsense: closed");
    s_told.clear();
    CHECK(request(h, BTC_BROWSE_OPEN), "the next");
    btc_upper_on_tick(&h.up);
    CHECK(take(1).empty(), "not while the old one is there");
    to_host(h, 1, sig(0x07, r[0][1], le16(kTheirs) + le16(ln.cid)));
    btc_upper_on_tick(&h.up);
    CHECK(s_told.empty() && opens(662) && came() == players, "then it goes on");
    return 0;
}

/* ---- 4. both of ours ---- */

static int test_both(uint32_t percent, uint32_t seed)
{
    static Library l;
    static Host    src, snk;
    static Wire    w;
    w      = Wire();
    g_wire = &w;
    library_init(l);
    library_more(l);
    source_init(src, &l);
    sink_init(snk);
    src.peer = &snk;
    snk.peer = &src;
    btc_player_no_track();
    btc_upper_start_initiator(&src.up);
    pump();
    CHECK(src.avrcp && snk.avrcp, "AVRCP is up");
    src.lose_percent = snk.lose_percent = percent;
    src.lose_seed = seed;
    snk.lose_seed = seed + 1000u;
    auto run = [&](btc_browse_event_id_t id) {
        for (int i = 0; i < 400; i++) {
            pump();
            if (!s_told.empty() && s_told.back().id == id) return s_told.back().status == BTC_BROWSE_OK;
            s_now_us += 500000;
            btc_upper_on_tick(&src.up);
            btc_upper_on_tick(&snk.up);
        }
        return false;
    };
    /* One request may find no answer when frames are lost: asked again, as a person would. */
    auto go = [&](btc_browse_event_id_t id, btc_browse_op_t op, uint32_t count = 0, uint64_t uid = 0,
                  btc_browse_in_t in = BTC_IN_FOLDER, const char *text = nullptr) {
        for (int i = 0; i < (percent ? 6 : 1); i++) {
            s_told.clear();
            if (request(snk, op, 0, count, uid, in, text) && run(id)) return true;
            if (s_told.empty() || s_told.back().status < 0xFE) return false;
        }
        return false;
    };
    auto listed = [&](uint64_t folder) {
        const std::vector<Item> &v = l.folders[folder];
        if (s_told.size() != v.size() + 1u || s_told.back().value != v.size()) return false;
        for (size_t i = 0; i < v.size(); i++) {
            if (s_told[i].id != BTC_BROWSE_EVT_ITEM || s_told[i].value != i || !same(s_told[i].item, v[i])) return false;
        }
        return true;
    };
    CHECK(go(BTC_BROWSE_EVT_OPENED, BTC_BROWSE_OPEN) && s_told.back().value == 3, "the root has three");
    CHECK(go(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_LIST, 100) && listed(BTC_FOLDER_ROOT), "these");
    CHECK(go(BTC_BROWSE_EVT_MOVED, BTC_BROWSE_ENTER, 0, 101) && s_told.back().value == 215, "everything");
    CHECK(go(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_LIST, 1000) && listed(101), "all of it");
    CHECK(go(BTC_BROWSE_EVT_MOVED, BTC_BROWSE_LEAVE) && go(BTC_BROWSE_EVT_MOVED, BTC_BROWSE_ENTER, 0, 100) &&
              go(BTC_BROWSE_EVT_MOVED, BTC_BROWSE_ENTER, 0, 203) && s_told.back().value == 63,
          "up, and into an album");
    CHECK(go(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_LIST, 63) && listed(203), "all of it");
    CHECK(go(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_LIST, 100, 0, BTC_IN_PLAYING) && listed(BTC_FOLDER_NOW_PLAYING), "what plays");
    CHECK(go(BTC_BROWSE_EVT_PLAYS, BTC_BROWSE_PLAY, 0, 0x400000005ull) && l.played.back() == 0x400000005ull, "plays one");
    CHECK(go(BTC_BROWSE_EVT_FOUND, BTC_BROWSE_SEARCH, 0, 0, BTC_IN_FOLDER, "Track 2") && l.searched.back() == "203 Track 2" &&
              s_told.back().value == 11,
          "a search in the album");
    CHECK(go(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_LIST, 100, 0, BTC_IN_RESULTS) && listed(BTC_FOLDER_RESULTS), "what it found");
    CHECK(go(BTC_BROWSE_EVT_ADDED, BTC_BROWSE_ADD, 0, 0x400000003ull, BTC_IN_RESULTS) && l.added.back() == 0x400000003ull, "one of them is added");
    CHECK(go(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_LIST, 100, 0, BTC_IN_PLAYING) && listed(BTC_FOLDER_NOW_PLAYING) &&
              s_told[s_told.size() - 2].item.uid == 0x400000003ull,
          "at the end of what plays");
    btc_player_track("Track 4", nullptr, nullptr, nullptr, 0, 0, 0, 0x400000005ull);
    btc_upper_player_changed(&src.up);
    l.lib.serial++;
    s_told.clear();
    snk.avrcp_evs.clear();
    for (int i = 0; i < (percent ? 40 : 1); i++) {
        s_now_us += 500000;
        btc_upper_on_tick(&src.up);
        btc_upper_on_tick(&snk.up);
        pump();
    }
    uint64_t uid = 0;
    bool     changed[2] = { false, false };
    for (const AvrcpEv &e : snk.avrcp_evs) uid = e.id == BTC_AVRCP_EVT_TRACK ? e.value : uid;
    for (const Told &t : s_told) changed[t.value & 1] |= t.id == BTC_BROWSE_EVT_CHANGED;
    CHECK(uid == 0x400000005ull && changed[0] && changed[1], "the sink knows which one plays, and of the change");
    if (percent == 0) {
        s_told.clear();
        CHECK(request(snk, BTC_BROWSE_ENTER, 0, 0, 1) && !run(BTC_BROWSE_EVT_MOVED) && s_told.back().status == BTC_BROWSE_ERR_UIDS_CHANGED,
              "what it knew is of no use");
        CHECK(go(BTC_BROWSE_EVT_OPENED, BTC_BROWSE_OPEN) && go(BTC_BROWSE_EVT_LISTED, BTC_BROWSE_LIST, 100) && listed(BTC_FOLDER_ROOT),
              "from the start");
    }
    return 0;
}

/* Music goes first. */
static bool s_may;
static bool cb_may(void *) { return s_may; }

static int test_pace(void)
{
    CHECK(btc_gap_idle(false, 0, 0) && btc_gap_idle(true, 0, 0) && btc_gap_idle(true, 1, 0), "the link is empty, or was");
    CHECK(!btc_gap_idle(false, 1, 0) && !btc_gap_idle(true, 2, 0) && !btc_gap_idle(true, 12, 0), "music is on its way");
    CHECK(!btc_gap_idle(true, 0, 1) && !btc_gap_idle(true, 1, 1) && !btc_gap_idle(false, 0, 1), "music waits");
    btc_gap_t p = {};
    CHECK(btc_gap_may_send(&p, 1000, true) && btc_gap_may_send(&p, 1001, true), "a gap in the music");
    btc_gap_sent(&p);
    CHECK(!btc_gap_may_send(&p, 2000, false) && !btc_gap_may_send(&p, 1001999, false) &&
          btc_gap_may_send(&p, 1002000, false), "none: not for ever");
    CHECK(btc_gap_may_send(&p, 1002001, false), "it found no room: nor does it wait again");
    btc_gap_sent(&p);
    CHECK(!btc_gap_may_send(&p, 1002002, false) && !btc_gap_may_send(&p, 2002001, false) &&
          btc_gap_may_send(&p, 2002002, false), "counted anew");
    btc_gap_sent(&p);
    CHECK(!btc_gap_may_send(&p, 2600000, false) && btc_gap_may_send(&p, 2610000, true), "and after a gap");
    btc_gap_sent(&p);
    CHECK(!btc_gap_may_send(&p, 2860000, false), "again");

    static Library l;
    static Host    h;
    library_init(l);
    Wire w;
    g_wire = &w;
    source_init(h, &l);
    h.up.ops.gap_may_send = cb_may;
    raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    Line ln;
    ln.cid = browse_open(h, mtu(335) + rfc(3, 8, 10, 0, 0, 335));
    take(1);
    s_may = false;
    ln.send(h, { 0x10, 0x11, 0x0E, 0x71, 0, 10, 1, 0, 0, 0, 0, 0, 0, 0, 9, 0xFF });
    CHECK(take(kTheirs).empty() && btc_browse_due(&h.up), "the answer waits");
    btc_browse_resume(&h.up);
    btc_upper_on_tick(&h.up);
    CHECK(take(kTheirs).empty() && btc_browse_due(&h.up), "and waits");
    s_may = true;
    btc_browse_resume(&h.up);
    const std::vector<Bytes> r = ln.sdus(h);
    CHECK(r.size() == 1 && r[0][3] == 0x71 && !btc_browse_due(&h.up) && !ln.bad, "and goes");
    return 0;
}

#if SOFTBR_WITH_COVER_ART
/* ---- the pictures of items: attribute 8, byte by byte (the pictures themselves: test_cover.cpp) ---- */

static uint32_t some_picture(void *, uint32_t, uint32_t, uint8_t *, uint32_t, btc_picture_t *) { return 0; }

static int test_pictures_target(void)
{
    static Library l;
    static Host    h;
    static btc_cover_t cover;
    Wire w;
    g_wire = &w;
    library_init(l);
    l.lib.item = [](void *c, uint64_t, uint32_t i, btc_item_t *o) {
        if (i > 1) return false;
        o->uid     = 5u + i;
        o->folder  = i == 1u;
        o->name    = "Ab";
        o->picture = *static_cast<Library *>(c)->folders[0].begin()->name.c_str() == 'A' ? 42u : 0u;
        return true;
    };
    l.lib.picture = some_picture;
    source_init(h, &l);
    h.up.ops.cover = &cover;
    btc_player_no_track();
    const uint16_t ctl = raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    Line ln;
    ln.mps = 662;
    ln.cid = browse_open(h, mtu(662) + rfc(3, 63, 10, 0, 0, 662));
    take(1);
    CHECK(ln.cid != 0, "open");
    const Bytes player = ask(h, ln, 0x71, list(0, 0, 0, { 0xFF }));
    CHECK(player.size() > 9 + 8 + 8 && player[9 + 8 + 8] == 0x1A, "the player has cover art");
    const Bytes name = attr(1, "Ab"), hd = attr(8, "5000042");
    const Bytes folder = Bytes{ 2 } + be16(16) + be64(6) + Bytes{ 0, 0 } + text("Ab");
    auto items = [&](uint8_t count, const Bytes &attrs) {
        const Bytes b = be64(5) + Bytes{ 0 } + text("Ab") + Bytes{ count } + attrs;
        return Bytes{ 0x71, 4 } + be16(7) + be16(2) + Bytes{ 3 } + be16((uint32_t)b.size()) + b + folder;
    };
    const Bytes every = list(1, 0, 1, { 0 }), picture = list(1, 0, 1, Bytes{ 1 } + be32(8)), title = list(1, 0, 1, Bytes{ 1 } + be32(1));
    ASK(0x71, every, items(1, name), "no handle without a session for the pictures");
    h.up.cv.connected = true;
    ASK(0x71, every, items(2, name + hd), "among all of them, and none for the folder");
    ASK(0x71, picture, items(1, hd), "alone");
    ASK(0x71, title, items(1, name), "not when it is not wanted");
    const Bytes one = Bytes{ 1 } + be64(5) + be16(7);
    ASK(0x73, one + Bytes{ 1 } + be32(8), (Bytes{ 0x73, 4, 1 } + hd), "of one item");
    l.lib.picture = nullptr;
    ASK(0x71, picture, items(0, {}), "a library without pictures");
    l.lib.picture = some_picture;
    l.folders[0][0].name = "x";
    ASK(0x71, every, items(1, name), "a track without one");
    (void)ctl;
    return 0;
}

static int test_pictures_controller(void)
{
    static Host h;
    static std::vector<uint32_t> pictures;
    Wire w;
    g_wire = &w;
    sink_init(h);
    pictures.clear();
    h.up.ops.on_cover  = [](void *, const btc_cover_event_t *) {};
    h.up.ops.on_browse = [](void *, const btc_browse_event_t *e) {
        if (e->item) pictures.push_back(e->item->picture);
    };
    raw_open(h, 0x0017, kCtrl);
    take(kCtrl);
    CHECK(request(h, BTC_BROWSE_OPEN), "open");
    std::vector<Bytes> r = take(1);
    CHECK(r.size() == 1 && r[0][0] == 0x0A, "can it?");
    to_host(h, 1, sig(0x0B, r[0][1], le16(2) + le16(0) + Bytes{ 8, 0, 0, 0 }));
    r = take(1);
    Line ln;
    ln.mps = 662;
    ln.cid = rd_le(r[0], 6);
    to_host(h, 1, sig(0x03, r[0][1], le16(kTheirs) + le16(ln.cid) + le16(0) + le16(0)));
    r = take(1);
    to_host(h, 1, sig(0x04, 0x33, le16(ln.cid) + le16(0) + mtu(662) + rfc(3, 8, 10, 0, 0, 662)));
    to_host(h, 1, sig(0x05, r[0][1], le16(ln.cid) + le16(0) + le16(0) + rfc(3, 8, 10, 2000, 12000, 662)));
    take(1);
    uint8_t label = 0;
    auto came = [&] {
        const std::vector<Bytes> q = ln.sdus(h);
        if (q.size() != 1) return Bytes();
        label = q[0][0];
        return Bytes{ q[0][3] } + Bytes(q[0].begin() + 6, q[0].end());
    };
    auto answer = [&](uint8_t pdu, const Bytes &p) {
        ln.send(h, Bytes{ (uint8_t)(label | 2), 0x11, 0x0E, pdu } + be16((uint32_t)p.size()) + p);
    };
    CHECK(!came().empty(), "which players");
    answer(0x71, Bytes{ 4 } + be16(1) + be16(1) + a_player(5, 1, 0x08));
    CHECK(!came().empty(), "that one");
    answer(0x70, Bytes{ 4 } + be16(1) + be32(40) + be16(0x6A) + Bytes{ 0 });
    came();
    CHECK(request(h, BTC_BROWSE_LIST, 0, 2) &&
              (came() == Bytes{ 0x71, 1 } + be32(0) + be32(1) + Bytes{ 3 } + be32(2) + be32(3) + be32(7)), "without a session");
    answer(0x71, { 0x0B });
    ln.sdus(h);
    h.up.cv.connected = true;
    const std::pair<std::string, uint32_t> handles[] = { { "0000000", 1 }, { "0000041", 42 }, { "9999999", 10000000 }, { "", 0 },
        { "000004", 0 }, { "00000041", 0 }, { "000004a", 0 }, { "a000004", 0 }, { "00/0041", 0 }, { "00:0041", 0 }, { "       ", 0 } };
    for (const auto &x : handles) {
        CHECK(request(h, BTC_BROWSE_LIST, 0, 2) &&
                  (came() == Bytes{ 0x71, 1 } + be32(0) + be32(1) + Bytes{ 4 } + be32(2) + be32(3) + be32(7) + be32(8)), "with them");
        const Bytes a = be64(9) + Bytes{ 0 } + text("A") + Bytes{ 2 } + attr(2, "Me") + attr(8, x.first);
        const Bytes b = be64(8) + Bytes{ 0 } + text("B") + Bytes{ 0 };
        pictures.clear();
        answer(0x71, Bytes{ 4 } + be16(1) + be16(2) + Bytes{ 3 } + be16((uint32_t)a.size()) + a + Bytes{ 3 } + be16((uint32_t)b.size()) + b);
        ln.sdus(h);
        CHECK(pictures == std::vector<uint32_t>({ x.second, 0 }), "its own, and nothing of it in the next item");
    }
    /* six digits, and what follows them looks like a seventh */
    CHECK(request(h, BTC_BROWSE_LIST, 0, 1) && !came().empty(), "one more");
    const Bytes six = be64(9) + Bytes{ 0 } + text("A") + Bytes{ 2 } + attr(8, "000004") + attr(0x31000000, "x");
    pictures.clear();
    answer(0x71, Bytes{ 4 } + be16(1) + be16(1) + Bytes{ 3 } + be16((uint32_t)six.size()) + six);
    ln.sdus(h);
    CHECK(pictures == std::vector<uint32_t>({ 0 }), "none");
    /* a sink that has not asked for pictures gets no handles */
    h.up.ops.on_cover = nullptr;
    CHECK(request(h, BTC_BROWSE_LIST, 0, 2) &&
              (came() == Bytes{ 0x71, 1 } + be32(0) + be32(1) + Bytes{ 3 } + be32(2) + be32(3) + be32(7)), "without them");
    return 0;
}
#endif

int main()
{
    if (test_pace() != 0 || test_channel() != 0 || test_target(662, 662) != 0 || test_target(335, 100) != 0 ||
        test_target(1000, 48) != 0 || test_target_search() != 0 || test_controller() != 0 || test_both(0, 0) != 0) {
        return 1;
    }
#if SOFTBR_WITH_COVER_ART
    if (test_pictures_target() != 0 || test_pictures_controller() != 0) {
        return 1;
    }
#endif
    for (uint32_t run = 0; run < 60u; run++) {
        const uint32_t percent = 5u << (run % 3u);
        if (test_both(percent, run) != 0) {
            std::printf("%u %% lost, seed %u\n", percent, run);
            return 1;
        }
    }
    std::printf("=== AVRCP browsing ===\n  channel, target, controller, both, lost frames: ALL PASS\n");
    return 0;
}
