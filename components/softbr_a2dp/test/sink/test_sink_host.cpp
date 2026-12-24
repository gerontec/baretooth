/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Host tests of the A2DP sink role of the Classic host (btc_l2cap_avdtp.cpp, btc_avrcp.cpp, btc_media_rx.cpp):
 *  1. two hosts of ours, a source and a sink, joined by an in-memory L2CAP link, each side in turn the initiator:
 *     SDP, every AVDTP signal, a sine streamed, decoded on the sink and its SNR measured; AVRCP keys and volume;
 *     again with the signalling channel's MTU so small that every longer message goes in fragments
 *  2. AVDTP error paths and states against a scripted peer, fragmented messages received
 *  3. the SDP records of a sink, with continuation
 *  4. AVRCP controller and volume target against a scripted peer (the rest of AVRCP: test_avrcp.cpp)
 *  5. the media path: RTP, SBC payload header, fragmented frames, gaps
 *  6. L2CAP as acceptor
 */
#include "sink_harness.h"

#include <algorithm>

Wire *g_wire = nullptr;

static const uint8_t kIe44Joint[4] = { 0x21, 0x15, 2, 53 }; /* 44.1 kHz joint stereo, 16 blocks, 8 subbands */
static const uint8_t kIe48Stereo[4] = { 0x12, 0x15, 2, 53 };

/* ========================================================================================================
 * 1. Source and sink back to back
 * ======================================================================================================== */

struct RunCase {
    const char *name;
    bool        sink_initiates;
    bool        source_delay;  /* the source asks for delay reports (GET_ALL_CAPABILITIES) */
    uint16_t    sig_mtu;       /* 0: as configured (672) */
};

/* The source encodes a sine (L 1 kHz, R 1.5 kHz) at the stream's format and sends it; the sink decodes it. */
static int stream_sine(Host &src, Host &snk, double seconds, double *snr, uint32_t *rate_out)
{
    const sbc_params_t p = src.ready_sbc;
    static sbc_enc_t enc;
    sbc_enc_init(&enc, &p);
    const uint32_t rate = sbc_sample_rate_hz(p.freq);
    const uint16_t flen = sbc_frame_length(&p), spf = sbc_pcm_samples_per_frame(&p);
    const int      per  = std::min(15, (int)((src.media_mtu - 13u) / flen));
    const size_t   n_fr = (size_t)(seconds * rate / spf);
    std::vector<int16_t> in(n_fr * spf * 2u);
    for (size_t n = 0; n < n_fr * spf; n++) {
        const double t = (double)n / rate;
        in[2 * n]     = (int16_t)std::lrint(12000.0 * std::sin(2 * M_PI * 1000.0 * t));
        in[2 * n + 1] = (int16_t)std::lrint(9000.0 * std::sin(2 * M_PI * 1500.0 * t + 0.5));
    }
    snk.pcm.clear();
    snk.frame_ts.clear();
    const btc_media_rx_stats_t before = snk.rx.st;
    Bytes buf((size_t)per * flen);
    for (size_t f = 0; f < n_fr;) {
        const int n = (int)std::min<size_t>((size_t)per, n_fr - f);
        for (int i = 0; i < n; i++) {
            CHECK(sbc_encode_frame(&enc, &in[(f + i) * spf * 2u], 2, &buf[(size_t)i * flen], flen) == flen, "encoded");
        }
        CHECK(btc_upper_send_media_packet(&src.up, buf.data(), (uint16_t)(n * flen), (uint8_t)n, spf),
              "the source sends a media packet");
        pump();
        f += (size_t)n;
    }
    CHECK(snk.rx.st.frames - before.frames == n_fr && snk.rx.st.lost == before.lost && snk.rx.st.bad == before.bad,
          "every frame reached the sink, none lost or bad");
    CHECK(snk.dec_errors == 0 && snk.pcm.size() == in.size(), "and was decoded");
    for (size_t i = 1; i < snk.frame_ts.size(); i++) {
        CHECK(snk.frame_ts[i] - snk.frame_ts[i - 1] == spf, "each frame carries the RTP timestamp of its samples");
    }
    size_t delay = 0;
    *snr      = snr_db(in, snk.pcm, &delay);
    *rate_out = rate;
    return 0;
}

static int run_back_to_back(const RunCase &rc, double snr_out[2])
{
    Wire w;
    g_wire          = &w;
    w.force_sig_mtu = rc.sig_mtu;
    static Host src, snk;
    src = Host();
    snk = Host();
    src.peer = &snk;
    snk.peer = &src;
    host_init(src, BTC_UPPER_SOURCE);
    host_init(snk, BTC_UPPER_SINK);
    btc_upper_set_delay_reporting(&src.up, rc.source_delay);
    CHECK(!btc_upper_send_delay_report(&snk.up, 2345u), "no delay report before there is a stream; the value is kept");
    Host &a = rc.sink_initiates ? snk : src; /* the side that sets up the link */
    Host &b = rc.sink_initiates ? src : snk;

    btc_upper_start_initiator(&a.up);
    pump();

    /* SDP went first: the initiator's client asked the other side's server, and closed its channel. */
    CHECK(a.up.sdp_done && count_chans(a, BTC_CHAN_ROLE_SDP_CLIENT) == 0, "SDP query done");
    CHECK(src.ready && snk.ready, "both sides report the media channel open");
    CHECK(btc_upper_sep_state(&src.up) == BTC_SEP_OPEN && btc_upper_sep_state(&snk.up) == BTC_SEP_OPEN,
          "both stream end points are open");
    CHECK(count_chans(src, BTC_CHAN_ROLE_AVDTP_MEDIA) == 1 && count_chans(snk, BTC_CHAN_ROLE_AVDTP_MEDIA) == 1 &&
              count_chans(src, BTC_CHAN_ROLE_AVCTP) == 1 && count_chans(snk, BTC_CHAN_ROLE_AVCTP) == 1,
          "one media channel and one AVCTP channel on each side");
    CHECK(a.sent_command(BTC_AVDTP_DISCOVER) && !b.sent_command(BTC_AVDTP_DISCOVER),
          "only the initiator discovered: the acceptor waited for it");
    const bool all = rc.sink_initiates || rc.source_delay;
    CHECK(a.has_result(all ? BTC_AVDTP_GET_ALL_CAPABILITIES : BTC_AVDTP_GET_CAPABILITIES, 0) &&
              !a.sent_command(all ? BTC_AVDTP_GET_CAPABILITIES : BTC_AVDTP_GET_ALL_CAPABILITIES) &&
              a.has_result(BTC_AVDTP_SET_CONFIGURATION, 0) && a.has_result(BTC_AVDTP_OPEN, 0),
          "GET_ALL_CAPABILITIES (a sink, or a source that wants delay reports), else GET_CAPABILITIES as upstream; "
          "SET_CONFIGURATION, OPEN");
    btc_stream_cfg_t cs{}, ck{};
    CHECK(btc_upper_stream_config(&src.up, &cs) && btc_upper_stream_config(&snk.up, &ck), "both have a configuration");
    CHECK(std::memcmp(cs.codec_ie, ck.codec_ie, 4) == 0 && std::memcmp(cs.codec_ie, kIe44Joint, 4) == 0,
          "the same: 44.1 kHz, joint stereo, 16 blocks, 8 subbands, loudness, bitpool 2..53");
    CHECK(cs.remote_seid == 1 && ck.remote_seid == 1, "each names the other's end point");
    const bool delay = rc.source_delay;
    CHECK(cs.delay_reporting == delay && ck.delay_reporting == delay, "delay reporting configured when asked for");
    if (delay) {
        CHECK(src.delays.size() == 1 && src.delays[0] == 2345u && btc_upper_peer_delay(&src.up) == 2345u,
              "the sink reported its delay after the configuration, and the source has it");
    } else {
        CHECK(src.delays.empty(), "no delay report without delay reporting");
    }
    CHECK(src.ready_sbc.bitpool == 53 && src.ready_sbc.freq == SBC_FREQ_44100, "the source starts at bitpool 53");
    if (rc.sig_mtu) {
        CHECK(w.sig_fragments > 0, "signalling messages went in fragments");
    }

    /* AVRCP: the sink's controller learnt what the source's target notifies and registered for the play status. */
    CHECK(src.avrcp && snk.avrcp, "AVRCP up on both sides");
    bool events = false, status = false;
    for (const auto &e : snk.avrcp_evs) {
        events = events || (e.id == BTC_AVRCP_EVT_EVENTS && (e.value & 0x2002u) == 0x2002u);
        status = status || (e.id == BTC_AVRCP_EVT_PLAY_STATUS && e.value == 2u);
    }
    CHECK(events && status, "the sink's controller has the target's events and the play status (paused)");

    /* GET_CONFIGURATION, both ways. */
    CHECK(btc_upper_request_get_configuration(&src.up) && btc_upper_request_get_configuration(&snk.up), "asked");
    pump();
    CHECK(src.has_result(BTC_AVDTP_GET_CONFIGURATION, 0) && snk.has_result(BTC_AVDTP_GET_CONFIGURATION, 0),
          "GET_CONFIGURATION accepted both ways");

    /* START by the initiator, a second of sine. */
    CHECK(btc_upper_request_start(&a.up), "START sent");
    pump();
    CHECK(src.streaming && snk.streaming && btc_upper_sep_state(&snk.up) == BTC_SEP_STREAMING, "streaming");
    uint32_t rate = 0;
    if (stream_sine(src, snk, 1.0, &snr_out[0], &rate) != 0) return 1;
    CHECK(rate == 44100 && snr_out[0] > 40.0, "the sine decoded on the sink, SNR above 40 dB");

    /* SUSPEND by the other side, RECONFIGURE by the initiator, START by the other side. */
    CHECK(btc_upper_request_suspend(&b.up), "SUSPEND sent");
    pump();
    CHECK(!src.streaming && !snk.streaming && btc_upper_sep_state(&src.up) == BTC_SEP_OPEN, "suspended");
    CHECK(!btc_upper_request_reconfigure(&a.up, (const uint8_t[]){ 0x32, 0x15, 2, 53 }), "two rates: not sent");
    const int ready_before = src.ready_calls;
    CHECK(btc_upper_request_reconfigure(&a.up, kIe48Stereo), "RECONFIGURE sent");
    pump();
    CHECK(a.has_result(BTC_AVDTP_RECONFIGURE, 0), "RECONFIGURE accepted");
    CHECK(btc_upper_stream_config(&src.up, &cs) && btc_upper_stream_config(&snk.up, &ck) &&
              std::memcmp(cs.codec_ie, kIe48Stereo, 4) == 0 && std::memcmp(ck.codec_ie, kIe48Stereo, 4) == 0,
          "both have the new configuration");
    CHECK(src.ready_calls == ready_before + 1 && src.ready_sbc.freq == SBC_FREQ_48000 &&
              src.ready_sbc.mode == SBC_MODE_STEREO,
          "the source's encoder is told");
    CHECK(btc_upper_request_start(&b.up), "START by the other side");
    pump();
    CHECK(src.streaming && snk.streaming, "streaming again");
    if (stream_sine(src, snk, 0.5, &snr_out[1], &rate) != 0) return 1;
    CHECK(rate == 48000 && snr_out[1] > 40.0, "the 48 kHz sine decoded, SNR above 40 dB");

    /* A new delay report; SECURITY_CONTROL, which neither side supports here. */
    if (delay) {
        CHECK(btc_upper_send_delay_report(&snk.up, 1200u), "delay report sent");
        pump();
        CHECK(src.delays.back() == 1200u && snk.has_result(BTC_AVDTP_DELAYREPORT, 0), "and accepted");
    } else {
        CHECK(!btc_upper_send_delay_report(&snk.up, 1200u), "no delay report when it was not configured");
    }
    const uint8_t sec[2] = { 0x01, 0x02 };
    CHECK(btc_upper_request_security_control(&src.up, sec, 2) && btc_upper_request_security_control(&snk.up, sec, 2),
          "SECURITY_CONTROL sent both ways");
    pump();
    CHECK(src.has_result(BTC_AVDTP_SECURITY_CONTROL, BTC_AVDTP_ERR_NOT_SUPPORTED_COMMAND) &&
              snk.has_result(BTC_AVDTP_SECURITY_CONTROL, BTC_AVDTP_ERR_NOT_SUPPORTED_COMMAND),
          "rejected: no content protection on either side");

    /* AVRCP keys from the sink, the volume from the source. */
    const bt_classic_media_cmd_t keys[5] = { BTC_MEDIA_CMD_PLAY, BTC_MEDIA_CMD_PAUSE, BTC_MEDIA_CMD_STOP,
                                             BTC_MEDIA_CMD_NEXT, BTC_MEDIA_CMD_PREV };
    for (auto k : keys) {
        CHECK(btc_upper_avrcp_key(&snk.up, k), "key sent");
        pump();
    }
    CHECK(src.cmds == std::vector<int>({ 1, 2, 3, 4, 5 }), "the source got play, pause, stop, next, previous");
    int accepted = 0;
    for (const auto &e : snk.avrcp_evs) accepted += (e.id == BTC_AVRCP_EVT_KEY && e.value == 1u) ? 1 : 0;
    CHECK(accepted == 5, "each key accepted");
    btc_upper_set_volume(&src.up, 128u);
    pump();
    CHECK(snk.peer_vol == 128 && snk.up.current_vol_7bit == 64 && btc_upper_peer_sets_volume(&src.up),
          "SetAbsoluteVolume: the sink takes the level and the source knows");

    /* CLOSE by the initiator while streaming. */
    CHECK(btc_upper_request_close(&a.up), "CLOSE sent");
    pump();
    CHECK(btc_upper_sep_state(&src.up) == BTC_SEP_IDLE && btc_upper_sep_state(&snk.up) == BTC_SEP_IDLE &&
              !src.streaming && !snk.streaming && !src.has_cfg && !snk.has_cfg,
          "closed: both end points idle, configurations gone");
    CHECK(count_chans(src, BTC_CHAN_ROLE_AVDTP_MEDIA, BTC_CHAN_OPEN) == 0 &&
              count_chans(snk, BTC_CHAN_ROLE_AVDTP_MEDIA, BTC_CHAN_OPEN) == 0 &&
              count_chans(src, BTC_CHAN_ROLE_AVDTP_SIG) == 1,
          "the media channel went, the signalling channel stays");

    /* Set up again. The other side asked last to start the stream (and has not withdrawn it as the initiator did,
     * by closing): it starts it again as soon as the media channel is open, as upstream's source did. Then ABORT by
     * the other side. */
    src.ready = snk.ready = false;
    CHECK(btc_upper_setup_stream(&a.up), "setup again");
    pump();
    CHECK(src.ready && snk.ready && btc_upper_sep_state(&snk.up) == BTC_SEP_STREAMING && src.streaming &&
              snk.streaming,
          "open again, and started by the side that had asked to start");
    CHECK(btc_upper_request_abort(&b.up), "ABORT sent");
    pump();
    CHECK(btc_upper_sep_state(&src.up) == BTC_SEP_IDLE && btc_upper_sep_state(&snk.up) == BTC_SEP_IDLE &&
              count_chans(src, BTC_CHAN_ROLE_AVDTP_MEDIA, BTC_CHAN_OPEN) == 0,
          "aborted: idle, media channel released");
    CHECK(b.has_result(BTC_AVDTP_ABORT, 0), "ABORT accepted");

    /* Every signal went out and was answered somewhere. */
    const uint8_t signals[] = { BTC_AVDTP_DISCOVER, BTC_AVDTP_SET_CONFIGURATION, BTC_AVDTP_GET_CONFIGURATION,
                            BTC_AVDTP_RECONFIGURE, BTC_AVDTP_OPEN, BTC_AVDTP_START, BTC_AVDTP_CLOSE,
                            BTC_AVDTP_SUSPEND, BTC_AVDTP_ABORT, BTC_AVDTP_SECURITY_CONTROL };
    for (uint8_t sig : signals) {
        CHECK(src.sent_command(sig) || snk.sent_command(sig), "every AVDTP signal used");
    }
    CHECK(!delay || snk.sent_command(BTC_AVDTP_DELAYREPORT), "DELAYREPORT too");
    std::printf("  %-44s SNR 44.1 kHz %.1f dB, 48 kHz %.1f dB; %d L2CAP frames, %d AVDTP signalling, %d in "
                "fragments\n",
                rc.name, snr_out[0], snr_out[1], w.frames, w.sig_frames, w.sig_fragments);
    return 0;
}

static int test_back_to_back(void)
{
    const RunCase cases[] = {
        { "source initiates, delay reporting", false, true, 0 },
        { "sink initiates, delay reporting", true, true, 0 },
        { "source initiates, upstream's settings", false, false, 0 },
        { "source initiates, signalling MTU 6", false, true, 6 },
        { "sink initiates, signalling MTU 6", true, true, 6 },
    };
    for (const auto &rc : cases) {
        double snr[2] = { 0, 0 };
        if (run_back_to_back(rc, snr) != 0) {
            std::printf("  in case: %s\n", rc.name);
            return 1;
        }
    }
    return 0;
}

/* ========================================================================================================
 * 2. AVDTP against a scripted peer
 * ======================================================================================================== */

static const uint16_t kTheirSig = 0x0070, kTheirMedia = 0x0071, kTheirAvctp = 0x0072;

static Bytes avdtp(uint8_t label, uint8_t type, uint8_t sig, const Bytes &params = {})
{
    Bytes b = { (uint8_t)((label << 4) | type), sig };
    b.insert(b.end(), params.begin(), params.end());
    return b;
}

/* A command of the peer; the host's single answer (empty when it gave none or more). */
static Bytes ask(Host &h, uint16_t our_cid, uint8_t label, uint8_t sig, const Bytes &params = {})
{
    to_host(h, our_cid, avdtp(label, 0, sig, params));
    std::vector<Bytes> r = take(kTheirSig);
    return r.size() == 1 ? r[0] : Bytes();
}

static Bytes rej(uint8_t label, uint8_t sig, const Bytes &params)
{
    return avdtp(label, 3, sig, params);
}

static Bytes acc(uint8_t label, uint8_t sig, const Bytes &params = {})
{
    return avdtp(label, 2, sig, params);
}

static Bytes config(const uint8_t ie[4], const Bytes &more = {}, uint8_t acp = 0x04, uint8_t int_seid = 0x08)
{
    Bytes b = { acp, int_seid, 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, ie[0], ie[1], ie[2], ie[3] };
    b.insert(b.end(), more.begin(), more.end());
    return b;
}

static int test_avdtp_errors(void)
{
    Wire w;
    g_wire = &w;
    static Host h;
    h = Host();
    host_init(h, BTC_UPPER_SINK);
    btc_upper_set_scms_t(&h.up, false);
    const uint16_t sig = raw_open(h, 0x0019, kTheirSig);
    CHECK(sig != 0 && take(kTheirSig).empty(), "the sink accepts the signalling channel and waits as acceptor");

    /* DISCOVER and the capabilities */
    CHECK(ask(h, sig, 1, 0x01) == acc(1, 0x01, { 0x04, 0x08 }), "DISCOVER: SEID 1, audio, sink, not in use");
    CHECK(ask(h, sig, 2, 0x02) == rej(2, 0x02, { 0x11 }), "GET_CAPABILITIES without a SEID: bad length");
    CHECK(ask(h, sig, 3, 0x02, { 0x14 }) == rej(3, 0x02, { 0x12 }), "GET_CAPABILITIES of SEID 5: bad ACP SEID");
    CHECK(ask(h, sig, 4, 0x02, { 0x04 }) ==
              acc(4, 0x02, { 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0xFF, 0xFF, 0x02, 0x35 }),
          "GET_CAPABILITIES: every SBC format, bitpool 2..53, no delay reporting");
    CHECK(ask(h, sig, 5, 0x0C, { 0x04 }) ==
              acc(5, 0x0C, { 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0xFF, 0xFF, 0x02, 0x35, 0x08, 0x00 }),
          "GET_ALL_CAPABILITIES adds delay reporting");

    /* commands that need a configuration, in the idle state */
    CHECK(ask(h, sig, 6, 0x06, { 0x04 }) == rej(6, 0x06, { 0x31 }), "OPEN while idle: bad state");
    CHECK(ask(h, sig, 7, 0x07, { 0x04 }) == rej(7, 0x07, { 0x04, 0x31 }), "START while idle: SEID, bad state");
    CHECK(ask(h, sig, 8, 0x09, { 0x04 }) == rej(8, 0x09, { 0x04, 0x31 }), "SUSPEND while idle");
    CHECK(ask(h, sig, 9, 0x08, { 0x04 }) == rej(9, 0x08, { 0x31 }), "CLOSE while idle");
    CHECK(ask(h, sig, 10, 0x04, { 0x04 }) == rej(10, 0x04, { 0x31 }), "GET_CONFIGURATION while idle");
    CHECK(ask(h, sig, 11, 0x05, { 0x04, 0x07, 0x06, 0, 0, 0x21, 0x15, 2, 53 }) == rej(11, 0x05, { 0x00, 0x14 }),
          "RECONFIGURE while idle: SEP not in use");
    CHECK(ask(h, sig, 12, 0x0B, { 0x04 }) == rej(12, 0x0B, { 0x31 }), "SECURITY_CONTROL while idle");
    CHECK(ask(h, sig, 13, 0x0D, { 0x04, 0x00, 0x10 }) == rej(13, 0x0D, { 0x19 }), "a sink takes no delay reports");
    CHECK(ask(h, sig, 14, 0x0E) == avdtp(14, 1, 0x0E), "an unknown signal: general reject");
    CHECK(ask(h, sig, 15, 0x0A, { 0x14 }).empty() && take(kTheirSig).empty(), "ABORT of another SEID: ignored");

    /* configurations it cannot take */
    struct Bad {
        Bytes       params;
        Bytes       want; /* category, error */
        const char *what;
    } bad[] = {
        { { 0x04 }, { 0x00, 0x11 }, "too short" },
        { config(kIe44Joint, {}, 0x0C), { 0x00, 0x12 }, "another SEID" },
        { config((const uint8_t[]){ 0x31, 0x15, 2, 53 }), { 0x07, 0xC3 }, "two rates" },
        { config((const uint8_t[]){ 0x23, 0x15, 2, 53 }), { 0x07, 0xC5 }, "two channel modes" },
        { config((const uint8_t[]){ 0x21, 0x05, 2, 53 }), { 0x07, 0xDD }, "no block length" },
        { config((const uint8_t[]){ 0x21, 0x1D, 2, 53 }), { 0x07, 0xC7 }, "both subband counts" },
        { config((const uint8_t[]){ 0x21, 0x14, 2, 53 }), { 0x07, 0xC9 }, "no allocation method" },
        { config((const uint8_t[]){ 0x21, 0x15, 1, 53 }), { 0x07, 0xCB }, "minimum bitpool 1" },
        { config((const uint8_t[]){ 0x21, 0x15, 40, 30 }), { 0x07, 0xCB }, "minimum above maximum" },
        { config((const uint8_t[]){ 0x21, 0x15, 2, 60 }), { 0x07, 0xCE }, "maximum bitpool 60, above the 53 offered" },
        { { 0x04, 0x08, 0x01, 0x00, 0x07, 0x06, 0x00, 0x02, 0x80, 0x01, 0x02, 0x03 }, { 0x07, 0xC2 }, "AAC" },
        { { 0x04, 0x08, 0x01, 0x00, 0x07, 0x06, 0x00, 0x09, 0x21, 0x15, 2, 53 }, { 0x07, 0xC1 }, "codec type 9" },
        { { 0x04, 0x08, 0x01, 0x00, 0x07, 0x06, 0x10, 0x00, 0x21, 0x15, 2, 53 }, { 0x07, 0xC1 }, "video" },
        { config(kIe44Joint, { 0x09, 0x00 }), { 0x09, 0x17 }, "category 9" },
        { config(kIe44Joint, { 0x03, 0x03, 0x01, 0x10, 0x10 }), { 0x03, 0x29 }, "recovery" },
        { config(kIe44Joint, { 0x04, 0x02, 0x02, 0x00 }), { 0x04, 0x29 }, "SCMS-T, not offered" },
        { { 0x04, 0x08, 0x01, 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0x21, 0x15, 2, 53 }, { 0x01, 0x23 },
          "a media transport with a byte" },
        { { 0x04, 0x08, 0x07, 0x06, 0x00, 0x00, 0x21, 0x15, 2, 53 }, { 0x01, 0x23 }, "no media transport" },
        { { 0x04, 0x08, 0x01, 0x00 }, { 0x07, 0x29 }, "no codec" },
        { { 0x04, 0x08, 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0x21 }, { 0x07, 0x11 }, "a codec cut short" },
    };
    uint8_t label = 0;
    for (const auto &x : bad) {
        label = (uint8_t)((label + 1) & 0x0F);
        if (ask(h, sig, label, 0x03, x.params) != rej(label, 0x03, x.want)) {
            std::printf("FAIL: SET_CONFIGURATION, %s\n", x.what);
            return 1;
        }
    }
    CHECK(btc_upper_sep_state(&h.up) == BTC_SEP_IDLE && h.cfg_calls == 0, "none of them configured the sink");

    /* a configuration it takes; then the sink reports its delay */
    to_host(h, sig, avdtp(3, 0, 0x03, config(kIe44Joint, { 0x08, 0x00 })));
    std::vector<Bytes> r = take(kTheirSig);
    CHECK(r.size() == 2 && r[0] == acc(3, 0x03), "SET_CONFIGURATION accepted");
    CHECK(r[1].size() == 5 && (r[1][0] & 0x0F) == 0 && r[1][1] == 0x0D && r[1][2] == 0x08 &&
              ((r[1][3] << 8) | r[1][4]) == 1500,
          "and the sink's delay report follows, to the peer's SEID 2, 150 ms");
    to_host(h, sig, acc((uint8_t)(r[1][0] >> 4), 0x0D));
    CHECK(h.has_result(BTC_AVDTP_DELAYREPORT, 0) && h.has_cfg && h.cfg.delay_reporting && h.cfg.remote_seid == 2 &&
              h.cfg.sbc.freq == SBC_FREQ_44100 && h.cfg.sbc.mode == SBC_MODE_JOINT_STEREO,
          "configured, with delay reporting");
    CHECK(ask(h, sig, 4, 0x01) == acc(4, 0x01, { 0x06, 0x08 }), "DISCOVER now shows the end point in use");
    CHECK(ask(h, sig, 5, 0x03, config(kIe44Joint)) == rej(5, 0x03, { 0x00, 0x13 }), "a second SET_CONFIGURATION");
    CHECK(ask(h, sig, 6, 0x07, { 0x04 }) == rej(6, 0x07, { 0x04, 0x31 }), "START before OPEN");
    CHECK(ask(h, sig, 7, 0x05, { 0x04, 0x07, 0x06, 0, 0, 0x21, 0x15, 2, 53 }) == rej(7, 0x05, { 0x00, 0x31 }),
          "RECONFIGURE before OPEN: bad state");
    CHECK(ask(h, sig, 8, 0x04, { 0x04 }) ==
              acc(8, 0x04, { 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0x21, 0x15, 0x02, 0x35, 0x08, 0x00 }),
          "GET_CONFIGURATION: transport, codec, delay reporting");
    CHECK(ask(h, sig, 9, 0x06, { 0x04 }) == acc(9, 0x06), "OPEN");
    CHECK(ask(h, sig, 10, 0x06, { 0x04 }) == rej(10, 0x06, { 0x31 }), "OPEN twice");
    CHECK(ask(h, sig, 11, 0x07, { 0x04 }) == rej(11, 0x07, { 0x04, 0x31 }), "START before the media channel");
    const uint16_t media = raw_open(h, 0x0019, kTheirMedia);
    CHECK(media != 0 && h.ready, "the second AVDTP channel is the media channel");
    uint16_t refused = 0;
    CHECK(raw_open(h, 0x0019, 0x0079, 672, &refused) == 0 && refused == 0x0004, "a third: no resources");
    CHECK(ask(h, sig, 12, 0x07, { 0x04, 0x08 }) == rej(12, 0x07, { 0x08, 0x12 }), "START naming a SEID not ours");
    CHECK(ask(h, sig, 13, 0x07, { 0x04 }) == acc(13, 0x07) && h.streaming, "START");
    CHECK(ask(h, sig, 14, 0x07, { 0x04 }) == rej(14, 0x07, { 0x04, 0x31 }), "START while streaming");
    CHECK(ask(h, sig, 15, 0x05, { 0x04, 0x07, 0x06, 0, 0, 0x21, 0x15, 2, 53 }) == rej(15, 0x05, { 0x00, 0x31 }),
          "RECONFIGURE while streaming: bad state");
    CHECK(ask(h, sig, 0, 0x09, { 0x04 }) == acc(0, 0x09) && !h.streaming, "SUSPEND");
    CHECK(ask(h, sig, 1, 0x05, { 0x04, 0x01, 0x00 }) == rej(1, 0x05, { 0x01, 0x1A }),
          "RECONFIGURE of the transport: invalid capabilities");
    CHECK(ask(h, sig, 2, 0x05, { 0x04, 0x07, 0x06, 0, 0, 0x12, 0x15, 2, 0x40 }) == rej(2, 0x05, { 0x07, 0xCE }),
          "RECONFIGURE beyond the bitpool offered");
    const int cfgs = h.cfg_calls;
    CHECK(ask(h, sig, 3, 0x05, { 0x04, 0x07, 0x06, 0, 0, 0x12, 0x15, 2, 0x30 }) == acc(3, 0x05) &&
              h.cfg_calls == cfgs + 1 && h.cfg.sbc.freq == SBC_FREQ_48000 && h.cfg.sbc.mode == SBC_MODE_STEREO &&
              h.cfg.bitpool_max == 0x30 && h.cfg.delay_reporting,
          "RECONFIGURE to 48 kHz stereo");
    CHECK(ask(h, sig, 4, 0x0B, { 0x04, 0xAA }) == rej(4, 0x0B, { 0x19 }), "SECURITY_CONTROL without SCMS-T");

    /* ABORT: accepted; the end point waits for the media channel to go */
    CHECK(ask(h, sig, 5, 0x0A, { 0x04 }) == acc(5, 0x0A) && btc_upper_sep_state(&h.up) == BTC_SEP_ABORTING,
          "ABORT accepted");
    to_host(h, 1, { 0x06, 0x40, 4, 0, (uint8_t)media, (uint8_t)(media >> 8), (uint8_t)kTheirMedia, 0x00 });
    std::vector<Bytes> d = take(1);
    CHECK(d.size() == 1 && d[0][0] == 0x07 && btc_upper_sep_state(&h.up) == BTC_SEP_IDLE && !h.has_cfg,
          "idle once the peer released the media channel");

    /* Our commands: an answer that does not come is given up after BTC_AVDTP_RSP_TICKS. */
    CHECK(btc_upper_setup_stream(&h.up), "the sink sets up the stream itself");
    r = take(kTheirSig);
    CHECK(r.size() == 1 && r[0].size() == 2 && r[0][1] == 0x01, "DISCOVER sent");
    tick(h, BTC_AVDTP_RSP_TICKS - 1);
    CHECK(!h.has_result(BTC_AVDTP_DISCOVER, BTC_AVDTP_ERR_TIMEOUT), "still waiting");
    tick(h, 1);
    CHECK(h.has_result(BTC_AVDTP_DISCOVER, BTC_AVDTP_ERR_TIMEOUT), "then given up");
    CHECK(btc_upper_setup_stream(&h.up), "and tried again");
    r = take(kTheirSig);
    const uint8_t l1 = (uint8_t)(r[0][0] >> 4);
    to_host(h, sig, acc(l1, 0x01, { 0x08, 0x00, 0x04, 0x00 })); /* SEID 2 audio source, SEID 1 audio source */
    r = take(kTheirSig);
    CHECK(r.size() == 1 && r[0][1] == 0x0C && r[0][2] == 0x08, "GET_ALL_CAPABILITIES of the first source");
    to_host(h, sig, avdtp((uint8_t)(r[0][0] >> 4), 1, 0x0C)); /* general reject: an AVDTP 1.2 peer */
    r = take(kTheirSig);
    CHECK(r.size() == 1 && r[0][1] == 0x02 && r[0][2] == 0x08, "then GET_CAPABILITIES of the same one");
    to_host(h, sig, acc((uint8_t)(r[0][0] >> 4), 0x02, { 0x01, 0x00, 0x07, 0x06, 0x00, 0x02, 0x80, 0x01, 0x02, 0x03 }));
    r = take(kTheirSig);
    CHECK(r.size() == 1 && r[0][1] == 0x02 && r[0][2] == 0x04, "AAC only: the next end point");
    to_host(h, sig, acc((uint8_t)(r[0][0] >> 4), 0x02,
                        { 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0x31, 0xB5, 0x02, 0x40, 0x04, 0x02, 0x02, 0x00 }));
    r = take(kTheirSig);
    CHECK(r.size() == 1 && r[0] == avdtp((uint8_t)(r[0][0] >> 4), 0, 0x03,
                                         { 0x04, 0x04, 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0x21, 0x15, 0x02, 0x35 }),
          "SET_CONFIGURATION: 44.1 kHz, joint stereo, 16 blocks, 8 subbands, loudness, bitpool 2..53; no SCMS-T");
    to_host(h, sig, rej((uint8_t)(r[0][0] >> 4), 0x03, { 0x07, 0xC4 }));
    CHECK(h.has_result(BTC_AVDTP_SET_CONFIGURATION, 0xC4) && h.has_result(BTC_AVDTP_SET_CONFIGURATION, 0x29),
          "a refused configuration with no end point left: reported");
    return 0;
}

/* Signalling messages that come in fragments, and messages of ours that go in fragments. */
static int test_avdtp_fragments(void)
{
    Wire w;
    g_wire = &w;
    static Host h;
    h = Host();
    host_init(h, BTC_UPPER_SINK);
    btc_upper_set_scms_t(&h.up, true);
    const uint16_t sig = raw_open(h, 0x0019, kTheirSig);

    /* SET_CONFIGURATION with SCMS-T and delay reporting, 18 bytes, in packets of at most 8 */
    const Bytes params = config(kIe44Joint, { 0x04, 0x02, 0x02, 0x00, 0x08, 0x00 });
    to_host(h, sig, { 0x74 /* label 7, start, command */, 4, 0x03, params[0], params[1], params[2], params[3],
                      params[4] });
    to_host(h, sig, { 0x78, params[5], params[6], params[7], params[8], params[9], params[10], params[11] });
    to_host(h, sig, { 0x78, params[12], params[13], params[14], params[15] });
    CHECK(take(kTheirSig).empty(), "nothing before the end packet");
    to_host(h, sig, { 0x7C, params[16], params[17] });
    std::vector<Bytes> r = take(kTheirSig);
    CHECK(r.size() == 2 && r[0] == acc(7, 0x03) && h.cfg.scms_t && h.cfg.delay_reporting,
          "the message put together and taken: SCMS-T and delay reporting configured");

    /* broken sequences are dropped without an answer */
    to_host(h, sig, { 0x18, 0x04 });
    CHECK(take(kTheirSig).empty(), "a continue packet with no start");
    to_host(h, sig, { 0x24, 3, 0x04, 0x04 });
    to_host(h, sig, { 0x2C, 0x00 });
    CHECK(take(kTheirSig).empty(), "an end packet before the number of packets announced");
    to_host(h, sig, { 0x34, 2, 0x04 });
    to_host(h, sig, { 0x4C, 0x04 });
    CHECK(take(kTheirSig).empty(), "an end packet with another label");
    to_host(h, sig, { 0x54, 2, 0x04 });
    to_host(h, sig, { 0x5C, 0x04 });
    r = take(kTheirSig);
    CHECK(r.size() == 1 && r[0] == acc(5, 0x04, { 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0x21, 0x15, 0x02, 0x35, 0x04,
                                                  0x02, 0x02, 0x00, 0x08, 0x00 }),
          "GET_CONFIGURATION in two packets: answered");
    Bytes big = { 0x64, 12, 0x0B, 0x04 };
    big.resize(4 + 20, 0xAA);
    to_host(h, sig, big);
    for (int i = 0; i < 10; i++) {
        Bytes cont = { 0x68 };
        cont.resize(21, 0xBB);
        to_host(h, sig, cont);
    }
    to_host(h, sig, { 0x6C, 0xCC });
    r = take(kTheirSig);
    CHECK(r.size() == 1 && r[0] == rej(6, 0x0B, { 0x11 }), "a message longer than the buffer: bad length");
    to_host(h, sig, { 0x84, 2, 0x0B, 0x04, 0x01 });
    to_host(h, sig, { 0x8C, 0x02 });
    r = take(kTheirSig);
    CHECK(r.size() == 1 && r[0] == acc(8, 0x0B, { 0x01, 0x02 }), "SECURITY_CONTROL with SCMS-T: data echoed");

    /* our answers in fragments: a peer MTU of 8 */
    for (auto &c : h.up.chans) {
        if (c.role == BTC_CHAN_ROLE_AVDTP_SIG) c.remote_mtu = 8;
    }
    to_host(h, sig, avdtp(9, 0, 0x0C, { 0x04 }));
    r = take(kTheirSig);
    const Bytes caps = { 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0xFF, 0xFF,
                         0x02, 0x35, 0x04, 0x02, 0x02, 0x00, 0x08, 0x00 };
    CHECK(r.size() == 3 && r[0].size() == 8 && r[0][0] == 0x96 && r[0][1] == 3 && r[0][2] == 0x0C &&
              r[1][0] == 0x9A && r[2][0] == 0x9E,
          "GET_ALL_CAPABILITIES answered in a start, a continue and an end packet");
    Bytes joined(r[0].begin() + 3, r[0].end());
    joined.insert(joined.end(), r[1].begin() + 1, r[1].end());
    joined.insert(joined.end(), r[2].begin() + 1, r[2].end());
    CHECK(joined == caps && r[1].size() <= 8 && r[2].size() <= 8, "which put together are the capabilities");
    return 0;
}

/* ========================================================================================================
 * 3. SDP records of a sink
 * ======================================================================================================== */

struct Elem {
    uint8_t      type;
    uint32_t     value;   /* integers, 16/32-bit UUIDs */
    std::vector<Elem> seq;
};

/* One data element at p (sequences, unsigned integers, UUIDs of 16 and 32 bits). */
static size_t parse_elem(const uint8_t *p, size_t n, Elem *out)
{
    if (n < 1) return 0;
    const uint8_t type = p[0] >> 3, size = p[0] & 7;
    out->type = type;
    out->value = 0;
    out->seq.clear();
    size_t hdr = 1, len = 0;
    if (type == 6) {
        if (size == 5 && n >= 2) { len = p[1]; hdr = 2; }
        else if (size == 6 && n >= 3) { len = (size_t)(p[1] << 8 | p[2]); hdr = 3; }
        else return 0;
        if (hdr + len > n) return 0;
        for (size_t at = hdr; at < hdr + len;) {
            Elem e;
            const size_t used = parse_elem(&p[at], hdr + len - at, &e);
            if (!used) return 0;
            out->seq.push_back(e);
            at += used;
        }
        return hdr + len;
    }
    len = size == 1 ? 2 : size == 2 ? 4 : size == 0 ? 1 : 0;
    if (!len || 1 + len > n) return 0;
    for (size_t i = 0; i < len; i++) out->value = out->value << 8 | p[1 + i];
    return 1 + len;
}

static const Elem *attr(const Elem &rec, uint16_t id)
{
    for (size_t i = 0; i + 1 < rec.seq.size(); i += 2) {
        if (rec.seq[i].value == id) return &rec.seq[i + 1];
    }
    return nullptr;
}

/* An SDP request of the peer; the answer's PDU. */
static Bytes sdp_ask(Host &h, uint16_t cid, uint8_t pdu, const Bytes &params)
{
    Bytes req = { pdu, 0x00, 0x42, (uint8_t)(params.size() >> 8), (uint8_t)params.size() };
    req.insert(req.end(), params.begin(), params.end());
    to_host(h, cid, req);
    std::vector<Bytes> r = take(0x0060);
    return r.size() == 1 ? r[0] : Bytes();
}

static int test_sdp_sink(void)
{
    Wire w;
    g_wire = &w;
    static Host h;
    h = Host();
    host_init(h, BTC_UPPER_SINK);
    const uint16_t cid = raw_open(h, 0x0001, 0x0060, 48);
    CHECK(cid != 0, "SDP channel with an MTU of 48");

    /* Everything of every record holding L2CAP, at most 32 bytes a part. */
    const Bytes pattern = { 0x35, 0x03, 0x19, 0x01, 0x00 }, every = { 0x35, 0x05, 0x0A, 0x00, 0x00, 0xFF, 0xFF };
    Bytes whole, state = { 0x00 };
    int parts = 0;
    for (;;) {
        Bytes params = pattern;
        params.insert(params.end(), { 0x00, 0x20 });
        params.insert(params.end(), every.begin(), every.end());
        params.insert(params.end(), state.begin(), state.end());
        const Bytes r = sdp_ask(h, cid, 0x06, params);
        CHECK(r.size() >= 8 && r.size() <= 48 && r[0] == 0x07, "a part of the answer within the MTU");
        const size_t count = (size_t)(r[5] << 8 | r[6]);
        CHECK(count <= 32 && 7 + count < r.size(), "at most 32 attribute bytes");
        whole.insert(whole.end(), r.begin() + 7, r.begin() + 7 + (long)count);
        state.assign(r.begin() + 7 + (long)count, r.end());
        parts++;
        if (state[0] == 0) break;
        CHECK(parts < 20, "the continuation ends");
    }
    Elem all;
    CHECK(parse_elem(whole.data(), whole.size(), &all) == whole.size() && all.seq.size() == 3,
          "the parts make one well-formed answer with three records");

    struct Want {
        uint32_t handle;
        std::vector<uint32_t> classes;
        uint32_t psm, proto, proto_ver, profile_ver, features;
    } want[3] = {
        { 0x00010003, { 0x110B }, 0x0019, 0x0019, 0x0103, 0x0103, 0x0003 },
        { 0x00010004, { 0x110E, 0x110F }, 0x0017, 0x0017, 0x0104, SOFTBR_WITH_COVER_ART ? 0x0106 : 0x0105, 0x0001 },
        { 0x00010005, { 0x110C }, 0x0017, 0x0017, 0x0104, SOFTBR_WITH_COVER_ART ? 0x0106 : 0x0105, 0x0002 },
    };
    for (int i = 0; i < 3; i++) {
        const Elem &rec = all.seq[(size_t)i];
        const Elem *handle = attr(rec, 0x0000), *classes = attr(rec, 0x0001), *proto = attr(rec, 0x0004),
                   *browse = attr(rec, 0x0005), *profile = attr(rec, 0x0009), *features = attr(rec, 0x0311);
        CHECK(handle && classes && proto && browse && profile && features, "every attribute there");
        CHECK(handle->value == want[i].handle, "the record handle");
        CHECK(classes->seq.size() == want[i].classes.size(), "the service classes");
        for (size_t k = 0; k < classes->seq.size(); k++) CHECK(classes->seq[k].value == want[i].classes[k], "class");
        CHECK(proto->seq.size() == 2 && proto->seq[0].seq[0].value == 0x0100 &&
                  proto->seq[0].seq[1].value == want[i].psm && proto->seq[1].seq[0].value == want[i].proto &&
                  proto->seq[1].seq[1].value == want[i].proto_ver,
              "L2CAP with the PSM, then AVDTP 1.3 or AVCTP 1.4");
        CHECK(browse->seq.size() == 1 && browse->seq[0].value == 0x1002, "in the public browse group");
        CHECK(profile->seq.size() == 1 && profile->seq[0].seq[0].value == (i == 0 ? 0x110Du : 0x110Eu) &&
                  profile->seq[0].seq[1].value == want[i].profile_ver,
              "A2DP 1.3, AVRCP 1.5 or, with cover art, 1.6");
        CHECK(features->value == (want[i].features | (SOFTBR_WITH_BROWSING && i == 1 ? 0x40u : 0u) | (SOFTBR_WITH_COVER_ART && i == 1 ? 0x200u : 0u)), "supported features: headphone and speaker; category 1; 2");
    }

    /* Service search: handles. */
    Bytes r = sdp_ask(h, cid, 0x02, { 0x35, 0x03, 0x19, 0x11, 0x0E, 0x00, 0x10, 0x00 });
    CHECK(r == Bytes({ 0x03, 0x00, 0x42, 0x00, 0x0D, 0x00, 0x02, 0x00, 0x02, 0x00, 0x01, 0x00, 0x04, 0x00, 0x01, 0x00,
                       0x05, 0x00 }),
          "A/V Remote Control: the controller and the target");
    r = sdp_ask(h, cid, 0x02, { 0x35, 0x03, 0x19, 0x11, 0x0B, 0x00, 0x10, 0x00 });
    CHECK(r.size() == 14 && r[6] == 1 && r[12] == 0x03, "AudioSink: one record");
    r = sdp_ask(h, cid, 0x02, { 0x35, 0x03, 0x19, 0x11, 0x0A, 0x00, 0x10, 0x00 });
    CHECK(r.size() == 10 && r[6] == 0, "AudioSource: none on a sink");

    /* Service attribute of the controller's record, 16 bytes a part. */
    Bytes rec;
    state = { 0x00 };
    for (int i = 0; i < 10; i++) {
        Bytes params = { 0x00, 0x01, 0x00, 0x04, 0x00, 0x10 };
        params.insert(params.end(), every.begin(), every.end());
        params.insert(params.end(), state.begin(), state.end());
        r = sdp_ask(h, cid, 0x04, params);
        CHECK(r.size() > 8 && r[0] == 0x05, "an attribute answer");
        const size_t count = (size_t)(r[5] << 8 | r[6]);
        CHECK(count <= 16, "at most 16 bytes");
        rec.insert(rec.end(), r.begin() + 7, r.begin() + 7 + (long)count);
        state.assign(r.begin() + 7 + (long)count, r.end());
        if (state[0] == 0) break;
    }
    Elem one;
    CHECK(parse_elem(rec.data(), rec.size(), &one) == rec.size() && attr(one, 0x0000)->value == 0x00010004 &&
              attr(one, 0x0311)->value == (1u | (SOFTBR_WITH_BROWSING ? 0x40u : 0u) | (SOFTBR_WITH_COVER_ART ? 0x200u : 0u)),
          "the controller's record, put together from its parts");
    r = sdp_ask(h, cid, 0x04, { 0x00, 0x01, 0x00, 0x04, 0x00, 0x10, 0x35, 0x03, 0x09, 0x00, 0x00, 0x02, 0x00, 0x40 });
    CHECK(r == Bytes({ 0x01, 0x00, 0x42, 0x00, 0x02, 0x00, 0x05 }), "a continuation state past the end: error 5");

    /* The source's server, for comparison: no AudioSink record there. */
    static Host s;
    s = Host();
    host_init(s, BTC_UPPER_SOURCE);
    const uint16_t scid = raw_open(s, 0x0001, 0x0060);
    r = sdp_ask(s, scid, 0x02, { 0x35, 0x03, 0x19, 0x11, 0x0B, 0x00, 0x10, 0x00 });
    CHECK(r.size() == 10 && r[6] == 0, "a source has no AudioSink record");
    return 0;
}

/* ========================================================================================================
 * 4. AVRCP of a sink against a scripted peer
 * ======================================================================================================== */

static int test_avrcp_sink(void)
{
    Wire w;
    g_wire = &w;
    static Host h;
    h = Host();
    host_init(h, BTC_UPPER_SINK);
    const uint16_t cid = raw_open(h, 0x0017, kTheirAvctp);
    CHECK(cid != 0 && h.avrcp, "the sink accepts AVCTP");
    std::vector<Bytes> r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0] == vendor((uint8_t)(r[0][0] & 0xF0), 0x01, 0x10, { 0x03 }),
          "the controller asks which events the target notifies");

    /* -- controller -- */
    const uint8_t gl = (uint8_t)(r[0][0] & 0xF0);
    to_host(h, cid, vendor(gl | 0x02, 0x0C, 0x10, { 0x03, 0x04, 0x01, 0x02, 0x05, 0x0D }));
    r = take(kTheirAvctp);
    CHECK(r.size() == 3 && r[0][9] == 0x31 && r[0][13] == 0x01 && r[1][13] == 0x02 && r[2][13] == 0x05 &&
              r[2][17] == 1 && r[0][3] == 0x03,
          "it registers for the play status, the track and the position (each second)");
    CHECK(!h.avrcp_evs.empty() && h.avrcp_evs[0].id == BTC_AVRCP_EVT_EVENTS && h.avrcp_evs[0].value == 0x2026u,
          "and reports the target's events");
    const uint8_t l_status = (uint8_t)(r[0][0] & 0xF0), l_track = (uint8_t)(r[1][0] & 0xF0),
                  l_pos = (uint8_t)(r[2][0] & 0xF0);
    h.avrcp_evs.clear();
    to_host(h, cid, vendor(l_status | 0x02, 0x0F, 0x31, { 0x01, 0x01 }));
    to_host(h, cid, vendor(l_pos | 0x02, 0x0F, 0x31, { 0x05, 0x00, 0x00, 0x04, 0xD2 }));
    to_host(h, cid, vendor(l_track | 0x02, 0x0F, 0x31, { 0x02, 0, 0, 0, 0, 0, 0, 0, 0 }));
    r = take(kTheirAvctp);
    CHECK(h.avrcp_evs.size() == 3 && h.avrcp_evs[0].id == BTC_AVRCP_EVT_PLAY_STATUS && h.avrcp_evs[0].value == 1 &&
              h.avrcp_evs[1].id == BTC_AVRCP_EVT_POSITION && h.avrcp_evs[1].value == 1234 &&
              h.avrcp_evs[2].id == BTC_AVRCP_EVT_TRACK && h.avrcp_evs[2].value == 0,
          "interim answers: playing, at 1.234 s, a track");
    CHECK(r.size() == 1 && r[0][9] == 0x20 && r[0][3] == 0x01 && r[0][21] == 7 && r[0].size() == 13 + 37,
          "for the track it asks the seven attributes");
    h.avrcp_evs.clear();
    Bytes attrs = { 3 };
    auto add = [&attrs](uint32_t id, const char *v) {
        const size_t n = std::strlen(v);
        attrs.insert(attrs.end(), { 0, 0, 0, (uint8_t)id, 0x00, 0x6A, (uint8_t)(n >> 8), (uint8_t)n });
        attrs.insert(attrs.end(), v, v + n);
    };
    add(1, "Test Tone");
    add(2, "Signal Generator");
    add(7, "180000");
    to_host(h, cid, vendor((uint8_t)(r[0][0] & 0xF0) | 0x02, 0x0C, 0x20, attrs));
    CHECK(h.avrcp_evs.size() == 3 && h.avrcp_evs[0].attr == 1 && h.avrcp_evs[0].text == "Test Tone" &&
              h.avrcp_evs[1].text == "Signal Generator" && h.avrcp_evs[2].attr == 7 &&
              h.avrcp_evs[2].text == "180000",
          "the attributes, each with its text");
    h.avrcp_evs.clear();
    to_host(h, cid, vendor(l_status | 0x02, 0x0D, 0x31, { 0x01, 0x02 }));
    r = take(kTheirAvctp);
    CHECK(h.avrcp_evs.size() == 1 && h.avrcp_evs[0].value == 2, "a change: paused");
    CHECK(r.size() == 1 && r[0][9] == 0x31 && r[0][13] == 0x01, "and it registers for the next change");
    to_host(h, cid, vendor(l_track | 0x02, 0x0D, 0x31, { 0x02, 0, 0, 0, 0, 0, 0, 0, 7 }));
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0][9] == 0x31 && r[0][13] == 0x02 && h.avrcp_evs.size() == 2 &&
              h.avrcp_evs[1].id == BTC_AVRCP_EVT_TRACK && h.avrcp_evs[1].value == 7,
          "a new track: told, and the registration renewed");
    to_host(h, cid, vendor((uint8_t)(r[0][0] & 0xF0) | 0x02, 0x0F, 0x31, { 0x02, 0, 0, 0, 0, 0, 0, 0, 7 }));
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0][9] == 0x20 && h.avrcp_evs.size() == 2, "then its attributes asked for, and not told twice");
    to_host(h, cid, vendor((uint8_t)(r[0][0] & 0xF0) | 0x02, 0x0C, 0x20, attrs, 1 /* start of several parts */));
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0][9] == 0x41 && r[0][13] == 0x20, "a split answer: the rest is declined");
    to_host(h, cid, vendor(l_pos | 0x02, 0x0A, 0x31, { 0x01 })); /* the error code, not the event */
    CHECK((h.up.avrcp_regs & (1u << 5)) == 0, "a rejected registration is forgotten");
    CHECK(btc_upper_avrcp_get_track(&h.up) && take(kTheirAvctp).size() == 2, "the track and its position asked for");
    h.avrcp_evs.clear();
    CHECK(btc_upper_avrcp_key(&h.up, BTC_MEDIA_CMD_NEXT), "a key");
    r = take(kTheirAvctp);
    CHECK(r.size() == 2 && r[0].size() == 8 && r[0][5] == 0x7C && r[0][6] == 0x4B && r[1][6] == 0xCB && r[0][3] == 0,
          "pressed and released");
    Bytes ok = r[0];
    ok[0] |= 0x02;
    ok[3] = 0x09;
    to_host(h, cid, ok);
    CHECK(h.avrcp_evs.size() == 1 && h.avrcp_evs[0].id == BTC_AVRCP_EVT_KEY && h.avrcp_evs[0].attr == 4 &&
              h.avrcp_evs[0].value == 1,
          "the key's answer: accepted");

    /* -- volume target -- */
    to_host(h, cid, vendor(0x30, 0x01, 0x10, { 0x03 }));
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0] == vendor(0x32, 0x0C, 0x10, { 0x03, 0x01, 0x0D }), "the target notifies the volume");
    to_host(h, cid, vendor(0x40, 0x01, 0x10, { 0x02 }));
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0] == vendor(0x42, 0x0C, 0x10, { 0x02, 0x01, 0x00, 0x19, 0x58 }), "its company ID");
    to_host(h, cid, vendor(0x50, 0x01, 0x10, { 0x05 }));
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0] == vendor(0x52, 0x0A, 0x10, { 0x01 }), "another capability: invalid parameter");
    to_host(h, cid, vendor(0x60, 0x03, 0x31, { 0x0D, 0, 0, 0, 0 }));
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0] == vendor(0x62, 0x0F, 0x31, { 0x0D, 0x64 }), "registration: interim, volume 100");
    btc_upper_set_volume(&h.up, 200u);
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0] == vendor(0x62, 0x0D, 0x31, { 0x0D, 100 }),
          "the sink's own change: CHANGED with the registration's label, and no SetAbsoluteVolume");
    btc_upper_set_volume(&h.up, 10u);
    CHECK(take(kTheirAvctp).empty(), "without a registration, nothing");
    to_host(h, cid, vendor(0x70, 0x00, 0x50, { 0x40 }));
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0] == vendor(0x72, 0x09, 0x50, { 0x40 }) && h.peer_vol == 128,
          "SetAbsoluteVolume: accepted, the level reported");
    to_host(h, cid, vendor(0x80, 0x03, 0x31, { 0x01, 0, 0, 0, 0 }));
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0] == vendor(0x82, 0x0A, 0x31, { 0x01 }), "another event: invalid parameter");
    to_host(h, cid, vendor(0x90, 0x01, 0x15, {}));
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0] == vendor(0x92, 0x0A, 0x15, { 0x00 }), "another PDU: invalid command");
    to_host(h, cid, { 0xA0, 0x11, 0x0E, 0x00, 0x48, 0x7C, 0x41, 0x00 });
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0] == Bytes({ 0xA2, 0x11, 0x0E, 0x09, 0x48, 0x7C, 0x41, 0x00 }) && !h.cmds.empty() &&
              h.cmds.back() == BTC_MEDIA_CMD_VOL_UP,
          "volume up: accepted and reported");
    to_host(h, cid, { 0xB0, 0x11, 0x0E, 0x00, 0x48, 0x7C, 0x44, 0x00 });
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0][3] == 0x08, "play, to a sink: not implemented");
    to_host(h, cid, { 0xC0, 0x11, 0x0E, 0x01, 0xFF, 0x30, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF });
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0][3] == 0x0C && r[0][5] == 0x30 && r[0][7] == 0x48, "UNIT INFO: a panel");
    to_host(h, cid, { 0xD0, 0x11, 0x1F, 0x01 });
    r = take(kTheirAvctp);
    CHECK(r.size() == 1 && r[0] == Bytes({ 0xD3, 0x11, 0x1F }), "another profile: invalid PID");
    return 0;
}

/* ========================================================================================================
 * 5. The media path
 * ======================================================================================================== */

struct Got {
    std::vector<Bytes>    frames;
    std::vector<uint32_t> ts;
};

static Bytes rtp(uint16_t seq, uint32_t ts, uint8_t ph, const Bytes &payload, uint8_t first = 0x80,
                 const Bytes &between = {})
{
    Bytes p = { first, 0x60, (uint8_t)(seq >> 8), (uint8_t)seq, (uint8_t)(ts >> 24), (uint8_t)(ts >> 16),
                (uint8_t)(ts >> 8), (uint8_t)ts, 1, 2, 3, 4 };
    p.insert(p.end(), between.begin(), between.end());
    p.push_back(ph);
    p.insert(p.end(), payload.begin(), payload.end());
    return p;
}

static int test_media_rx(void)
{
    static sbc_enc_t enc;
    const sbc_params_t prm = { SBC_FREQ_44100, 16, SBC_MODE_JOINT_STEREO, SBC_ALLOC_LOUDNESS, 8, 53 };
    sbc_enc_init(&enc, &prm);
    std::vector<Bytes> fr(8, Bytes(119));
    int16_t pcm[256];
    for (int i = 0; i < 8; i++) {
        for (int k = 0; k < 256; k++) pcm[k] = (int16_t)(1000 * std::sin(0.01 * (i * 256 + k)));
        CHECK(sbc_encode_frame(&enc, pcm, 2, fr[(size_t)i].data(), 119) == 119, "frame");
    }
    uint16_t samples = 0;
    CHECK(btc_sbc_frame_bytes(fr[0].data(), 4, &samples) == 119 && samples == 128, "frame length from its header");

    static btc_media_rx_t rx;
    Got g;
    btc_media_rx_init(&rx, [](void *c, const uint8_t *f, uint16_t n, uint32_t ts) {
        static_cast<Got *>(c)->frames.emplace_back(f, f + n);
        static_cast<Got *>(c)->ts.push_back(ts);
    }, &g);
    auto feed = [&](const Bytes &p) { btc_media_rx_feed(&rx, p.data(), (uint16_t)p.size()); };
    Bytes three = fr[0];
    three.insert(three.end(), fr[1].begin(), fr[1].end());
    three.insert(three.end(), fr[2].begin(), fr[2].end());

    feed(rtp(100, 5000, 3, three));
    CHECK(g.frames.size() == 3 && g.frames[2] == fr[2] && g.ts == std::vector<uint32_t>({ 5000, 5128, 5256 }),
          "three whole frames, each with its timestamp");
    feed(rtp(104, 6000, 1, fr[3]));
    CHECK(rx.st.lost == 3 && g.frames.size() == 4, "three packets missing by the sequence numbers");
    feed(rtp(102, 5800, 1, fr[3]));
    CHECK(rx.st.late == 1 && g.frames.size() == 4, "an older packet: late, dropped");

    /* CSRC list, header extension and padding */
    Bytes padded = fr[4];
    padded.insert(padded.end(), { 0, 0, 0, 4 });
    feed(rtp(105, 6128, 1, padded, 0xB2 /* V2, P, X, CC 2 */,
             { 9, 9, 9, 9, 8, 8, 8, 8, 0xBE, 0xDE, 0x00, 0x01, 7, 7, 7, 7 }));
    CHECK(g.frames.size() == 5 && g.frames[4] == fr[4] && rx.st.bad == 0, "past CSRCs, extension and padding");

    /* one frame in three fragments */
    const Bytes &f5 = fr[5];
    feed(rtp(106, 7000, 0xC3, Bytes(f5.begin(), f5.begin() + 50)));
    feed(rtp(107, 7000, 0x82, Bytes(f5.begin() + 50, f5.begin() + 100)));
    CHECK(g.frames.size() == 5, "not before the last fragment");
    feed(rtp(108, 7000, 0xA1, Bytes(f5.begin() + 100, f5.end())));
    CHECK(g.frames.size() == 6 && g.frames[5] == f5 && g.ts[5] == 7000, "a fragmented frame put together");
    feed(rtp(109, 7128, 0xC3, Bytes(f5.begin(), f5.begin() + 50)));
    feed(rtp(111, 7128, 0xA1, Bytes(f5.begin() + 100, f5.end())));
    CHECK(g.frames.size() == 6 && rx.st.frag_dropped == 1 && rx.st.lost == 4,
          "a fragment lost: the frame is given up");
    feed(rtp(112, 7256, 0xC3, Bytes(f5.begin(), f5.begin() + 50)));
    feed(rtp(113, 7256, 0xA1, Bytes(f5.begin() + 50, f5.end())));
    CHECK(g.frames.size() == 6 && rx.st.frag_dropped == 2, "a fragment count out of step: given up");
    feed(rtp(114, 7384, 2, fr[6]));
    CHECK(g.frames.size() == 7 && rx.st.bad == 1, "a packet with one frame less than it says: that frame taken");
    Bytes v1 = rtp(115, 7512, 1, fr[7]);
    v1[0] = 0x40;
    feed(v1);
    CHECK(rx.st.bad == 2 && g.frames.size() == 7, "RTP version 1: dropped");

    /* SCMS-T: a content protection byte first */
    btc_media_rx_set_scms_t(&rx, true);
    Bytes cp = rtp(201, 9128, 0x00 /* in the place of the payload header: the SCMS-T byte */, {});
    cp.push_back(1); /* then the payload header: one frame */
    cp.insert(cp.end(), fr[7].begin(), fr[7].end());
    const size_t before = g.frames.size();
    feed(cp);
    CHECK(g.frames.size() == before + 1 && g.frames.back() == fr[7], "with SCMS-T the frame is found after its byte");
    std::printf("  media path: %u packets, %u frames, %u lost, %u late, %u bad, %u fragmented frames dropped\n",
                rx.st.packets, rx.st.frames, rx.st.lost, rx.st.late, rx.st.bad, rx.st.frag_dropped);
    return 0;
}

/* ========================================================================================================
 * 6. L2CAP as acceptor, and the acceptor's own steps
 * ======================================================================================================== */

static int test_l2cap_acceptor(void)
{
    Wire w;
    g_wire = &w;
    static Host h;
    h = Host();
    host_init(h, BTC_UPPER_SINK);
    uint16_t res = 0;
    CHECK(raw_open(h, 0x0003, 0x0050, 672, &res) == 0 && res == 0x0002, "RFCOMM: PSM not supported");
    CHECK(raw_open(h, 0x0001, 0x0051) != 0 && raw_open(h, 0x0001, 0x0052) != 0, "two SDP channels");
    const uint16_t avctp = raw_open(h, 0x0017, kTheirAvctp);
    CHECK(avctp != 0 && raw_open(h, 0x0017, 0x0053, 672, &res) == 0 && res == 0x0004,
          "AVCTP: one channel, a second refused with no resources");
    take(kTheirAvctp);

    /* configuration options */
    to_host(h, 1, { 0x02, 0x41, 4, 0, 0x19, 0x00, 0x54, 0x00 });
    std::vector<Bytes> r = take(1);
    CHECK(r.size() == 2 && r[0][0] == 0x03 && r[0][8] == 0, "AVDTP signalling accepted");
    const uint16_t sig = rd_le(r[0], 4);
    to_host(h, 1, { 0x04, 0x42, 8, 0, (uint8_t)sig, (uint8_t)(sig >> 8), 0, 0, 0x09, 0x02, 0xAB, 0xCD });
    r = take(1);
    CHECK(r.size() == 1 && r[0] == Bytes({ 0x05, 0x42, 10, 0, 0x54, 0x00, 0x00, 0x00, 0x03, 0x00, 0x09, 0x02, 0xAB,
                                           0xCD }),
          "an unknown option: refused and listed");
    to_host(h, 1, { 0x04, 0x43, 8, 0, (uint8_t)sig, (uint8_t)(sig >> 8), 0, 0, 0x89, 0x02, 0xAB, 0xCD });
    r = take(1);
    CHECK(r.size() == 1 && r[0][8] == 0x00, "the same as a hint: ignored, success");

    /* commands it does not know, a channel it does not have */
    to_host(h, 1, { 0x11, 0x44, 0, 0 });
    r = take(1);
    CHECK(r.size() == 1 && r[0] == Bytes({ 0x01, 0x44, 2, 0, 0x00, 0x00 }), "an unknown command: not understood");
    to_host(h, 1, { 0x06, 0x45, 4, 0, 0x7F, 0x00, 0x55, 0x00 });
    r = take(1);
    CHECK(r.size() == 1 && r[0] == Bytes({ 0x01, 0x45, 6, 0, 0x02, 0x00, 0x7F, 0x00, 0x55, 0x00 }),
          "disconnecting an unknown channel: invalid CID");
    return 0;
}

/* An acceptor whose peer opens the channels but does nothing more takes over after BTC_UPPER_ACP_WAIT_TICKS. Our
 * AVCTP request crossing the peer's: the peer's is used and ours closed. */
static int test_acceptor_takes_over(void)
{
    Wire w;
    g_wire = &w;
    static Host h;
    h = Host();
    host_init(h, BTC_UPPER_SINK);
    const uint16_t sig = raw_open(h, 0x0019, kTheirSig);
    tick(h, BTC_UPPER_ACP_WAIT_TICKS - 1);
    CHECK(take(kTheirSig).empty(), "waiting for the peer");
    tick(h, 1);
    std::vector<Bytes> r = take(kTheirSig);
    CHECK(r.size() == 1 && r[0][1] == 0x01, "then DISCOVER of its own");
    to_host(h, sig, acc((uint8_t)(r[0][0] >> 4), 0x01, {})); /* no end points: nothing to set up */
    CHECK(h.has_result(BTC_AVDTP_SET_CONFIGURATION, 0x29), "nothing to configure: reported");

    to_host(h, sig, avdtp(1, 0, 0x03, config(kIe44Joint, {})));
    take(kTheirSig);
    to_host(h, sig, avdtp(2, 0, 0x06, { 0x04 }));
    take(kTheirSig);
    CHECK(raw_open(h, 0x0019, kTheirMedia) != 0 && h.ready, "media channel open");
    tick(h, BTC_UPPER_ACP_WAIT_TICKS);
    r = take(1);
    CHECK(r.size() == 1 && r[0][0] == 0x02 && r[0][4] == 0x17, "no AVRCP from the peer: the sink asks for it");
    const uint16_t ours = rd_le(r[0], 6);
    uint16_t res = 0;
    const uint16_t theirs = raw_open(h, 0x0017, kTheirAvctp, 672, &res);
    CHECK(theirs != 0 && h.avrcp && h.avrcp_ups == 1, "the peer's crossing request is taken");
    CHECK(take(kTheirAvctp).size() == 1, "the controller speaks on that channel");
    to_host(h, 1, { 0x03, r[0][1], 8, 0, 0x73, 0x00, (uint8_t)ours, (uint8_t)(ours >> 8), 0, 0, 0, 0 });
    r = take(1);
    CHECK(r.size() == 1 && r[0][0] == 0x06 && rd_le(r[0], 4) == 0x0073, "ours, when it connects, is closed");
    to_host(h, 1, { 0x07, r[0][1], 4, 0, 0x73, 0x00, (uint8_t)ours, (uint8_t)(ours >> 8) });
    CHECK(h.avrcp && h.avrcp_downs == 0 && count_chans(h, BTC_CHAN_ROLE_AVCTP) == 1,
          "and AVRCP stays up on the peer's");
    return 0;
}

/* SCMS-T through the whole sink: configured by the peer, media with the content protection byte decoded. */
static int test_scms_t_stream(void)
{
    Wire w;
    g_wire = &w;
    static Host h;
    h = Host();
    host_init(h, BTC_UPPER_SINK);
    btc_upper_set_scms_t(&h.up, true);
    const uint16_t sig = raw_open(h, 0x0019, kTheirSig);
    CHECK(ask(h, sig, 1, 0x02, { 0x04 }) ==
              acc(1, 0x02, { 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0xFF, 0xFF, 0x02, 0x35, 0x04, 0x02, 0x02, 0x00 }),
          "SCMS-T offered");
    to_host(h, sig, avdtp(2, 0, 0x03, config(kIe44Joint, { 0x04, 0x02, 0x02, 0x00 })));
    CHECK(take(kTheirSig).size() == 1 && h.cfg.scms_t, "configured with SCMS-T, no delay reporting");
    CHECK(ask(h, sig, 3, 0x06, { 0x04 }) == acc(3, 0x06), "open");
    const uint16_t media = raw_open(h, 0x0019, kTheirMedia);
    CHECK(ask(h, sig, 4, 0x07, { 0x04 }) == acc(4, 0x07), "started");
    static sbc_enc_t enc;
    const sbc_params_t prm = { SBC_FREQ_44100, 16, SBC_MODE_JOINT_STEREO, SBC_ALLOC_LOUDNESS, 8, 53 };
    sbc_enc_init(&enc, &prm);
    int16_t pcm[256] = {};
    for (int i = 0; i < 4; i++) {
        Bytes f(119);
        sbc_encode_frame(&enc, pcm, 2, f.data(), 119);
        Bytes p = { 0x80, 0x60, 0, (uint8_t)i, 0, 0, 0, (uint8_t)(i * 128), 1, 2, 3, 4, 0x00 /* CP */, 0x01 };
        p.insert(p.end(), f.begin(), f.end());
        to_host(h, media, p);
    }
    CHECK(h.frame_ts.size() == 4 && h.dec_errors == 0 && h.pcm.size() == 4 * 256, "four frames decoded");
    return 0;
}

int main(void)
{
    std::printf("=== A2DP sink: Classic host ===\n");
    if (test_back_to_back() != 0) return 1;
    if (test_avdtp_errors() != 0) return 1;
    if (test_avdtp_fragments() != 0) return 1;
    if (test_sdp_sink() != 0) return 1;
    if (test_avrcp_sink() != 0) return 1;
    if (test_media_rx() != 0) return 1;
    if (test_l2cap_acceptor() != 0) return 1;
    if (test_acceptor_takes_over() != 0) return 1;
    if (test_scms_t_stream() != 0) return 1;
    std::printf("  RAM: btc_upper_t %zu bytes, btc_media_rx_t %zu, sbc_decoder_t %zu (this host, 64-bit)\n",
                sizeof(btc_upper_t), sizeof(btc_media_rx_t), sizeof(sbc_decoder_t));
    std::printf("ALL PASS\n");
    return 0;
}
