/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for the Classic L2CAP, SDP, AVDTP, AVCTP and RFCOMM hook engine (btc_l2cap_avdtp.cpp).
 *
 * Caller contract (from btc_host.cpp evt_worker_task / on_hci_rx and br_ll/br_engine.c):
 *  - Baseband ACL start/continuation fragment reassembly runs in br_ll/br_engine.c (br_i_accept_payload, max
 *    BR_ACL_RX_REASM_MAX = 1024 bytes). btc_host.cpp drops H4 ACL packets longer than kRxItemMax = 677 bytes
 *    (1 B H4 + 4 B HCI ACL hdr + 4 B L2CAP hdr + BTC_L2CAP_LOCAL_MTU 668 B), so btc_upper_on_l2cap_pdu() receives
 *    sdu_len in 0..672 bytes (4 + BTC_L2CAP_LOCAL_MTU).
 *  - btc_l2cap_avdtp.cpp also reassembles fragmented AVDTP signalling messages (start, continue, end) on the AVDTP
 *    signalling channel.
 *  - Every peer L2CAP SDU (both raw arbitrary-length SDUs and channel-targeted frames) is copied into an exact-sized
 *    heap buffer before passing to btc_upper_on_l2cap_pdu() so ASan catches any out-of-bounds read.
 *  - Local API calls obey their documented bounds: btc_upper_send_media_packet() passes sbc_bytes <= 655 and
 *    num_frames in 1..15; btc_upper_echo() passes len <= 120; remote_mtu is only changed by real L2CAP_CONF_REQ
 *    (which clamps to >= 48 bytes).
 *  - No mutable static state exists in btc_l2cap_avdtp.cpp or btc_avrcp.cpp.
 */
#include "btc_l2cap_avdtp.h"

#include <cstdlib>
#include <cstring>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <deque>
#include <utility>
#include <vector>

namespace {

constexpr uint16_t kMaxSduLen     = static_cast<uint16_t>(4u + BTC_L2CAP_LOCAL_MTU); /* 672 B, btc_host.cpp kRxItemMax */
constexpr uint16_t kMaxPayloadLen = static_cast<uint16_t>(BTC_L2CAP_LOCAL_MTU);      /* 668 B */
constexpr size_t   kMaxSteps      = 256u;

struct ExactBuf {
    uint8_t *heap = nullptr;
    uint8_t  zero = 0u;
    bool     ok   = true;

    ExactBuf(const uint8_t *src, size_t n)
    {
        heap = static_cast<uint8_t *>(std::malloc(n));
        if (n > 0u) {
            if (!heap) {
                ok = false;
                return;
            }
            std::memcpy(heap, src, n);
        }
    }
    ~ExactBuf() { std::free(heap); }
    const uint8_t *data() const { return heap ? heap : &zero; }

    ExactBuf(const ExactBuf &)            = delete;
    ExactBuf &operator=(const ExactBuf &) = delete;
};

struct Reader {
    const uint8_t *p;
    size_t         n;
    size_t         pos = 0u;

    bool has(size_t k) const { return pos <= n && (n - pos) >= k; }

    uint8_t u8()
    {
        if (!has(1u)) {
            return 0u;
        }
        return p[pos++];
    }

    uint16_t u16_le()
    {
        const uint8_t lo = u8();
        const uint8_t hi = u8();
        return static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8));
    }

    size_t rem() const { return pos < n ? (n - pos) : 0u; }
};

struct FuzzCtx {
    btc_upper_t     *u              = nullptr;
    bool             send_fail      = false;
    bool             chain_sdp      = false;
    uint16_t         chain_sdp_uuid = 0x1112u;
    volatile uint8_t sink           = 0u;
};

void touch_bytes(FuzzCtx *f, const uint8_t *p, uint16_t len)
{
    uint8_t acc = 0u;
    for (uint16_t i = 0u; i < len; i++) {
        acc ^= p[i];
    }
    f->sink ^= acc;
}

bool cb_send_l2cap(void *ctx, const uint8_t *sdu, uint16_t len)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    touch_bytes(f, sdu, len);
    return !f->send_fail;
}

void cb_avdtp_ready(void *ctx, const sbc_params_t *sbc, uint16_t mtu)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    f->sink ^= static_cast<uint8_t>(mtu ^ (sbc ? sbc->bitpool : 0u));
}

void cb_stream_state(void *ctx, bool streaming)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>(streaming ? 1u : 0u);
}

void cb_avrcp_state(void *ctx, bool connected)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>(connected ? 2u : 0u);
}

void cb_media_cmd(void *ctx, bt_classic_media_cmd_t cmd)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>(cmd);
}

void cb_peer_vol(void *ctx, uint8_t vol)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= vol;
}

void cb_stream_cfg(void *ctx, const btc_stream_cfg_t *cfg)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    if (cfg) {
        f->sink ^= static_cast<uint8_t>(cfg->remote_seid ^ cfg->codec_ie[0] ^ cfg->bitpool_max);
    }
}

void cb_media_rx(void *ctx, const uint8_t *pkt, uint16_t len)
{
    touch_bytes(static_cast<FuzzCtx *>(ctx), pkt, len);
}

void cb_delay_report(void *ctx, uint16_t delay_100us)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>(delay_100us);
}

void cb_avdtp_result(void *ctx, uint8_t sig_id, uint8_t err)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>(sig_id ^ err);
}

void cb_avrcp_event(void *ctx, const btc_avrcp_event_t *ev)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    if (!ev) {
        return;
    }
    f->sink ^= static_cast<uint8_t>(ev->id ^ ev->attr ^ ev->value ^ ev->charset);
    if (ev->text && ev->len > 0u) {
        touch_bytes(f, ev->text, ev->len);
    }
}

void cb_rfcomm_chan(void *ctx, bool open, bool ours, uint16_t mtu)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>((open ? 1u : 0u) ^ (ours ? 2u : 0u) ^ mtu);
}

void cb_rfcomm_pdu(void *ctx, const uint8_t *p, uint16_t len)
{
    touch_bytes(static_cast<FuzzCtx *>(ctx), p, len);
}

void cb_sdp_result(void *ctx, uint16_t uuid, const uint8_t *lists, uint16_t len)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    f->sink ^= static_cast<uint8_t>(uuid);
    if (lists && len > 0u) {
        touch_bytes(f, lists, len);
    }
    /* Contract: a follow-up query may be issued from this callback on the same SDP channel. */
    if (f->chain_sdp && f->u) {
        f->chain_sdp = false;
        (void)btc_upper_sdp_query(f->u, f->chain_sdp_uuid);
    }
}

btc_upper_ops_t make_fuzz_ops(FuzzCtx *f)
{
    btc_upper_ops_t ops  = {};
    ops.ctx              = f;
    ops.send_l2cap_pdu   = cb_send_l2cap;
    ops.on_avdtp_ready   = cb_avdtp_ready;
    ops.on_stream_state  = cb_stream_state;
    ops.on_avrcp_state   = cb_avrcp_state;
    ops.on_media_cmd     = cb_media_cmd;
    ops.on_peer_volume   = cb_peer_vol;
    ops.on_stream_config = cb_stream_cfg;
    ops.on_media_rx      = cb_media_rx;
    ops.on_delay_report  = cb_delay_report;
    ops.on_avdtp_result  = cb_avdtp_result;
    ops.on_avrcp_event   = cb_avrcp_event;
    ops.on_rfcomm_chan   = cb_rfcomm_chan;
    ops.on_rfcomm_pdu    = cb_rfcomm_pdu;
    ops.on_sdp_result    = cb_sdp_result;
    return ops;
}

/* Pair pump to construct genuine open/streaming/voice starting states via the real API. */
struct PairWire {
    btc_upper_t *node[2] = {};
    std::deque<std::pair<int, std::vector<uint8_t>>> q;
};

struct PairSide {
    PairWire *w;
    int       id;
};

bool pair_send(void *ctx, const uint8_t *sdu, uint16_t len)
{
    PairSide *s = static_cast<PairSide *>(ctx);
    s->w->q.emplace_back(s->id, std::vector<uint8_t>(sdu, sdu + len));
    return true;
}

void pair_pump(PairWire &w)
{
    int guard = 0;
    while (!w.q.empty() && guard++ < 512) {
        auto item = std::move(w.q.front());
        w.q.pop_front();
        const int to = 1 - item.first;
        btc_upper_on_l2cap_pdu(w.node[to], item.second.data(), static_cast<uint16_t>(item.second.size()));
    }
}

void setup_a2dp_pair(btc_upper_t *dut, FuzzCtx *fctx, bool dut_is_sink, bool streaming)
{
    btc_upper_t peer     = {};
    PairWire    w;
    PairSide    sides[2] = { { &w, 0 }, { &w, 1 } };
    w.node[0]            = dut;
    w.node[1]            = &peer;

    for (int k = 0; k < 2; k++) {
        btc_upper_ops_t ops = {};
        ops.ctx             = &sides[k];
        ops.send_l2cap_pdu  = pair_send;
        btc_upper_init(w.node[k], &ops, 53u, true);
    }
    btc_upper_set_role(dut, dut_is_sink ? BTC_UPPER_SINK : BTC_UPPER_SOURCE);
    btc_upper_set_role(&peer, dut_is_sink ? BTC_UPPER_SOURCE : BTC_UPPER_SINK);
    btc_upper_set_delay_reporting(dut, true);
    btc_upper_set_delay_reporting(&peer, true);
    btc_upper_set_scms_t(dut, dut_is_sink);
    btc_upper_set_scms_t(&peer, !dut_is_sink);

    btc_upper_start_initiator(dut_is_sink ? &peer : dut);
    pair_pump(w);
    if (streaming) {
        (void)btc_upper_request_start(dut_is_sink ? &peer : dut);
        pair_pump(w);
    }
    dut->ops = make_fuzz_ops(fctx);
}

void setup_voice_pair(btc_upper_t *dut, FuzzCtx *fctx)
{
    btc_upper_t peer     = {};
    PairWire    w;
    PairSide    sides[2] = { { &w, 0 }, { &w, 1 } };
    w.node[0]            = dut;
    w.node[1]            = &peer;

    for (int k = 0; k < 2; k++) {
        btc_upper_ops_t ops = {};
        ops.ctx             = &sides[k];
        ops.send_l2cap_pdu  = pair_send;
        btc_upper_init(w.node[k], &ops, 53u, true);
    }
    btc_upper_set_voice(dut, BTC_VOICE_REC_HFP_AG | BTC_VOICE_REC_HSP_AG, true);
    btc_upper_set_voice(&peer, BTC_VOICE_REC_HFP_HF | BTC_VOICE_REC_HSP_HS, true);
    (void)btc_upper_rfcomm_open(dut);
    pair_pump(w);
    dut->ops = make_fuzz_ops(fctx);
}

/* Music and calls on the one link: a phone (a source and an AG) or a headset (a sink and an HF), all channels open. */
void setup_both_pair(btc_upper_t *dut, FuzzCtx *fctx, bool dut_is_headset)
{
    btc_upper_t peer     = {};
    PairWire    w;
    PairSide    sides[2] = { { &w, 0 }, { &w, 1 } };
    w.node[0]            = dut;
    w.node[1]            = &peer;

    for (int k = 0; k < 2; k++) {
        btc_upper_ops_t ops = {};
        ops.ctx             = &sides[k];
        ops.send_l2cap_pdu  = pair_send;
        btc_upper_init(w.node[k], &ops, 53u, true);
        const bool headset = (k == 0) == dut_is_headset;
        btc_upper_set_role(w.node[k], headset ? BTC_UPPER_SINK : BTC_UPPER_SOURCE);
        btc_upper_set_voice(w.node[k], headset ? BTC_VOICE_REC_HFP_HF | BTC_VOICE_REC_HSP_HS
                                               : BTC_VOICE_REC_HFP_AG | BTC_VOICE_REC_HSP_AG, false);
    }
    btc_upper_t *phone = dut_is_headset ? &peer : dut;
    btc_upper_start_initiator(phone);
    pair_pump(w);
    (void)btc_upper_rfcomm_open(phone);
    pair_pump(w);
    (void)btc_upper_request_start(phone);
    pair_pump(w);
    dut->ops = make_fuzz_ops(fctx);
}

uint16_t pick_cid(const btc_upper_t *u, uint8_t sel)
{
    static const btc_chan_role_t kRoles[6] = {
        BTC_CHAN_ROLE_SDP_SERVER, BTC_CHAN_ROLE_SDP_CLIENT, BTC_CHAN_ROLE_AVDTP_SIG,
        BTC_CHAN_ROLE_AVDTP_MEDIA, BTC_CHAN_ROLE_AVCTP, BTC_CHAN_ROLE_RFCOMM,
    };
    const uint8_t which = static_cast<uint8_t>(sel % 7u);
    if (which == 0u) {
        return 0x0001u; /* L2CAP signalling */
    }
    const btc_chan_role_t want = kRoles[which - 1u];
    for (size_t i = 0u; i < BTC_L2CAP_MAX_CHANS; i++) {
        if (u->chans[i].state == BTC_CHAN_OPEN && u->chans[i].role == want) {
            return u->chans[i].local_cid;
        }
    }
    return static_cast<uint16_t>(0x0040u + (which - 1u));
}

void init_state(btc_upper_t *u, FuzzCtx *fctx, uint8_t mode)
{
    const btc_upper_ops_t ops = make_fuzz_ops(fctx);
    switch (mode % 10u) {
    case 0u:
        btc_upper_init(u, &ops, 35u, true);
        btc_upper_set_role(u, BTC_UPPER_SOURCE);
        btc_upper_set_delay_reporting(u, true);
        btc_upper_start_initiator(u);
        break;
    case 1u:
        btc_upper_init(u, &ops, 53u, true);
        btc_upper_set_role(u, BTC_UPPER_SINK);
        btc_upper_set_scms_t(u, true);
        btc_upper_set_sink_bitpool_max(u, 250u);
        break;
    case 2u:
        setup_a2dp_pair(u, fctx, false, false);
        break;
    case 3u:
        setup_a2dp_pair(u, fctx, true, false);
        break;
    case 4u:
        setup_a2dp_pair(u, fctx, false, true);
        break;
    case 5u:
        setup_a2dp_pair(u, fctx, true, true);
        break;
    case 6u:
        setup_voice_pair(u, fctx);
        break;
    case 8u:
        setup_both_pair(u, fctx, false);
        break;
    case 9u:
        setup_both_pair(u, fctx, true);
        break;
    default:
        btc_upper_init(u, &ops, 53u, true);
        btc_upper_set_voice(u, BTC_VOICE_REC_HFP_HF | BTC_VOICE_REC_HSP_HS, true);
        break;
    }
}

} /* namespace */

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!data || size < 1u) {
        return 0;
    }

    Reader        r{ data, size, 0u };
    const uint8_t mode = r.u8();

    btc_upper_t u = {};
    FuzzCtx     fctx;
    fctx.u = &u;
    init_state(&u, &fctx, mode);

    for (size_t step = 0u; step < kMaxSteps && r.has(1u); step++) {
        const uint8_t op = static_cast<uint8_t>(r.u8() & 0x1Fu);
        if (op <= 7u) {
            /* Raw L2CAP SDU of arbitrary length 0..672 (may have truncated or mismatched header). */
            if (!r.has(2u)) {
                break;
            }
            size_t len = static_cast<size_t>(r.u16_le() % (kMaxSduLen + 1u));
            if (len > r.rem()) {
                len = r.rem();
            }
            ExactBuf buf(r.p + r.pos, len);
            r.pos += len;
            if (!buf.ok) {
                return 0;
            }
            btc_upper_on_l2cap_pdu(&u, buf.data(), static_cast<uint16_t>(len));
            continue;
        }
        if (op <= 15u) {
            /* Well-framed L2CAP SDU addressed to a live channel (or signalling CID 0x0001). */
            if (!r.has(3u)) {
                break;
            }
            const uint16_t cid  = pick_cid(&u, r.u8());
            size_t         plen = static_cast<size_t>(r.u16_le() % (kMaxPayloadLen + 1u));
            if (plen > r.rem()) {
                plen = r.rem();
            }
            const size_t total = 4u + plen;
            uint8_t     *raw   = static_cast<uint8_t *>(std::malloc(total));
            if (!raw) {
                return 0;
            }
            raw[0] = static_cast<uint8_t>(plen & 0xFFu);
            raw[1] = static_cast<uint8_t>((plen >> 8) & 0xFFu);
            raw[2] = static_cast<uint8_t>(cid & 0xFFu);
            raw[3] = static_cast<uint8_t>((cid >> 8) & 0xFFu);
            if (plen > 0u) {
                std::memcpy(&raw[4], r.p + r.pos, plen);
                r.pos += plen;
            }
            btc_upper_on_l2cap_pdu(&u, raw, static_cast<uint16_t>(total));
            std::free(raw);
            continue;
        }

        switch (op) {
        case 16u:
            btc_upper_on_tick(&u);
            break;
        case 17u:
            btc_upper_start_initiator(&u);
            break;
        case 18u:
            (void)btc_upper_setup_stream(&u);
            break;
        case 19u:
            (void)btc_upper_request_start(&u);
            break;
        case 20u:
            (void)btc_upper_request_suspend(&u);
            break;
        case 21u:
            (void)btc_upper_request_close(&u);
            break;
        case 22u:
            (void)btc_upper_request_abort(&u);
            break;
        case 23u: {
            uint8_t ie[4] = { r.u8(), r.u8(), r.u8(), r.u8() };
            (void)btc_upper_request_reconfigure(&u, ie);
            break;
        }
        case 24u:
            (void)btc_upper_request_get_configuration(&u);
            break;
        case 25u: {
            size_t slen = static_cast<size_t>(r.u8() % 14u);
            if (slen > r.rem()) {
                slen = r.rem();
            }
            ExactBuf sbuf(r.p + r.pos, slen);
            r.pos += slen;
            if (!sbuf.ok) {
                return 0;
            }
            (void)btc_upper_request_security_control(&u, sbuf.data(), static_cast<uint8_t>(slen));
            break;
        }
        case 26u: {
            const uint16_t delay = r.u16_le();
            const uint8_t  vol   = r.u8();
            (void)btc_upper_send_delay_report(&u, delay);
            btc_upper_set_volume(&u, vol);
            break;
        }
        case 27u: {
            const uint8_t  nf   = static_cast<uint8_t>((r.u8() % 15u) + 1u);
            const uint16_t sbc_n = static_cast<uint16_t>((r.u8() % 200u) + 1u);
            if (r.u8() & 1u) {
                uint8_t sbc_dummy[200];
                std::memset(sbc_dummy, 0x55, sbc_n);
                (void)btc_upper_send_media_packet(&u, sbc_dummy, sbc_n, nf, 128u);
            } else {
                btc_upper_skip_media_packet(&u, nf, 128u);
            }
            break;
        }
        case 28u: {
            const uint8_t key = r.u8();
            (void)btc_upper_avrcp_key(&u, static_cast<bt_classic_media_cmd_t>(key & 7u));
            if (key & 0x80u) {
                (void)btc_upper_avrcp_get_track(&u);
            }
            break;
        }
        case 29u: {
            const uint8_t sub = static_cast<uint8_t>(r.u8() & 0x07u);
            switch (sub) {
            case 0u:
                (void)btc_upper_sdp_query(&u, r.u16_le());
                break;
            case 1u:
                (void)btc_upper_rfcomm_open(&u);
                break;
            case 2u: {
                size_t rlen = static_cast<size_t>(r.u8() % 65u);
                if (rlen > r.rem()) {
                    rlen = r.rem();
                }
                ExactBuf rbuf(r.p + r.pos, rlen);
                r.pos += rlen;
                if (!rbuf.ok) {
                    return 0;
                }
                (void)btc_upper_rfcomm_send(&u, rbuf.data(), static_cast<uint16_t>(rlen));
                break;
            }
            case 3u:
                btc_upper_rfcomm_close(&u);
                break;
            case 4u:
                (void)btc_upper_echo(&u, r.u8());
                break;
            case 5u:
                fctx.chain_sdp      = true;
                fctx.chain_sdp_uuid = r.u16_le();
                break;
            default:
                fctx.send_fail = (sub & 1u) != 0u;
                break;
            }
            break;
        }
        case 30u: {
            btc_upper_rec_t  rec[BTC_UPPER_TRACE];
            btc_stream_cfg_t scfg  = {};
            uint8_t          bmin  = 0u, bmax = 0u;
            const uint8_t    nt    = btc_upper_trace_read(&u, rec, static_cast<uint8_t>(r.u8() % (BTC_UPPER_TRACE + 1u)));
            (void)btc_upper_stream_config(&u, &scfg);
            btc_upper_bitpool_range(&u, &bmin, &bmax);
            fctx.sink ^= static_cast<uint8_t>(nt ^ bmin ^ bmax ^ btc_upper_sep_state(&u) ^
                                              btc_upper_audio_refusal(&u) ^ btc_upper_peer_delay(&u) ^
                                              (btc_upper_can_send_media(&u) ? 1u : 0u) ^
                                              (btc_upper_peer_sets_volume(&u) ? 2u : 0u));
            break;
        }
        default: {
            const uint8_t cfg_b = r.u8();
            btc_upper_reset(&u);
            btc_upper_trace_clear(&u);
            btc_upper_set_prefer_32k(&u, (cfg_b & 1u) != 0u);
            btc_upper_set_scms_t(&u, (cfg_b & 2u) != 0u);
            btc_upper_set_delay_reporting(&u, (cfg_b & 4u) != 0u);
            if (cfg_b & 8u) {
                btc_upper_set_sink_bitpool_max(&u, r.u8());
            }
            break;
        }
        }
    }
    return 0;
}
