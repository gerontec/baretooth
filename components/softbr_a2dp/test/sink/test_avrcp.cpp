/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Host tests of AVRCP (btc_avrcp.cpp) and of a source's player (btc_player.cpp):
 *  1. the source's target against a scripted controller: play status, track, position, modes, battery, keys
 *  2. the sink's controller against a scripted target: attributes in parts, held keys, modes, battery
 *  3. a source and a sink of ours: the track set on one is told on the other
 */
#include <algorithm>
#include "sink_harness.h"
#include "btc_avrcp.h"
#include "btc_player.h"

Wire *g_wire;

static int64_t s_now_us = 1000000;
extern "C" int64_t esp_timer_get_time(void) { return s_now_us; }

static const uint16_t kTheirs = 0x0072;

static Bytes be32(uint32_t v)
{
    return { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
}

static Bytes operator+(Bytes a, const Bytes &b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

/* One attribute of GetElementAttributes' answer. */
static Bytes attr(uint32_t id, const std::string &v)
{
    return be32(id) + Bytes{ 0x00, 0x6A, (uint8_t)(v.size() >> 8), (uint8_t)v.size() } + Bytes(v.begin(), v.end());
}

static void with_player(Host &h)
{
    h.up.ops.player_take = btc_player_take;
    h.up.ops.player_give = btc_player_give;
}

/* ---- 1. the source ---- */

static uint8_t s_label;
/* A command; the single answer, without its header byte checked apart from the label, or empty. */
static Bytes ask(Host &h, uint16_t cid, uint8_t ctype, uint8_t pdu, const Bytes &params)
{
    s_label = (uint8_t)((s_label + 1u) & 0x0Fu);
    to_host(h, cid, vendor((uint8_t)(s_label << 4), ctype, pdu, params));
    const std::vector<Bytes> r = take(kTheirs);
    return r.size() == 1 && r[0].size() >= 13u && r[0][0] == (uint8_t)((s_label << 4) | 2u) ? r[0] : Bytes();
}
static Bytes ans(uint8_t ctype, uint8_t pdu, const Bytes &params)
{
    return vendor((uint8_t)((s_label << 4) | 2u), ctype, pdu, params);
}
#define ASK(ctype, pdu, params, rsp, want, msg)            \
    do {                                                   \
        const Bytes got = ask(h, cid, ctype, pdu, params); \
        CHECK(got == ans(rsp, pdu, want), msg);            \
    } while (0)

static int test_source(void)
{
    Wire w;
    g_wire = &w;
    static Host h;
    h = Host();
    host_init(h, BTC_UPPER_SOURCE);
    with_player(h);
    const uint16_t cid = raw_open(h, 0x0017, kTheirs);
    CHECK(cid != 0 && h.avrcp, "the source accepts AVCTP");
    std::vector<Bytes> r = take(kTheirs);
    CHECK(r.size() == 1 && r[0][9] == 0x10 && (r[0][0] & 2) == 0, "and asks which events the device notifies");

    /* its controller: the volume of a device that has its own buttons */
    to_host(h, cid, vendor((uint8_t)((r[0][0] & 0xF0) | 2), 0x0C, 0x10, { 0x03, 0x03, 0x01, 0x02, 0x0D }));
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0][9] == 0x31 && r[0][13] == 0x0D && r[0][3] == 0x03,
          "it registers for the volume, and not for a player");
    const uint8_t vl = (uint8_t)((r[0][0] & 0xF0) | 2);
    btc_upper_set_volume(&h.up, 200u);
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0] == vendor(r[0][0], 0x00, 0x50, { 100 }) && !btc_upper_peer_sets_volume(&h.up),
          "SetAbsoluteVolume");
    to_host(h, cid, vendor((uint8_t)(r[0][0] | 2), 0x09, 0x50, { 100 }));
    CHECK(btc_upper_peer_sets_volume(&h.up), "the device sets its volume itself");
    to_host(h, cid, vendor(vl, 0x0F, 0x31, { 0x0D, 0x20 }));
    CHECK(h.peer_vol == -1 && take(kTheirs).empty(), "the level from before ours does not come back");
    to_host(h, cid, vendor(vl, 0x0D, 0x31, { 0x0D, 0x40 }));
    r = take(kTheirs);
    CHECK(h.peer_vol == 128 && h.up.current_vol_7bit == 0x40 && r.size() == 1 && r[0][9] == 0x31 && r[0][13] == 0x0D,
          "its own button: told, and registered again");
    for (int i = 0; i < 3; i++) {
        btc_upper_on_tick(&h.up);
    }
    CHECK(take(kTheirs).empty(), "no answer yet");
    btc_upper_on_tick(&h.up);
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0][9] == 0x31 && r[0][13] == 0x0D, "after 2 s asked again");
    to_host(h, cid, vendor((uint8_t)(r[0][0] | 2), 0x0F, 0x31, { 0x0D, 0x40 }));

    to_host(h, cid, { 0x60, 0x11, 0x0F, 0x01 });
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0] == Bytes({ 0x63, 0x11, 0x0F }), "a short command for another profile: invalid PID");

    /* no player yet */
    ASK(0x01, 0x10, Bytes{ 0x02 }, 0x0C, (Bytes{ 0x02, 0x01, 0x00, 0x19, 0x58 }), "company ID");
    ASK(0x01, 0x10, Bytes{ 0x03 }, 0x0C, (Bytes{ 0x03, 6, 1, 2, 3, 4, 5, 0x0D }), "events");
    ASK(0x01, 0x10, Bytes{ 0x04 }, 0x0A, Bytes{ 0x01 }, "another capability");
    ASK(0x01, 0x30, Bytes{}, 0x0C, be32(0xFFFFFFFF) + be32(0xFFFFFFFF) + Bytes{ 2 }, "GetPlayStatus: paused");
    ASK(0x01, 0x20, Bytes(9, 0), 0x0C, Bytes{ 0 }, "no attributes");
    ASK(0x03, 0x31, (Bytes{ 0x02, 0, 0, 0, 0 }), 0x0F, Bytes{ 0x02 } + Bytes(8, 0xFF), "no track");
    const uint8_t tl = s_label;
    ASK(0x03, 0x31, (Bytes{ 0x06, 0, 0, 0, 0 }), 0x0A, Bytes{ 0x01 }, "no battery event");
    ASK(0x01, 0x11, Bytes{}, 0x0C, Bytes{ 0 }, "no modes");

    /* a track */
    CHECK(btc_player_track("Test Tone", "Signal Generator", nullptr, "Noise", 3, 12, 180000, 0) == 0, "a track");
    btc_upper_player_changed(&h.up);
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0] == vendor((uint8_t)((tl << 4) | 2), 0x0D, 0x31, Bytes{ 0x02 } + Bytes(8, 0)),
          "CHANGED with the registration's label");
    btc_player_track("Test Tone 2", "Signal Generator", nullptr, "Noise", 4, 12, 180000, 0);
    btc_upper_player_changed(&h.up);
    CHECK(take(kTheirs).empty(), "a registration is good for one change");
    const Bytes all = Bytes{ 6 } + attr(1, "Test Tone 2") + attr(2, "Signal Generator") + attr(4, "4") +
                      attr(5, "12") + attr(6, "Noise") + attr(7, "180000");
    ASK(0x01, 0x20, Bytes(9, 0), 0x0C, all, "all attributes: those it has");
    ASK(0x01, 0x20, Bytes(8, 0) + Bytes{ 4 } + be32(3) + be32(1) + be32(9) + be32(0x101), 0x0C,
        Bytes{ 2 } + attr(1, "Test Tone 2") + attr(3, ""), "some: an empty one for the album, none for unknown ones");
    ASK(0x01, 0x20, (Bytes{ 0, 0, 0, 0, 0, 0, 0, 1, 0 }), 0x0A, Bytes{ 0x01 }, "another track than the one playing");
    ASK(0x01, 0x20, Bytes(8, 0) + Bytes{ 2 } + be32(1), 0x0A, Bytes{ 0x01 }, "a list cut short");
    ASK(0x01, 0x20, Bytes{ 0 }, 0x0A, Bytes{ 0x01 }, "no identifier");

    /* play status and position */
    ASK(0x03, 0x31, (Bytes{ 0x01, 0, 0, 0, 0 }), 0x0F, (Bytes{ 0x01, 0x02 }), "paused");
    const uint8_t sl = s_label;
    ASK(0x03, 0x31, (Bytes{ 0x05, 0, 0, 0, 2 }), 0x0F, Bytes{ 0x05 } + be32(0), "at its start");
    uint8_t pl = s_label;
    h.up.avdtp_streaming = true; /* as START does */
    btc_player_streaming(true);
    btc_upper_on_tick(&h.up);
    r = take(kTheirs);
    CHECK(r.size() == 2 && r[0] == vendor((uint8_t)((sl << 4) | 2), 0x0D, 0x31, { 0x01, 0x01 }) &&
              r[1] == vendor((uint8_t)((pl << 4) | 2), 0x0D, 0x31, Bytes{ 0x05 } + be32(0)),
          "the stream plays: status and position");
    ASK(0x03, 0x31, (Bytes{ 0x05, 0, 0, 0, 2 }), 0x0F, Bytes{ 0x05 } + be32(0), "registered again, every 2 s");
    pl = s_label;
    s_now_us += 1999000;
    btc_upper_on_tick(&h.up);
    CHECK(take(kTheirs).empty(), "1.999 s: not yet");
    s_now_us += 1000;
    btc_upper_on_tick(&h.up);
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0] == vendor((uint8_t)((pl << 4) | 2), 0x0D, 0x31, Bytes{ 0x05 } + be32(2000)), "2 s");
    ASK(0x01, 0x30, Bytes{}, 0x0C, be32(180000) + be32(2000) + Bytes{ 1 }, "GetPlayStatus: playing");
    ASK(0x03, 0x31, (Bytes{ 0x05, 0, 0, 0, 200 }), 0x0F, Bytes{ 0x05 } + be32(2000), "every 200 s");
    pl = s_label;
    ASK(0x03, 0x31, (Bytes{ 0x03, 0, 0, 0, 0 }), 0x0F, Bytes{ 0x03 }, "the track's end");
    const uint8_t el = s_label;
    ASK(0x03, 0x31, (Bytes{ 0x04, 0, 0, 0, 0 }), 0x0F, Bytes{ 0x04 }, "the next one's start");
    const uint8_t bl = s_label;
    btc_player_status(1, 179500);
    btc_upper_player_changed(&h.up);
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0] == vendor((uint8_t)((pl << 4) | 2), 0x0D, 0x31, Bytes{ 0x05 } + be32(179500)),
          "a jump is told at once");
    s_now_us += 1000000;
    btc_upper_on_tick(&h.up);
    btc_upper_on_tick(&h.up);
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0] == vendor((uint8_t)((el << 4) | 2), 0x0D, 0x31, { 0x03 }), "the end, once");
    ASK(0x01, 0x30, Bytes{}, 0x0C, be32(180000) + be32(180000) + Bytes{ 1 }, "the position stays at the end");
    btc_player_track("Next", nullptr, nullptr, nullptr, 0, 0, 0, 0);
    btc_upper_player_changed(&h.up);
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0] == vendor((uint8_t)((bl << 4) | 2), 0x0D, 0x31, { 0x04 }), "the start");
    btc_player_status(3, 0xFFFFFFFFu);
    ASK(0x01, 0x30, Bytes{}, 0x0C, be32(0xFFFFFFFF) + be32(0) + Bytes{ 3 }, "seeking forward, no known length");
    btc_player_no_track();
    ASK(0x01, 0x20, Bytes(9, 0), 0x0C, Bytes{ 0 }, "no track again");
    btc_player_status(BTC_PLAYER_AUTO, 0xFFFFFFFFu);

    /* modes and battery */
    CHECK(btc_player_mode(2, 1, 0x0E) == 0 && btc_player_mode(3, 2, 0x06) == 0, "repeat (off, one, all), shuffle");
    CHECK(btc_player_mode(2, 0, 0x01) != 0 && btc_player_mode(2, 1, 0x03) != 0 && btc_player_mode(2, 0, 0x0E) != 0 &&
              btc_player_mode(0x102, 1, 0x0E) != 0 && btc_player_status(0x101, 0) != 0 && btc_player_battery(0x101) != 0,
          "the values of a mode start at 1; numbers that would fit after a cut");
    CHECK(btc_player_mode(2, 4, 0x0E) != 0 && btc_player_mode(5, 1, 2) != 0 && btc_player_mode(0, 1, 2) != 0 &&
              btc_player_mode(1, 8, 0xFF) != 0 && btc_player_battery(5) != 0 && btc_player_status(5, 0) != 0 &&
              btc_player_mode(1, 1, 0x0E) != 0 && btc_player_mode(2, 1, 0x3E) != 0 && btc_player_mode(3, 1, 0x1E) != 0 &&
              btc_player_mode(4, 1, 0x1E) != 0 && btc_player_mode(1, 2, 0x06) == 0 && btc_player_mode(2, 4, 0x1E) == 0 &&
              btc_player_mode(2, 1, 0x0E) == 0 &&
              btc_player_mode(4, 3, 0x0E) == 0 && btc_player_mode(1, 0, 0) == 0 && btc_player_mode(4, 0, 0) == 0,
          "wrong modes, values and levels are refused");
    btc_player_battery(1);
    ASK(0x01, 0x10, Bytes{ 0x03 }, 0x0C, (Bytes{ 0x03, 8, 1, 2, 3, 4, 5, 6, 8, 0x0D }), "two more events");
    ASK(0x01, 0x11, Bytes{}, 0x0C, (Bytes{ 2, 2, 3 }), "the modes");
    ASK(0x01, 0x12, Bytes{ 2 }, 0x0C, (Bytes{ 3, 1, 2, 3 }), "repeat's values");
    ASK(0x01, 0x12, Bytes{ 1 }, 0x0A, Bytes{ 0x01 }, "an equalizer it does not have");
    ASK(0x01, 0x12, Bytes{}, 0x0A, Bytes{ 0x01 }, "of what?");
    ASK(0x01, 0x13, (Bytes{ 2, 3, 2 }), 0x0C, (Bytes{ 2, 3, 2, 2, 1 }), "their present values");
    ASK(0x01, 0x13, (Bytes{ 1, 4 }), 0x0A, Bytes{ 0x01 }, "of one it does not have");
    ASK(0x01, 0x13, (Bytes{ 3, 2 }), 0x0A, Bytes{ 0x01 }, "a list cut short");
    ASK(0x01, 0x13, (Bytes{ 200 } + Bytes(200, 2)), 0x0A, Bytes{ 0x01 }, "a list too long");
    auto text = [](uint8_t id, const char *t) {
        const size_t n = std::strlen(t);
        return Bytes{ id, 0, 0x6A, (uint8_t)n } + Bytes(t, t + n);
    };
    ASK(0x01, 0x15, (Bytes{ 2, 2, 3 }), 0x0C, Bytes{ 2 } + text(2, "Repeat") + text(3, "Shuffle"), "what they are called");
    ASK(0x01, 0x15, (Bytes{ 5, 1, 0, 3, 200, 3 }), 0x0C, Bytes{ 1 } + text(3, "Shuffle"), "only what there is, and once");
    ASK(0x01, 0x15, (Bytes{ 2, 1, 4 }), 0x0A, Bytes{ 0x01 }, "none of them there");
    ASK(0x01, 0x15, Bytes{}, 0x0A, Bytes{ 0x01 }, "of which?");
    ASK(0x01, 0x15, Bytes{ 0 }, 0x0A, Bytes{ 0x01 }, "of none");
    ASK(0x01, 0x15, (Bytes{ 2, 2 }), 0x0A, Bytes{ 0x01 }, "a list cut short");
    ASK(0x01, 0x16, (Bytes{ 2, 3, 1, 2, 3 }), 0x0C, Bytes{ 3 } + text(1, "Off") + text(2, "One") + text(3, "All"),
        "and repeat's values");
    ASK(0x01, 0x16, (Bytes{ 3, 3, 3, 2, 4 }), 0x0C, Bytes{ 1 } + text(2, "All"), "shuffle has no folders here");
    ASK(0x01, 0x16, (Bytes{ 1, 1, 1 }), 0x0A, Bytes{ 0x01 }, "an equalizer it does not have");
    ASK(0x01, 0x16, (Bytes{ 0, 1, 2 }), 0x0A, Bytes{ 0x01 }, "no mode at all");
    ASK(0x01, 0x16, (Bytes{ 5, 1, 1 }), 0x0A, Bytes{ 0x01 }, "beyond them");
    ASK(0x01, 0x16, Bytes{ 2 }, 0x0A, Bytes{ 0x01 }, "of which value?");
    ASK(0x01, 0x16, Bytes{}, 0x0A, Bytes{ 0x01 }, "of what?");
    ASK(0x03, 0x31, (Bytes{ 0x08, 0, 0, 0, 0 }), 0x0F, (Bytes{ 0x08, 2, 2, 1, 3, 2 }), "their changes");
    const uint8_t ml = s_label;
    ASK(0x03, 0x31, (Bytes{ 0x06, 0, 0, 0, 0 }), 0x0F, (Bytes{ 0x06, 1 }), "the battery's");
    const uint8_t cl = s_label;
    h.cmds.clear();
    ASK(0x00, 0x14, (Bytes{ 2, 2, 3, 3, 1 }), 0x09, Bytes{}, "set both");
    CHECK(h.cmds == std::vector<int>({ BTC_MEDIA_CMD_MODE(2, 3), BTC_MEDIA_CMD_MODE(3, 1) }) &&
              BTC_MEDIA_CMD_IS_MODE(h.cmds[0]) && !BTC_MEDIA_CMD_IS_BATTERY(h.cmds[0]),
          "both asked of the application");
    ASK(0x00, 0x14, (Bytes{ 2, 2, 3, 3, 3 }), 0x0A, Bytes{ 0x01 }, "a value it does not take: neither");
    ASK(0x00, 0x14, (Bytes{ 1, 2 }), 0x0A, Bytes{ 0x01 }, "cut short");
    ASK(0x00, 0x14, (Bytes{ 1, 2, 9 }), 0x0A, Bytes{ 0x01 }, "a value beyond any");
    CHECK(h.cmds.size() == 2u, "nothing more asked");
    btc_upper_player_changed(&h.up);
    CHECK(take(kTheirs).empty(), "nothing has changed until the application does it");
    btc_player_mode(2, 3, 0x0E);
    btc_player_battery(4);
    btc_upper_player_changed(&h.up);
    r = take(kTheirs);
    CHECK(r.size() == 2 && r[0] == vendor((uint8_t)((cl << 4) | 2), 0x0D, 0x31, { 0x06, 4 }) &&
              r[1] == vendor((uint8_t)((ml << 4) | 2), 0x0D, 0x31, { 0x08, 2, 2, 3, 3, 2 }),
          "then both are told");
    ASK(0x00, 0x17, (Bytes{ 1, 0, 0x6A }), 0x09, Bytes{}, "the controller's character sets");
    ASK(0x00, 0x18, Bytes{ 2 }, 0x09, Bytes{}, "its battery");
    CHECK(h.cmds.back() == BTC_MEDIA_CMD_BATTERY(2) && BTC_MEDIA_CMD_IS_BATTERY(h.cmds.back()), "told to the application");
    ASK(0x00, 0x18, Bytes{ 5 }, 0x0A, Bytes{ 0x01 }, "a level there is not");
    ASK(0x00, 0x40, Bytes{ 0x20 }, 0x0A, Bytes{ 0x00 }, "RequestContinuingResponse: our answers have one part");
    ASK(0x03, 0x31, Bytes{}, 0x0A, Bytes{ 0x01 }, "an event without a number");
    ASK(0x03, 0x31, (Bytes{ 0x0F, 0, 0, 0, 0 }), 0x0A, Bytes{ 0x01 }, "an event there is not");
    ASK(0x03, 0x31, (Bytes{ 0xFF, 0, 0, 0, 0 }), 0x0A, Bytes{ 0x01 }, "nor this");

    /* keys */
    h.cmds.clear();
    auto key = [&](uint8_t op) {
        to_host(h, cid, { 0x10, 0x11, 0x0E, 0x00, 0x48, 0x7C, op, 0x00 });
        const std::vector<Bytes> a = take(kTheirs);
        return a.size() == 1 && a[0][6] == op ? (int)a[0][3] : -1;
    };
    CHECK(key(0x49) == 9 && key(0x49) == 9 && key(0x49) == 9 && h.cmds == std::vector<int>({ 8 }),
          "fast forward held, pressed again and again: told once");
    CHECK(key(0xC9) == 9 && h.cmds == std::vector<int>({ 8, 0x88 }) && key(0xC9) == 9 && h.cmds.size() == 2u,
          "and its release");
    CHECK(key(0x48) == 9 && h.cmds.back() == 9, "rewind");
    for (int i = 0; i < 4; i++) btc_upper_on_tick(&h.up);
    CHECK(h.cmds.back() == 9, "2 s without another press");
    btc_upper_on_tick(&h.up);
    CHECK(h.cmds.back() == 0x89 && h.cmds.size() == 4u, "taken for released");
    CHECK(key(0x43) == 9 && h.cmds.back() == BTC_MEDIA_CMD_MUTE && key(0xC3) == 9 && h.cmds.size() == 5u, "mute");
    h.cmds.clear();
    CHECK(key(0x49) == 9 && key(0xC8) == 9 && h.cmds == std::vector<int>({ 8 }) && key(0xC9) == 9 &&
              h.cmds == std::vector<int>({ 8, 0x88 }),
          "the release of the other key is not this one's");
    h.cmds.clear();
    CHECK(key(0x49) == 9 && key(0x48) == 9 && h.cmds == std::vector<int>({ 8, 0x88, 9 }) && key(0xC9) == 9 &&
              h.cmds.size() == 3u && key(0xC8) == 9 && h.cmds.back() == 0x89 && h.cmds.size() == 4u,
          "one after the other without a release");
    CHECK(key(0x7E) == 8 && key(0x09) == 8 && h.cmds.size() == 4u, "other keys: not implemented");
    CHECK(key(0x49) == 9 && h.cmds.size() == 5u, "held");
    to_host(h, 1, { 0x06, 0x53, 4, 0, (uint8_t)cid, (uint8_t)(cid >> 8), (uint8_t)kTheirs, (uint8_t)(kTheirs >> 8) });
    CHECK(!h.avrcp && h.cmds.size() == 6u && h.cmds.back() == 0x88, "the channel goes: released");
    return 0;
}

/* Long texts: cut at a character, in one frame; to a device with a small MTU in AVCTP fragments. */
static int test_long_texts(void)
{
    for (const uint16_t mtu : { 672, 514, 200, 48 }) {
        Wire w;
        g_wire = &w;
        static Host h;
        h = Host();
        host_init(h, BTC_UPPER_SOURCE);
        with_player(h);
        const uint16_t cid = raw_open(h, 0x0017, kTheirs, mtu);
        take(kTheirs);
        std::string title(126, 'a'), artist(300, 'b'), album(127, 'c');
        title += "\xC3\xA9";                       /* 128 bytes: its last character does not fit */
        CHECK(btc_player_track(title.c_str(), artist.c_str(), album.c_str(), std::string(99, 'd').c_str(), 0xFFFFFFFF,
                               0xFFFFFFFF, 0xFFFFFFFE, 0) == 0,
              "a track");
        to_host(h, cid, vendor(0x50, 0x01, 0x20, Bytes(9, 0)));
        const std::vector<Bytes> r = take(kTheirs);
        const size_t genre = SOFTBR_WITH_COVER_ART ? 16 : 31; /* room for the picture's handle */
        const Bytes want = vendor(0x52, 0x0C, 0x20,
                                  Bytes{ 7 } + attr(1, std::string(126, 'a')) + attr(2, std::string(127, 'b')) +
                                      attr(3, album) + attr(4, "4294967295") + attr(5, "4294967295") +
                                      attr(6, std::string(genre, 'd')) + attr(7, "4294967294"));
        CHECK(want.size() == 480u + genre, "the longest answer has 512 bytes, this one is a byte shorter");
        Bytes got = r.empty() ? Bytes() : r[0];
        if (mtu < want.size()) {
            CHECK(r.size() == got[1] && (got[0] & 0x0Fu) == 0x06u && got.size() == mtu, "start: the number of packets");
            got = Bytes{ 0x52, got[2], got[3] } + Bytes(got.begin() + 4, got.end());
            for (size_t i = 1; i < r.size(); i++) {
                CHECK(r[i][0] == (i + 1 < r.size() ? 0x5A : 0x5E) && r[i].size() <= mtu, "continue, and end");
                got = got + Bytes(r[i].begin() + 1, r[i].end());
            }
        } else {
            CHECK(r.size() == 1u, "one frame");
        }
        CHECK(got == want, "every text, cut at a character");
    }
    return 0;
}

/* ---- 2. the sink's controller ---- */

static int test_sink(void)
{
    Wire w;
    g_wire = &w;
    static Host h;
    h = Host();
    host_init(h, BTC_UPPER_SINK);
    CHECK(!btc_upper_avrcp_battery(&h.up, 3) && !btc_upper_avrcp_battery(&h.up, 5), "our battery, before any link: kept");
    const uint16_t cid = raw_open(h, 0x0017, kTheirs);
    std::vector<Bytes> r = take(kTheirs);
    CHECK(r.size() == 1, "asks for the events");
    to_host(h, cid, vendor((uint8_t)(r[0][0] | 2), 0x0C, 0x10, { 0x03, 0x05, 0x01, 0x02, 0x05, 0x06, 0x08 }));
    r = take(kTheirs);
    CHECK(r.size() == 6 && r[0][13] == 1 && r[1][13] == 2 && r[2][13] == 5 && r[3][13] == 6 && r[4][13] == 8 &&
              r[5] == vendor(r[5][0], 0x00, 0x18, { 3 }),
          "registers for all five, and tells its battery");
    h.avrcp_evs.clear();
    to_host(h, cid, vendor(0x02, 0x0F, 0x31, { 0x08, 3, 2, 1, 3, 2, 9, 9 }));
    to_host(h, cid, vendor(0x02, 0x0F, 0x31, { 0x06, 2 }));
    CHECK(h.avrcp_evs.size() == 3 && h.avrcp_evs[0].id == BTC_AVRCP_EVT_MODE && h.avrcp_evs[0].attr == 2 &&
              h.avrcp_evs[0].value == 1 && h.avrcp_evs[1].attr == 3 && h.avrcp_evs[1].value == 2 &&
              h.avrcp_evs[2].id == BTC_AVRCP_EVT_BATTERY && h.avrcp_evs[2].value == 2,
          "repeat, shuffle and the battery; a mode we do not know is left out");
    h.avrcp_evs.clear();
    to_host(h, cid, vendor(0x02, 0x0F, 0x31, { 0x08, 200, 2, 1, 3 })); /* more than there is */
    CHECK(h.avrcp_evs.size() == 1, "a list cut short: what is whole");
    CHECK(btc_upper_avrcp_set_mode(&h.up, 2, 3) && !btc_upper_avrcp_set_mode(&h.up, 5, 1), "asks for a mode");
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0] == vendor(r[0][0], 0x00, 0x14, { 1, 2, 3 }), "SetPlayerApplicationSettingValue");

    /* the play status asked for */
    CHECK(btc_upper_avrcp_get_track(&h.up), "asks for the track");
    r = take(kTheirs);
    CHECK(r.size() == 2 && r[1][9] == 0x30, "and the play status");
    h.avrcp_evs.clear();
    to_host(h, cid, vendor((uint8_t)(r[1][0] | 2), 0x0C, 0x30, be32(180000) + be32(1500) + Bytes{ 1 }));
    CHECK(h.avrcp_evs.size() == 3 && h.avrcp_evs[0].id == BTC_AVRCP_EVT_DURATION && h.avrcp_evs[0].value == 180000 &&
              h.avrcp_evs[1].value == 1500 && h.avrcp_evs[2].id == BTC_AVRCP_EVT_PLAY_STATUS,
          "length, position, status");

    /* the attributes in two or three parts, cut at every byte */
    const std::string title = "A title that is split somewhere", longest(300, 'x');
    const Bytes       body = Bytes{ 4 } + attr(1, title) + attr(2, "") + attr(3, longest) + attr(7, "5");
    for (size_t a = 1; a < body.size(); a++) {
        const size_t b = a + 100u;
        h.avrcp_evs.clear();
        to_host(h, cid, vendor(0x02, 0x0C, 0x20, Bytes(body.begin(), body.begin() + (long)a), 1));
        r = take(kTheirs);
        CHECK(r.size() == 1 && r[0] == vendor(r[0][0], 0x00, 0x40, { 0x20 }), "the next part asked for");
        if (b < body.size()) {
            to_host(h, cid, vendor(0x02, 0x0C, 0x20, Bytes(body.begin() + (long)a, body.begin() + (long)b), 2));
            CHECK(take(kTheirs).size() == 1, "and the one after it");
        }
        to_host(h, cid, vendor(0x02, 0x0C, 0x20, Bytes(body.begin() + (long)(b < body.size() ? b : a), body.end()), 3));
        CHECK(take(kTheirs).empty() && h.avrcp_evs.size() == 4 && h.avrcp_evs[0].text == title &&
                  h.avrcp_evs[1].text.empty() && h.avrcp_evs[1].attr == 2 &&
                  h.avrcp_evs[2].text == longest.substr(0, 128) && h.avrcp_evs[3].text == "5",
              "each attribute once, whole, the long one cut");
    }
    /* a target that never ends */
    to_host(h, cid, vendor(0x02, 0x0C, 0x20, { 9 }, 1));
    int parts = 0;
    for (r = take(kTheirs); r.size() == 1 && r[0][9] == 0x40 && parts < 1000; r = take(kTheirs)) {
        parts++;
        to_host(h, cid, vendor(0x02, 0x0C, 0x20, Bytes(20, 0xFF), 2));
    }
    CHECK(parts == 31 && r.size() == 1 && r[0] == vendor(r[0][0], 0x00, 0x41, { 0x20 }), "is told to stop");
    to_host(h, cid, vendor(0x02, 0x0C, 0x20, { 1, 2, 3 }, 2)); /* a part of nothing */
    take(kTheirs);

    /* what it does not answer is asked again, five times, every 2 s: three events and the battery */
    for (int n = 0; n < 5; n++) {
        for (int i = 0; i < 4; i++) {
            CHECK(take(kTheirs).empty(), "not yet");
            btc_upper_on_tick(&h.up);
        }
        r = take(kTheirs);
        CHECK(r.size() == 4 && r[0][13] == 1 && r[1][13] == 2 && r[2][13] == 5 && r[3][9] == 0x18, "asked again");
    }
    for (int i = 0; i < 12; i++) btc_upper_on_tick(&h.up);
    CHECK(take(kTheirs).empty(), "and then no more");
    to_host(h, cid, vendor(0x02, 0x0D, 0x31, { 0x06, 1 }));
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0][9] == 0x31 && r[0][13] == 6, "one it does answer goes on");
    to_host(h, cid, vendor((uint8_t)(r[0][0] | 2), 0x0F, 0x31, { 0x06, 1 }));

    /* a rejection has an error code in the place of the event: the label says which registration it is about */
    btc_avrcp_opened(&h.up);
    r = take(kTheirs);
    to_host(h, cid, vendor((uint8_t)(r[0][0] | 2), 0x0C, 0x10, { 0x03, 0x05, 0x01, 0x02, 0x05, 0x06, 0x08 }));
    r = take(kTheirs);
    CHECK(r.size() == 6 && r[3][13] == 6, "registers for all five again");
    for (int i = 0; i < 5; i++) {
        const uint8_t  ev   = r[(size_t)i][13], l = (uint8_t)(r[(size_t)i][0] | 2);
        const Bytes    data = ev == 6 ? Bytes{ 0x01 } : ev == 2 ? Bytes{ 2 } + be32(0) + be32(7)
                                                    : ev == 5 ? Bytes{ 5 } + be32(3) : Bytes{ ev, 1, 2, 1 };
        to_host(h, cid, vendor(l, ev == 6 ? 0x0A : 0x0F, 0x31, data));
    }
    CHECK(h.up.avrcp_regs == ((1u << 1) | (1u << 2) | (1u << 5) | (1u << 8)) && !(h.up.avrcp_events & (1u << 6)),
          "error 1 to the battery: the play status (event 1) stays");
    take(kTheirs);
    to_host(h, cid, vendor(0x0A, 0x0A, 0x31, { 0x01 })); /* a label that no registration has */
    CHECK(h.up.avrcp_regs == ((1u << 1) | (1u << 2) | (1u << 5) | (1u << 8)), "not one of ours");

    /* 40 keys: none has the label of a registration that is still open */
    for (int i = 0; i < 40; i++) {
        CHECK(btc_upper_avrcp_key(&h.up, BTC_MEDIA_CMD_PLAY), "a key");
        for (const Bytes &k : take(kTheirs)) {
            for (size_t n = 0; n < 5; n++) {
                CHECK(n == 3 || (k[0] >> 4) != (r[n][0] >> 4), "a label in use");
            }
        }
    }

    /* the user takes another player: all registrations end with error 0x16, and are made again */
    for (int i = 0; i < 5; i++) {
        if (i != 3) to_host(h, cid, vendor((uint8_t)(r[(size_t)i][0] | 2), 0x0A, 0x31, { 0x16 }));
    }
    CHECK(h.up.avrcp_regs == 0 && take(kTheirs).empty(), "ended");
    btc_upper_on_tick(&h.up);
    r = take(kTheirs);
    r.erase(std::remove_if(r.begin(), r.end(), [](const Bytes &x) { return x[9] != 0x31; }), r.end());
    CHECK(r.size() == 4 && r[0][13] == 1 && r[1][13] == 2 && r[2][13] == 5 && r[3][13] == 8, "and made again");
    h.avrcp_evs.clear();
    to_host(h, cid, vendor((uint8_t)(r[1][0] | 2), 0x0F, 0x31, Bytes{ 2 } + be32(0) + be32(9)));
    CHECK(h.avrcp_evs.size() == 1 && h.avrcp_evs[0].id == BTC_AVRCP_EVT_TRACK && h.avrcp_evs[0].value == 9 &&
              take(kTheirs).size() == 1, "its track, and its title asked for");
    for (size_t i : { (size_t)0, (size_t)2, (size_t)3 }) {
        to_host(h, cid, vendor((uint8_t)(r[i][0] | 2), 0x0F, 0x31, i == 1 ? Bytes{ 5 } + be32(3) : Bytes{ r[i][13], 1, 2, 1, 0 }));
    }
    to_host(h, cid, vendor(0x02, 0x0C, 0x20, Bytes{ 1 } + attr(1, "x")));
    to_host(h, cid, vendor(0x02, 0x09, 0x18, {}));
    take(kTheirs);

    /* held keys */
    CHECK(btc_upper_avrcp_key(&h.up, BTC_MEDIA_CMD_FAST_FORWARD), "fast forward");
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0][6] == 0x49, "pressed");
    for (int i = 0; i < 6; i++) btc_upper_on_tick(&h.up);
    r = take(kTheirs);
    CHECK(r.size() == 3 && r[0][6] == 0x49 && r[2][6] == 0x49, "again each second");
    CHECK(btc_upper_avrcp_key(&h.up, (bt_classic_media_cmd_t)(BTC_MEDIA_CMD_FAST_FORWARD | BTC_MEDIA_CMD_RELEASED)),
          "released");
    for (int i = 0; i < 6; i++) btc_upper_on_tick(&h.up);
    r = take(kTheirs);
    CHECK(r.size() == 1 && r[0][6] == 0xC9, "and no more of it");
    CHECK(!btc_upper_avrcp_key(&h.up, (bt_classic_media_cmd_t)(BTC_MEDIA_CMD_PLAY | BTC_MEDIA_CMD_RELEASED)) &&
              !btc_upper_avrcp_key(&h.up, (bt_classic_media_cmd_t)11) && take(kTheirs).empty(),
          "play has no release of its own; no such key");
    return 0;
}

/* ---- 3. both of ours ---- */

static int test_both(void)
{
    Wire w;
    g_wire = &w;
    static Host src, snk;
    src = Host();
    snk = Host();
    host_init(src, BTC_UPPER_SOURCE);
    host_init(snk, BTC_UPPER_SINK);
    with_player(src);
    src.peer = &snk;
    snk.peer = &src;
    btc_player_track("First", "Someone", "Songs", "Pop", 1, 2, 60000, 0);
    btc_player_mode(2, 1, 0x0E);
    btc_upper_avrcp_battery(&snk.up, 2);
    btc_upper_start_initiator(&src.up);
    pump();
    auto text = [&](uint32_t id) {
        std::string t;
        for (const auto &e : snk.avrcp_evs) t = e.id == BTC_AVRCP_EVT_ATTRIBUTE && e.attr == id ? e.text : t;
        return t;
    };
    auto value = [&](btc_avrcp_event_id_t id, uint32_t a = 0) {
        int64_t v = -1;
        for (const auto &e : snk.avrcp_evs) v = e.id == id && (a == 0 || e.attr == a) ? (int64_t)e.value : v;
        return v;
    };
    CHECK(src.avrcp && snk.avrcp && text(1) == "First" && text(2) == "Someone" && text(6) == "Pop" &&
              text(7) == "60000" && value(BTC_AVRCP_EVT_MODE, 2) == 1,
          "the sink has the track and the mode as soon as it is connected");
    CHECK(src.cmds == std::vector<int>({ BTC_MEDIA_CMD_BATTERY(2) }), "the source has the sink's battery");
    btc_player_track("Second", "Someone else", nullptr, nullptr, 2, 2, 90000, 0);
    btc_upper_player_changed(&src.up);
    pump();
    CHECK(text(1) == "Second" && text(2) == "Someone else" && text(3).empty() && text(7) == "90000",
          "the next track, without the first one's album");
    CHECK(btc_upper_avrcp_set_mode(&snk.up, 2, 3), "repeat all");
    pump();
    CHECK(src.cmds.back() == BTC_MEDIA_CMD_MODE(2, 3), "asked of the source");
    btc_player_mode(2, 3, 0x0E);
    btc_upper_player_changed(&src.up);
    pump();
    CHECK(value(BTC_AVRCP_EVT_MODE, 2) == 3, "and told when it is so");
    btc_player_status(1, 5000);
    for (int i = 0; i < 20; i++) {
        s_now_us += 500000;
        btc_upper_on_tick(&src.up);
        btc_upper_on_tick(&snk.up);
        pump();
    }
    CHECK(value(BTC_AVRCP_EVT_POSITION) > 14000 && value(BTC_AVRCP_EVT_POSITION) <= 15000 &&
              value(BTC_AVRCP_EVT_PLAY_STATUS) == 1,
          "10 s on: the position, at most a second old");
    size_t told = 0;
    for (const auto &e : snk.avrcp_evs) told += e.id == BTC_AVRCP_EVT_POSITION ? 1u : 0u;
    CHECK(told >= 20u && told < 30u, "told about once a second, and again with each registration");
    snk.peer_vol = -1;
    btc_upper_set_volume(&snk.up, 100u); /* the sink's own knob */
    pump();
    CHECK(src.peer_vol >= 98 && src.peer_vol <= 100, "the sink's own volume reaches the source");
    return 0;
}

/* ---- 5. frames lost to a full queue on both sides, as during a stream: everything still arrives ---- */

static int test_lost_frames(uint32_t percent, uint32_t seed)
{
    static Wire w;
    w = Wire();
    g_wire = &w;
    static Host src, snk;
    src = Host();
    snk = Host();
    host_init(src, BTC_UPPER_SOURCE);
    host_init(snk, BTC_UPPER_SINK);
    with_player(src);
    src.peer = &snk;
    snk.peer = &src;
    btc_player_track("0", "Someone", "Songs", "Pop", 1, 9, 600000, 0);
    btc_player_status(1, 0);
    btc_player_mode(2, 1, 0x0E);
    btc_player_battery(0);
    btc_upper_avrcp_battery(&snk.up, 2);
    src.lose_percent = snk.lose_percent = percent;
    src.lose_seed = seed;
    snk.lose_seed = seed + 1000u;
    btc_upper_start_initiator(&src.up);
    pump();
    CHECK(src.avrcp && snk.avrcp, "AVRCP is up");
    size_t positions = 0;
    for (int n = 0; n < 8; n++) {
        const std::string title = "Track " + std::to_string(n);
        btc_player_track(title.c_str(), "Someone", "Songs", "Pop", (uint32_t)n + 1u, 9, 600000, 0);
        btc_player_battery((uint8_t)(n % 2));
        btc_player_mode(2, (uint8_t)(1 + n % 3), 0x0E);
        btc_upper_player_changed(&src.up);
        btc_upper_set_volume(&src.up, (uint8_t)(20 * n + 10));
        for (int i = 0; i < 30; i++) {
            s_now_us += 500000;
            btc_upper_on_tick(&src.up);
            btc_upper_on_tick(&snk.up);
            pump();
        }
        std::string got;
        int64_t     battery = -1, mode = -1, position = -1;
        size_t      told = 0;
        for (const auto &e : snk.avrcp_evs) {
            got      = e.id == BTC_AVRCP_EVT_ATTRIBUTE && e.attr == 1 ? e.text : got;
            battery  = e.id == BTC_AVRCP_EVT_BATTERY ? (int64_t)e.value : battery;
            mode     = e.id == BTC_AVRCP_EVT_MODE && e.attr == 2 ? (int64_t)e.value : mode;
            position = e.id == BTC_AVRCP_EVT_POSITION ? (int64_t)e.value : position;
            told += e.id == BTC_AVRCP_EVT_POSITION ? 1u : 0u;
        }
        CHECK(got == title && battery == n % 2 && mode == 1 + n % 3, "the track, the battery and the mode");
        /* 15 s on, told every second; a lost question costs 2 s, and several in a row more */
        CHECK(position > 5000 && position <= 15000 && told >= positions + 5u, "the position goes on");
        CHECK(snk.up.current_vol_7bit == src.up.current_vol_7bit, "the volume");
        positions = told;
    }
    CHECK(std::find(src.cmds.begin(), src.cmds.end(), BTC_MEDIA_CMD_BATTERY(2)) != src.cmds.end(), "the sink's battery");
    return 0;
}

int main()
{
    if (test_source() != 0 || test_long_texts() != 0 || test_sink() != 0 || test_both() != 0) return 1;
    for (uint32_t run = 0; run < 90u; run++) {
        const uint32_t percent = 5u << (run % 3u);
        if (test_lost_frames(percent, run) != 0) {
            std::printf("%u %% lost, seed %u\n", percent, run);
            return 1;
        }
    }
    std::printf("=== AVRCP ===\n  source, long texts, sink, both, lost frames: ALL PASS\n");
    return 0;
}
