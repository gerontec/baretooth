/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Voice over the Classic host: two hosts of ours (btc_upper_t with voice records, voice_link_t) joined by an
 * in-memory L2CAP link. SDP finds the peer's record and RFCOMM channel, RFCOMM opens, HFP or HSP comes up; both
 * sides, either side starting, both at once, a small SDP MTU (continuation), an AG with HSP only, and the link
 * going away. Then a phone and a headset with music (A2DP, AVRCP) and calls on the one link.
 */
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "btc_l2cap_avdtp.h"
#include "voice_link.h"

static int g_fail;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL [%s:%d] ", __FILE__, __LINE__);                                                          \
            std::printf(__VA_ARGS__);                                                                                  \
            std::printf("\n");                                                                                         \
            g_fail++;                                                                                                  \
        }                                                                                                              \
    } while (0)

using Bytes = std::vector<uint8_t>;

struct VHost {
    btc_upper_t  up{};
    voice_link_t v{};
    VHost       *peer = nullptr;
    int          connected = 0, failed = 0, audio_up = 0, audio_down = 0;
    uint8_t      audio_codec = 0;
    int          sdp_answers = 0;
    std::vector<int> events;
    int          ready = 0, streaming = -1; /* music: the stream is configured; runs */
};

struct Wire {
    std::deque<std::pair<VHost *, Bytes>> q;
    uint16_t sdp_mtu = 0; /* > 0: the SDP channels' MTU is set to this once open */
    bool     cut = false; /* the link is gone: frames are dropped */
    int      frames = 0;
};
static Wire g_wire;

static void pump(int limit = 100000)
{
    int guard = 0;
    while (!g_wire.q.empty() && guard++ < limit) {
        auto item = std::move(g_wire.q.front());
        g_wire.q.pop_front();
        if (g_wire.cut) {
            continue;
        }
        g_wire.frames++;
        btc_upper_on_l2cap_pdu(&item.first->up, item.second.data(), (uint16_t)item.second.size());
        if (g_wire.sdp_mtu) {
            for (VHost *h : { item.first, item.first->peer }) {
                for (auto &c : h->up.chans) {
                    if ((c.role == BTC_CHAN_ROLE_SDP_CLIENT || c.role == BTC_CHAN_ROLE_SDP_SERVER) &&
                        c.state == BTC_CHAN_OPEN) {
                        c.remote_mtu = g_wire.sdp_mtu;
                    }
                }
            }
        }
    }
}

static void ticks(VHost &a, VHost &b, int n)
{
    for (int i = 0; i < n; i++) {
        btc_upper_on_tick(&a.up);
        btc_upper_on_tick(&b.up);
        voice_link_tick(&a.v);
        voice_link_tick(&b.v);
        pump();
    }
}

static btc_upper_ops_t upper_ops(VHost *h)
{
    btc_upper_ops_t o = {};
    o.ctx            = h;
    o.send_l2cap_pdu = [](void *c, const uint8_t *p, uint16_t n) {
        VHost *x = static_cast<VHost *>(c);
        g_wire.q.emplace_back(x->peer, Bytes(p, p + n));
        return true;
    };
    o.on_rfcomm_chan = [](void *c, bool open, bool ours, uint16_t mtu) {
        voice_link_on_l2cap(&static_cast<VHost *>(c)->v, open, ours, mtu);
    };
    o.on_rfcomm_pdu = [](void *c, const uint8_t *p, uint16_t n) { voice_link_on_pdu(&static_cast<VHost *>(c)->v, p, n); };
    o.on_sdp_result = [](void *c, uint16_t uuid, const uint8_t *l, uint16_t n) {
        VHost *x = static_cast<VHost *>(c);
        x->sdp_answers++;
        voice_link_on_sdp(&x->v, uuid, l, n);
    };
    return o;
}

static voice_link_ops_t link_ops(VHost *h)
{
    voice_link_ops_t o = {};
    o.ctx       = h;
    o.sdp_query = [](void *c, uint16_t uuid) { return btc_upper_sdp_query(&static_cast<VHost *>(c)->up, uuid); };
    o.l2cap_open = [](void *c) { return btc_upper_rfcomm_open(&static_cast<VHost *>(c)->up); };
    o.l2cap_send = [](void *c, const uint8_t *p, uint16_t n) {
        return btc_upper_rfcomm_send(&static_cast<VHost *>(c)->up, p, n);
    };
    o.l2cap_close = [](void *c) { btc_upper_rfcomm_close(&static_cast<VHost *>(c)->up); };
    o.audio       = [](void *c, bool up, uint8_t codec) {
        VHost *x = static_cast<VHost *>(c);
        if (up) {
            x->audio_up++;
            x->audio_codec = codec;
        } else {
            x->audio_down++;
        }
    };
    o.event = [](void *c, hfp_event_t e, int value, const char *) {
        VHost *x = static_cast<VHost *>(c);
        x->events.push_back((int)e);
        if (e == HFP_EV_CONNECTED) {
            (value < 0 ? x->failed : x->connected)++;
        }
    };
    return o;
}

static uint8_t records_of(voice_side_t side, bool hsp_only)
{
    if (side == VOICE_SIDE_AG) {
        return hsp_only ? BTC_VOICE_REC_HSP_AG : (BTC_VOICE_REC_HFP_AG | BTC_VOICE_REC_HSP_AG | BTC_VOICE_WIDE_BAND);
    }
    return hsp_only ? BTC_VOICE_REC_HSP_HS : (BTC_VOICE_REC_HFP_HF | BTC_VOICE_REC_HSP_HS | BTC_VOICE_WIDE_BAND);
}

static void setup(VHost &a, voice_side_t sa, bool hsp_a, VHost &b, voice_side_t sb, bool hsp_b)
{
    g_wire = Wire{};
    for (auto [h, side, hsp, peer] : { std::make_tuple(&a, sa, hsp_a, &b), std::make_tuple(&b, sb, hsp_b, &a) }) {
        *h      = VHost{};
        h->peer = peer;
        h->up.ops = upper_ops(h);
        btc_upper_reset(&h->up);
        btc_upper_set_voice(&h->up, records_of(side, hsp), true);
        btc_upper_reset(&h->up); /* the setting is kept */
        const voice_link_ops_t lo = link_ops(h);
        voice_link_init(&h->v, side, &lo);
        voice_link_set_hsp_only(&h->v, hsp);
    }
}

static int count_open(const VHost *h);
static constexpr bool kOptions = SOFTBR_WITH_CALL_OPTIONS != 0;

/* Our records as a peer's SDP client sees them. */
static void test_records()
{
    VHost ag, hf;
    setup(ag, VOICE_SIDE_AG, false, hf, VOICE_SIDE_HF, false);
    struct Q {
        VHost   *asker;
        uint16_t uuid;
        uint8_t  ch;
        uint16_t ver, feat;
    } qs[] = {
        { &hf, VOICE_UUID_HFP_AG, VOICE_CH_HFP_AG, 0x0108, kOptions ? 0x0021 : 0x0020 },
        { &hf, VOICE_UUID_HSP_AG, VOICE_CH_HSP_AG, 0x0102, 0 },
        { &ag, VOICE_UUID_HFP_HF, VOICE_CH_HFP_HF, 0x0108, kOptions ? 0x00FE : 0x0034 },
        { &ag, VOICE_UUID_HSP_HS, VOICE_CH_HSP_HS, 0x0102, 0 },
    };
    for (uint16_t mtu : { (uint16_t)0, (uint16_t)48 }) {
        g_wire.sdp_mtu = mtu;
        for (const Q &q : qs) {
            static uint8_t got[BTC_SDP_ANSWER_MAX];
            static uint16_t got_n;
            static bool got_any;
            got_any = false;
            q.asker->up.ops.on_sdp_result = [](void *, uint16_t, const uint8_t *l, uint16_t n) {
                got_any = l != nullptr;
                got_n   = n;
                if (l) {
                    std::memcpy(got, l, n);
                }
            };
            const int before = g_wire.frames;
            CHECK(btc_upper_sdp_query(&q.asker->up, q.uuid), "query %04X", q.uuid);
            pump();
            uint8_t ch = 0;
            uint16_t ver = 0, feat = 0;
            CHECK(got_any && voice_sdp_find(got, got_n, q.uuid, &ch, &ver, &feat), "record %04X found", q.uuid);
            CHECK(ch == q.ch && ver == q.ver && feat == q.feat, "%04X: channel %u version %04X features %04X", q.uuid,
                  ch, ver, feat);
            if (mtu) {
                CHECK(g_wire.frames - before > 10, "%04X: in parts (%d frames)", q.uuid, g_wire.frames - before);
            }
            CHECK(count_open(q.asker) == 0, "SDP channel closed");
        }
    }
    /* the gateway's own: voice recognition, a ring tone */
    if (kOptions) {
        static uint16_t with;
        g_wire.sdp_mtu = 0;
        btc_upper_set_voice(&ag.up, BTC_VOICE_REC_HFP_AG | BTC_VOICE_REC_HSP_AG | BTC_VOICE_AG_RECOGNITION |
                                        BTC_VOICE_AG_RING_TONE | BTC_VOICE_AG_STATUS | BTC_VOICE_WIDE_BAND, true);
        hf.up.ops.on_sdp_result = [](void *, uint16_t, const uint8_t *l, uint16_t n) {
            with = 0;
            (void)voice_sdp_find(l, n, VOICE_UUID_HFP_AG, nullptr, nullptr, &with);
        };
        CHECK(btc_upper_sdp_query(&hf.up, VOICE_UUID_HFP_AG), "query");
        pump();
        CHECK(with == 0x00ED, "the AG's features %04X", with);
        btc_upper_set_voice(&ag.up, BTC_VOICE_REC_HFP_AG | BTC_VOICE_AG_TAGS, true);
        CHECK(btc_upper_sdp_query(&hf.up, VOICE_UUID_HFP_AG), "query");
        pump();
        CHECK(with == 0x0011, "the AG's features with voice tags %04X", with);
        btc_upper_set_voice(&ag.up, BTC_VOICE_REC_HFP_AG | BTC_VOICE_ECHO_CANCELLING, true);
        CHECK(btc_upper_sdp_query(&hf.up, VOICE_UUID_HFP_AG), "query");
        pump();
        CHECK(with == 0x0003, "the AG's features with echo cancelling, without wide band %04X", with);
        btc_upper_set_voice(&ag.up, BTC_VOICE_REC_HFP_AG | BTC_VOICE_REC_HSP_AG, true);
        btc_upper_set_voice(&hf.up, BTC_VOICE_REC_HFP_HF | BTC_VOICE_ECHO_CANCELLING | BTC_VOICE_AG_TAGS, true); /* not an HF's */
        ag.up.ops.on_sdp_result = [](void *, uint16_t, const uint8_t *l, uint16_t n) {
            with = 0;
            (void)voice_sdp_find(l, n, VOICE_UUID_HFP_HF, nullptr, nullptr, &with);
        };
        CHECK(btc_upper_sdp_query(&ag.up, VOICE_UUID_HFP_HF), "query");
        pump();
        CHECK(with == 0x00DF, "the HF's features with echo cancelling, without wide band %04X", with);
    }
    /* a question for a class the side does not serve: an empty answer, nothing found */
    static bool empty;
    hf.up.ops.on_sdp_result = [](void *, uint16_t, const uint8_t *l, uint16_t n) {
        empty = l != nullptr && !voice_sdp_find(l, n, VOICE_UUID_HFP_HF, nullptr, nullptr, nullptr);
    };
    g_wire.sdp_mtu = 0;
    CHECK(btc_upper_sdp_query(&hf.up, VOICE_UUID_HFP_HF), "query");
    pump();
    CHECK(empty, "no HF record at the AG");
    std::printf("SDP: the AG's HFP (channel 1, 1.8, wide band) and HSP (2, 1.2) records, the HF's (3) "
                "and HSP headset's (4), whole and in 48-byte MTU parts\n");
}

static int count_open(const VHost *h)
{
    int n = 0;
    for (const auto &c : h->up.chans) {
        n += (c.state != BTC_CHAN_CLOSED && (c.role == BTC_CHAN_ROLE_SDP_CLIENT || c.role == BTC_CHAN_ROLE_SDP_SERVER))
                 ? 1
                 : 0;
    }
    return n;
}

/* One side connects; the profile comes up; the HF asks for audio; the link ends. */
static void test_connect(voice_side_t starter, bool ag_hsp_only, bool hf_hsp_only, bool both)
{
    VHost ag, hf;
    setup(ag, VOICE_SIDE_AG, ag_hsp_only, hf, VOICE_SIDE_HF, hf_hsp_only);
    VHost &s = starter == VOICE_SIDE_AG ? ag : hf;
    CHECK(voice_link_connect(&s.v), "connect");
    if (both) {
        CHECK(voice_link_connect(&(starter == VOICE_SIDE_AG ? hf : ag).v), "connect other");
    }
    pump();
    ticks(ag, hf, 10);
    const bool hsp = ag_hsp_only || hf_hsp_only;
    CHECK(ag.connected == 1 && hf.connected == 1, "connected AG %d HF %d (failed %d %d)", ag.connected, hf.connected,
          ag.failed, hf.failed);
    CHECK(voice_link_slc(&ag.v) && voice_link_slc(&hf.v), "SLC");
    const uint8_t want_ag = hsp ? HFP_ROLE_HSP_AG : HFP_ROLE_AG, want_hf = hsp ? HFP_ROLE_HSP_HS : HFP_ROLE_HF;
    CHECK(ag.v.hfp.role == want_ag && hf.v.hfp.role == want_hf, "profiles %u %u", ag.v.hfp.role, hf.v.hfp.role);
    int rf = 0;
    for (const auto &c : ag.up.chans) {
        rf += (c.role == BTC_CHAN_ROLE_RFCOMM && c.state == BTC_CHAN_OPEN) ? 1 : 0;
    }
    CHECK(rf == 1, "one RFCOMM L2CAP channel (%d)", rf);
    /* audio: the HF asks */
    CHECK(hfp_audio_connect(&hf.v.hfp), "audio request");
    pump();
    CHECK(ag.audio_up == 1 && ag.audio_codec == (hsp ? HFP_CODEC_CVSD : HFP_CODEC_MSBC), "AG sets up audio %d codec %u",
          ag.audio_up, ag.audio_codec);
    voice_link_audio_state(&ag.v, true);
    voice_link_audio_state(&hf.v, true);
    if (hsp) {
        /* HSP has no call apart from the audio connection: released first */
        CHECK(hfp_audio_disconnect(&ag.v.hfp) && ag.audio_down == 1, "HSP audio released");
        voice_link_audio_state(&ag.v, false);
        voice_link_audio_state(&hf.v, false);
    }
    /* a call at the AG, answered at the HF */
    CHECK(hfp_ag_incoming(&ag.v.hfp, "1"), "incoming");
    pump();
    CHECK(hfp_hf_answer(&hf.v.hfp), "answer");
    pump();
    CHECK(ag.v.hfp.call == HFP_CALL_ACTIVE, "call active");
    /* the starter ends it: DLC, session, L2CAP */
    voice_link_disconnect(&s.v);
    pump();
    ticks(ag, hf, 12);
    CHECK(ag.failed == 1 && hf.failed == 1, "ended on both sides %d %d", ag.failed, hf.failed);
    int left = 0;
    for (const VHost *h : { &ag, &hf }) {
        for (const auto &c : h->up.chans) {
            left += c.state != BTC_CHAN_CLOSED ? 1 : 0;
        }
    }
    CHECK(left == 0, "every channel closed (%d left)", left);
    /* again, then the ACL link goes away under it */
    CHECK(voice_link_connect(&s.v), "connect again");
    pump();
    ticks(ag, hf, 4);
    CHECK(voice_link_slc(&ag.v) && voice_link_slc(&hf.v), "SLC again");
    g_wire.cut = true;
    for (VHost *h : { &ag, &hf }) {
        btc_upper_reset(&h->up);
        voice_link_down(&h->v);
    }
    CHECK(ag.failed == 2 && hf.failed == 2 && !voice_link_slc(&ag.v), "link lost: %d %d", ag.failed, hf.failed);
    std::printf("voice link: %s starts%s, %s%s: SDP, RFCOMM, %s, audio (%s), a call, closed by the starter, the link "
                "lost\n",
                starter == VOICE_SIDE_AG ? "the AG" : "the HF", both ? " (and the other at once)" : "",
                ag_hsp_only ? "AG with HSP only" : "AG with HFP", hf_hsp_only ? ", HS with HSP only" : "",
                hsp ? "HSP" : "HFP SLC", hsp ? "CVSD" : "mSBC");
}

/* A peer that asks for both of our channels at once: the one that opens first has the profile of its own channel. */
static void test_two_channels()
{
    for (const bool hfp_first : { true, false }) {
        VHost ag, hf;
        setup(ag, VOICE_SIDE_AG, false, hf, VOICE_SIDE_HF, false);
        CHECK(btc_upper_rfcomm_open(&hf.up), "L2CAP");
        pump();
        const uint8_t a = hfp_first ? VOICE_CH_HFP_AG : VOICE_CH_HSP_AG, b = hfp_first ? VOICE_CH_HSP_AG : VOICE_CH_HFP_AG;
        CHECK(rfcomm_connect(&hf.v.rf, a), "a channel asked for");
        while (hf.v.rf.pending_open != 0u && !g_wire.q.empty()) {
            pump(1);
        }
        CHECK(ag.v.dlci == 0u && rfcomm_connect(&hf.v.rf, b), "the other one before the first is open");
        pump();
        ticks(ag, hf, 10);
        const uint8_t ch = rfcomm_server_channel(ag.v.dlci);
        CHECK(ag.v.dlci != 0u && ag.v.hfp.role == (ch == VOICE_CH_HFP_AG ? HFP_ROLE_AG : HFP_ROLE_HSP_AG) &&
                  ag.v.profile == ag.v.hfp.role,
              "channel %u, its profile: %u", ch, ag.v.hfp.role);
        voice_link_disconnect(&hf.v);
        pump();
        ticks(ag, hf, 12);
    }
    std::printf("voice link: a peer that opens the HFP and the HSP channel at once: the profile of the one that opens\n");
}

/* An SDP answer from another stack's AG: 128-bit UUIDs, the RFCOMM channel after other protocols, two records. */
static void test_sdp_foreign()
{
    /* a record of another class (Serial Port) on channel 9, then the HFP AG with a 128-bit class UUID, a 32-bit
     * RFCOMM UUID and channel 13 */
    const uint8_t lists[] = {
        0x35, 0x5C, 0x35, 0x19, 0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x01, 0x09, 0x00, 0x04, 0x35, 0x0C, 0x35,
        0x03, 0x19, 0x01, 0x00, 0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x09, 0x35, 0x3F, 0x09, 0x00, 0x01, 0x35, 0x14,
        0x1C, 0x00, 0x00, 0x11, 0x1F, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB, 0x19,
        0x12, 0x03, 0x09, 0x00, 0x04, 0x35, 0x0E, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x07, 0x1A, 0x00, 0x00, 0x00,
        0x03, 0x08, 0x0D, 0x09, 0x00, 0x09, 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x1E, 0x09, 0x01, 0x07, 0x09, 0x03,
        0x11, 0x09, 0x00, 0x2F,
    };
    static_assert(sizeof(lists) == 94, "lengths");
    uint8_t ch = 0;
    uint16_t ver = 0, feat = 0;
    CHECK(voice_sdp_find(lists, sizeof(lists), VOICE_UUID_HFP_AG, &ch, &ver, &feat), "found");
    CHECK(ch == 13 && ver == 0x0107 && feat == 0x002F, "channel %u version %04X features %04X", ch, ver, feat);
    CHECK(!voice_sdp_find(lists, sizeof(lists), VOICE_UUID_HSP_AG, &ch, nullptr, nullptr), "no HSP AG");
    /* cut short anywhere: no read beyond the end, nothing found or the first record */
    for (uint16_t n = 0; n < sizeof(lists); n++) {
        (void)voice_sdp_find(lists, n, VOICE_UUID_HFP_AG, &ch, &ver, &feat);
    }
    std::printf("SDP answer of another stack: 128-bit and 32-bit UUIDs, the second record, channel 13; cut short "
                "safely\n");
}

/* ==== Music and calls on one link ==== */

static bool chan_open(const VHost &h, btc_chan_role_t role)
{
    for (const auto &c : h.up.chans) {
        if (c.role == role && c.state == BTC_CHAN_OPEN) {
            return true;
        }
    }
    return false;
}

static int chans_used(const VHost &h)
{
    int n = 0;
    for (const auto &c : h.up.chans) {
        n += c.state != BTC_CHAN_CLOSED ? 1 : 0;
    }
    return n;
}

/* phone: a source and an AG; headset: a sink and an HF. calls, music: what the headset has. */
static void setup_both(VHost &phone, VHost &headset, bool calls, bool music)
{
    setup(phone, VOICE_SIDE_AG, false, headset, VOICE_SIDE_HF, false);
    for (VHost *h : { &phone, &headset }) {
        h->up.ops.on_avdtp_ready = [](void *c, const sbc_params_t *, uint16_t) { static_cast<VHost *>(c)->ready++; };
        h->up.ops.on_stream_state = [](void *c, bool on) { static_cast<VHost *>(c)->streaming = on ? 1 : 0; };
        const btc_upper_ops_t ops = h->up.ops;
        btc_upper_init(&h->up, &ops, 35u, true);
        btc_upper_set_role(&h->up, h == &headset ? BTC_UPPER_SINK : BTC_UPPER_SOURCE);
        const bool with = h == &phone || calls;
        btc_upper_set_voice(&h->up, with ? records_of(h == &phone ? VOICE_SIDE_AG : VOICE_SIDE_HF, false) : 0u,
                            h == &headset && !music);
        btc_upper_reset(&h->up); /* the settings are kept */
    }
}

static void check_media(VHost &from, bool goes)
{
    uint8_t frames[60] = { 0x9C };
    const size_t before = g_wire.q.size();
    const bool sent = btc_upper_send_media_packet(&from.up, frames, sizeof(frames), 1u, 128u);
    CHECK(sent == goes && (g_wire.q.size() > before) == goes, "media %s", goes ? "goes out" : "stays");
    pump();
}

static void test_music_and_calls()
{
    if (SOFTBR_WITH_SOURCE == 0 || SOFTBR_WITH_SINK == 0) {
        return;
    }
    for (const bool phone_starts : { true, false }) {
        VHost phone, headset;
        setup_both(phone, headset, true, true);
        VHost &s = phone_starts ? phone : headset;
        btc_upper_start_initiator(&s.up);
        CHECK(!voice_link_connect(&s.v) && s.v.state == VOICE_LINK_IDLE, "the SDP client is the music's for the moment");
        pump();
        ticks(phone, headset, 6);
        CHECK(phone.ready == 1 && headset.ready == 1, "the stream is configured (%d %d)", phone.ready, headset.ready);
        CHECK(phone.sdp_answers == 0 && headset.sdp_answers == 0, "no answer that voice had not asked for");
        CHECK(voice_link_connect(&s.v), "then the calls");
        pump();
        ticks(phone, headset, 6);
        CHECK(voice_link_slc(&phone.v) && voice_link_slc(&headset.v) && phone.v.hfp.role == HFP_ROLE_AG &&
                  headset.v.hfp.role == HFP_ROLE_HF, "service level connection");
        for (const VHost *h : { &phone, &headset }) {
            CHECK(chan_open(*h, BTC_CHAN_ROLE_AVDTP_SIG) && chan_open(*h, BTC_CHAN_ROLE_AVDTP_MEDIA) &&
                      chan_open(*h, BTC_CHAN_ROLE_RFCOMM) &&
                      chan_open(*h, BTC_CHAN_ROLE_AVCTP) == (SOFTBR_WITH_AVRCP != 0), "every channel is open");
        }
        /* music, a call in between, music again */
        CHECK(btc_upper_request_start(&phone.up), "start");
        pump();
        CHECK(phone.streaming == 1 && headset.streaming == 1, "music");
        check_media(phone, true);
        CHECK(btc_upper_request_suspend(&phone.up) && hfp_ag_incoming(&phone.v.hfp, "1"), "a call comes in");
        pump();
        CHECK(phone.streaming == 0 && headset.streaming == 0, "the stream is suspended");
        check_media(phone, false);
        CHECK(hfp_hf_answer(&headset.v.hfp), "answered");
        pump();
        CHECK(phone.v.hfp.call == HFP_CALL_ACTIVE && phone.audio_up == 1 && phone.audio_codec == HFP_CODEC_MSBC, "call");
        voice_link_audio_state(&phone.v, true);
        voice_link_audio_state(&headset.v, true);
        CHECK(hfp_hf_hangup(&headset.v.hfp), "hung up");
        pump();
        voice_link_audio_state(&phone.v, false);
        voice_link_audio_state(&headset.v, false);
        CHECK(phone.v.hfp.call == HFP_CALL_IDLE && btc_upper_request_start(&phone.up), "over");
        pump();
        CHECK(phone.streaming == 1 && headset.streaming == 1, "music again");
        check_media(phone, true);
        /* the calls end alone: the music goes on, and they come back */
        voice_link_disconnect(&s.v);
        pump();
        ticks(phone, headset, 12);
        CHECK(!voice_link_slc(&phone.v) && !chan_open(phone, BTC_CHAN_ROLE_RFCOMM) && phone.streaming == 1,
              "without calls, with music");
        check_media(phone, true);
        CHECK(voice_link_connect(&s.v), "calls again");
        pump();
        ticks(phone, headset, 4);
        CHECK(voice_link_slc(&phone.v) && voice_link_slc(&headset.v) && phone.streaming == 1, "both again");
        CHECK(chans_used(phone) < (int)BTC_L2CAP_MAX_CHANS, "%d channels", chans_used(phone));
        std::printf("music and calls: %s sets both up, one after the other; music, a call, music; calls alone end and "
                    "come back\n", phone_starts ? "the phone" : "the headset");
    }

    /* The calls' question after every frame of the music's set-up, and after every frame of an earlier question of its
     * own: refused or answered, and the other one is not disturbed. */
    int refused = 0, taken = 0;
    for (const bool phone_starts : { true, false }) {
        for (int frames = 0; frames < 60; frames++) {
            for (const bool music : { true, false }) {
                VHost phone, headset;
                setup_both(phone, headset, true, true);
                VHost &s = phone_starts ? phone : headset;
                const uint16_t uuid = phone_starts ? VOICE_UUID_HFP_HF : VOICE_UUID_HFP_AG;
                static int right;
                right = 0;
                s.up.ops.on_sdp_result = [](void *c, uint16_t asked, const uint8_t *l, uint16_t n) {
                    static_cast<VHost *>(c)->sdp_answers++;
                    for (uint16_t i = 0; l && i + 1u < n; i++) {
                        if (l[i] == (uint8_t)(asked >> 8) && l[i + 1u] == (uint8_t)asked) {
                            right++;
                            break;
                        }
                    }
                };
                if (music) {
                    btc_upper_start_initiator(&s.up);
                } else {
                    CHECK(btc_upper_sdp_query(&s.up, uuid), "the first question");
                }
                pump(frames);
                const bool took = btc_upper_sdp_query(&s.up, uuid);
                (took ? taken : refused)++;
                pump();
                ticks(phone, headset, 4);
                CHECK(s.sdp_answers == (music ? 0 : 1) + (took ? 1 : 0) && right == s.sdp_answers,
                      "%d frames: %d answers, %d right", frames, s.sdp_answers, right);
                CHECK(phone.ready == (music ? 1 : 0) && headset.ready == phone.ready, "%d frames: music", frames);
            }
        }
    }
    CHECK(refused > 20 && taken > 20, "%d refused, %d taken", refused, taken);
    std::printf("music and calls: a question at any moment, %d refused, %d answered\n", refused, taken);

    /* Both sides at once: the headset's calls while the phone sets up the music. */
    {
        VHost phone, headset;
        setup_both(phone, headset, true, true);
        btc_upper_start_initiator(&phone.up);
        CHECK(voice_link_connect(&headset.v), "the headset asks for the calls");
        pump();
        ticks(phone, headset, 10);
        CHECK(phone.ready == 1 && headset.ready == 1 && voice_link_slc(&phone.v) && voice_link_slc(&headset.v),
              "both are there");
        std::printf("music and calls: the phone sets up the music while the headset sets up the calls\n");
    }
    /* The calls first, the music after them. */
    {
        VHost phone, headset;
        setup_both(phone, headset, true, true);
        CHECK(voice_link_connect(&phone.v), "calls first");
        pump();
        ticks(phone, headset, 4);
        CHECK(voice_link_slc(&phone.v) && phone.ready == 0, "no music came of it");
        btc_upper_start_initiator(&phone.up);
        pump();
        ticks(phone, headset, 4);
        CHECK(phone.ready == 1 && headset.ready == 1 && voice_link_slc(&phone.v), "then the music");
        std::printf("music and calls: the calls first\n");
    }
    /* A headset for calls only refuses the music and takes the calls; a speaker the other way round. */
    {
        VHost phone, headset;
        setup_both(phone, headset, true, false);
        btc_upper_start_initiator(&phone.up);
        pump();
        ticks(phone, headset, 8);
        CHECK(phone.ready == 0 && btc_upper_audio_refusal(&phone.up) != 0u, "no music");
        CHECK(voice_link_connect(&phone.v), "calls");
        pump();
        ticks(phone, headset, 4);
        CHECK(voice_link_slc(&phone.v) && voice_link_slc(&headset.v), "calls with a headset for calls only");
    }
    {
        VHost phone, headset;
        setup_both(phone, headset, false, true);
        btc_upper_start_initiator(&phone.up);
        pump();
        ticks(phone, headset, 6);
        CHECK(phone.ready == 1 && voice_link_connect(&phone.v), "music, and calls asked for");
        pump();
        ticks(phone, headset, 20);
        CHECK(!voice_link_slc(&phone.v) && phone.v.state == VOICE_LINK_IDLE && !chan_open(phone, BTC_CHAN_ROLE_RFCOMM),
              "a speaker has no calls");
        CHECK(btc_upper_request_start(&phone.up), "start");
        pump();
        CHECK(phone.streaming == 1, "and its music plays");
        std::printf("music and calls: a headset for calls only, a speaker without calls\n");
    }
}

/* START and SUSPEND of ours in any order, the answers under way: the last wish counts, whatever has come back so far, and
 * the peer is never asked for what is so already. */
static void test_stream_wishes()
{
    if (SOFTBR_WITH_SOURCE == 0 || SOFTBR_WITH_SINK == 0) {
        return;
    }
    int in_flight = 0;
    for (const bool sink_too : { false, true }) { /* the other side does the same at another moment */
        for (unsigned wishes = 0; wishes < 32u; wishes++) {
            for (int gaps = 0; gaps < 81; gaps++) {
                VHost phone, headset;
                setup_both(phone, headset, true, true);
                btc_upper_start_initiator(&phone.up);
                pump();
                ticks(phone, headset, 6);
                CHECK(phone.ready == 1 && !btc_upper_stream_wanted(&phone.up), "set up");
                phone.streaming = headset.streaming = 0;
                int  g  = gaps;
                bool on = false;
                for (unsigned i = 0; i < 5u; i++, g /= 3) {
                    on = (wishes >> i & 1u) != 0u;
                    CHECK(on ? btc_upper_request_start(&phone.up) : btc_upper_request_suspend(&phone.up), "asked");
                    CHECK(btc_upper_stream_wanted(&phone.up) == on, "%u.%u: wanted", wishes, i);
                    in_flight += phone.up.cmd_sig != 0u ? 1 : 0;
                    CHECK(phone.up.cmd_n <= 1u, "%u waiting", phone.up.cmd_n);
                    if (sink_too && i == 1u) {
                        (void)btc_upper_request_start(&headset.up);
                        (void)btc_upper_request_suspend(&headset.up);
                    }
                    pump(i < 4u ? g % 3 : 100000);
                }
                pump();
                if (!sink_too) {
                    CHECK(phone.streaming == (on ? 1 : 0) && headset.streaming == phone.streaming,
                          "wishes %u, gaps %d: %d %d", wishes, gaps, phone.streaming, headset.streaming);
                    CHECK(btc_upper_stream_wanted(&phone.up) == on, "and that is all");
                } else {
                    CHECK(phone.streaming == headset.streaming, "wishes %u, gaps %d: both sides agree", wishes, gaps);
                }
                CHECK(phone.up.cmd_sig == 0u && phone.up.cmd_n == 0u, "nothing left");
            }
        }
    }
    { /* the headset starts it: then it is wanted here too, until we suspend it */
        VHost phone, headset;
        setup_both(phone, headset, true, true);
        btc_upper_start_initiator(&phone.up);
        pump();
        ticks(phone, headset, 6);
        CHECK(btc_upper_request_start(&headset.up), "the headset starts");
        pump();
        CHECK(phone.streaming == 1 && btc_upper_stream_wanted(&phone.up), "it runs, and is to");
        CHECK(btc_upper_request_suspend(&phone.up) && !btc_upper_stream_wanted(&phone.up), "not any more");
        pump();
        CHECK(phone.streaming == 0 && headset.streaming == 0, "suspended");
    }
    CHECK(in_flight > 1000, "%d", in_flight);
    std::printf("start and suspend in any order, the answers under way: the last one counts\n");
}

/* The calls' SDP question while the cover art's channel is there: later. */
static void test_question_and_cover()
{
#if SOFTBR_WITH_COVER_ART
    VHost phone, headset;
    setup_both(phone, headset, true, true);
    btc_l2cap_chan_t &c = headset.up.chans[BTC_L2CAP_MAX_CHANS - 1u];
    c.role  = BTC_CHAN_ROLE_SDP_COVER;
    c.state = BTC_CHAN_OPEN;
    CHECK(!btc_upper_sdp_query(&headset.up, VOICE_UUID_HFP_AG) && g_wire.q.empty(), "not two SDP channels at once");
    c = {};
    CHECK(btc_upper_sdp_query(&headset.up, VOICE_UUID_HFP_AG), "then");
    pump();
    CHECK(headset.sdp_answers == 1, "answered");
#endif
}

int main()
{
    test_records();
    test_two_channels();
    test_sdp_foreign();
    test_connect(VOICE_SIDE_HF, false, false, false);
    test_connect(VOICE_SIDE_AG, false, false, false);
    test_connect(VOICE_SIDE_HF, true, false, false);
    test_connect(VOICE_SIDE_AG, false, true, false);
    test_connect(VOICE_SIDE_HF, false, false, true);
    test_music_and_calls();
    test_stream_wishes();
    test_question_and_cover();
    if (g_fail) {
        std::printf("%d FAILED\n", g_fail);
        return 1;
    }
    std::printf("voice host: all passed\n");
    return 0;
}
