/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Test harness for the sink tests: hosts of ours (btc_upper_t) joined by an in-memory L2CAP link, and a scripted peer
 * ("raw") for a single host. A host whose peer is NULL sends to the raw inbox.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "btc_l2cap_avdtp.h"
#include "btc_media_rx.h"
#include "sbc_dec.h"
#include "sbc_enc.h"

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::printf("FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));         \
            return 1;                                                              \
        }                                                                          \
    } while (0)

using Bytes = std::vector<uint8_t>;

struct AvrcpEv {
    btc_avrcp_event_id_t id;
    uint32_t             attr;
    uint64_t             value;
    std::string          text;
};

struct Host {
    btc_upper_t up{};
    Host       *peer = nullptr;

    bool         ready = false;
    int          ready_calls = 0;
    sbc_params_t ready_sbc{};
    uint16_t     media_mtu = 0;
    bool         streaming = false;
    uint32_t     lose_percent = 0, lose_seed = 0; /* so many AVCTP frames find the queue full */
    bool         avrcp = false;
    int          avrcp_ups = 0, avrcp_downs = 0;
    std::vector<int> cmds;
    int          peer_vol = -1;
    bool         has_cfg = false;
    int          cfg_calls = 0;
    btc_stream_cfg_t cfg{};
    std::vector<std::pair<uint8_t, uint8_t>> results;
    std::vector<uint16_t> delays;
    std::vector<AvrcpEv>  avrcp_evs;

    /* the sink's media path: packets, frames, decoded PCM (interleaved stereo) */
    btc_media_rx_t        rx{};
    sbc_decoder_t         dec{};
    std::vector<int16_t>  pcm;
    std::vector<uint32_t> frame_ts;
    int                   dec_errors = 0;

    bool has_result(uint8_t sig, uint8_t err) const
    {
        for (const auto &r : results) {
            if (r.first == sig && r.second == err) return true;
        }
        return false;
    }
    bool sent_command(uint8_t sig) const
    {
        for (const auto &r : results) {
            if (r.first == sig) return true;
        }
        return false;
    }
};

struct Wire {
    std::deque<std::pair<Host *, Bytes>> q;
    std::vector<Bytes> raw;          /* frames (whole SDUs) from a host to the scripted peer */
    uint16_t force_sig_mtu = 0;      /* > 0: the AVDTP signalling channels' MTU is set to this once they are open */
    int      sig_frames = 0, sig_fragments = 0, frames = 0;
};

extern Wire *g_wire;

/* The channel of the host with this local CID, or null. */
inline const btc_l2cap_chan_t *chan_of(const Host &h, uint16_t cid)
{
    for (const auto &c : h.up.chans) {
        if (c.state != BTC_CHAN_CLOSED && c.local_cid == cid) return &c;
    }
    return nullptr;
}

inline int count_chans(const Host &h, btc_chan_role_t role, btc_chan_state_t st = BTC_CHAN_OPEN)
{
    int n = 0;
    for (const auto &c : h.up.chans) {
        n += (c.role == role && c.state == st) ? 1 : 0;
    }
    return n;
}

inline uint16_t open_cid(const Host &h, btc_chan_role_t role)
{
    for (const auto &c : h.up.chans) {
        if (c.role == role && c.state == BTC_CHAN_OPEN) return c.local_cid;
    }
    return 0;
}

inline void pump(int limit = 200000)
{
    Wire *w = g_wire;
    int guard = 0;
    while (!w->q.empty() && guard++ < limit) {
        auto item = std::move(w->q.front());
        w->q.pop_front();
        Host *dst = item.first;
        Bytes &f  = item.second;
        w->frames++;
        if (f.size() >= 5u) {
            const btc_l2cap_chan_t *c = chan_of(*dst, (uint16_t)(f[2] | (f[3] << 8)));
            if (c && c->role == BTC_CHAN_ROLE_AVDTP_SIG) {
                w->sig_frames++;
                w->sig_fragments += ((f[4] >> 2) & 3u) != 0u ? 1 : 0;
            }
        }
        btc_upper_on_l2cap_pdu(&dst->up, f.data(), (uint16_t)f.size());
        if (w->force_sig_mtu) {
            for (Host *h : { dst, dst->peer }) {
                if (!h) continue;
                for (auto &c : h->up.chans) {
                    if (c.role == BTC_CHAN_ROLE_AVDTP_SIG && c.state == BTC_CHAN_OPEN) c.remote_mtu = w->force_sig_mtu;
                }
            }
        }
    }
}

inline void tick(Host &h, int n)
{
    for (int i = 0; i < n; i++) {
        btc_upper_on_tick(&h.up);
        pump();
    }
}

/* ---- callbacks ---- */
inline bool cb_send(void *ctx, const uint8_t *sdu, uint16_t len)
{
    Host *h = static_cast<Host *>(ctx);
    if (h->lose_percent != 0) {
        const uint16_t cid = (uint16_t)(sdu[2] | (sdu[3] << 8));
        for (const btc_l2cap_chan_t &c : h->up.chans) {
            if ((c.role == BTC_CHAN_ROLE_AVCTP || c.role == BTC_CHAN_ROLE_BROWSE || c.role == BTC_CHAN_ROLE_COVER) && c.remote_cid == cid) {
                h->lose_seed = h->lose_seed * 1103515245u + 12345u;
                if ((h->lose_seed >> 16) % 100u < h->lose_percent) {
                    return false;
                }
            }
        }
    }
    if (h->peer) {
        g_wire->q.emplace_back(h->peer, Bytes(sdu, sdu + len));
    } else {
        g_wire->raw.emplace_back(sdu, sdu + len);
    }
    return true;
}

inline void cb_frame(void *ctx, const uint8_t *frame, uint16_t len, uint32_t ts)
{
    Host *h = static_cast<Host *>(ctx);
    int16_t pcm[2 * SBC_DECODER_MAX_FRAME_SAMPLES];
    sbc_frame_info_t fi;
    if (sbc_decoder_decode(&h->dec, frame, len, pcm, sizeof(pcm) / sizeof(pcm[0]), &fi) != SBC_DECODER_OK) {
        h->dec_errors++;
        return;
    }
    h->pcm.insert(h->pcm.end(), pcm, pcm + 2u * fi.samples);
    h->frame_ts.push_back(ts);
}

inline btc_upper_ops_t host_ops(Host *h)
{
    btc_upper_ops_t ops = {};
    ops.ctx            = h;
    ops.send_l2cap_pdu = cb_send;
    ops.on_avdtp_ready = [](void *c, const sbc_params_t *p, uint16_t mtu) {
        Host *x = static_cast<Host *>(c);
        x->ready = true;
        x->ready_calls++;
        x->ready_sbc = *p;
        x->media_mtu = mtu;
    };
    ops.on_stream_state = [](void *c, bool s) { static_cast<Host *>(c)->streaming = s; };
    ops.on_avrcp_state  = [](void *c, bool up) {
        Host *x = static_cast<Host *>(c);
        x->avrcp = up;
        (up ? x->avrcp_ups : x->avrcp_downs)++;
    };
    ops.on_media_cmd   = [](void *c, bt_classic_media_cmd_t m) { static_cast<Host *>(c)->cmds.push_back((int)m); };
    ops.on_peer_volume = [](void *c, uint8_t v) { static_cast<Host *>(c)->peer_vol = v; };
    ops.on_stream_config = [](void *c, const btc_stream_cfg_t *k) {
        Host *x = static_cast<Host *>(c);
        x->cfg_calls++;
        x->has_cfg = k != nullptr;
        if (k) {
            x->cfg = *k;
            btc_media_rx_set_scms_t(&x->rx, k->scms_t);
        }
    };
    ops.on_media_rx = [](void *c, const uint8_t *p, uint16_t n) {
        btc_media_rx_feed(&static_cast<Host *>(c)->rx, p, n);
    };
    ops.on_delay_report = [](void *c, uint16_t d) { static_cast<Host *>(c)->delays.push_back(d); };
    ops.on_avdtp_result = [](void *c, uint8_t sig, uint8_t err) {
        static_cast<Host *>(c)->results.emplace_back(sig, err);
    };
    ops.on_avrcp_event = [](void *c, const btc_avrcp_event_t *e) {
        AvrcpEv ev{ e->id, e->attr, e->value, std::string() };
        if (e->text) ev.text.assign((const char *)e->text, e->len);
        static_cast<Host *>(c)->avrcp_evs.push_back(ev);
    };
    return ops;
}

inline void host_init(Host &h, btc_upper_role_t role)
{
    const btc_upper_ops_t ops = host_ops(&h);
    btc_upper_init(&h.up, &ops, 53u, true);
    btc_upper_set_role(&h.up, role);
    btc_media_rx_init(&h.rx, cb_frame, &h);
    sbc_decoder_init(&h.dec, false, true);
}

/* ---- the scripted peer ---- */
inline Bytes l2(uint16_t cid, const Bytes &pay)
{
    Bytes f = { (uint8_t)pay.size(), (uint8_t)(pay.size() >> 8), (uint8_t)cid, (uint8_t)(cid >> 8) };
    f.insert(f.end(), pay.begin(), pay.end());
    return f;
}

inline void to_host(Host &h, uint16_t cid, const Bytes &pay)
{
    const Bytes b = l2(cid, pay);
    const std::unique_ptr<uint8_t[]> f(new uint8_t[b.size()]); /* not a byte more: a read past the end is seen */
    std::copy(b.begin(), b.end(), f.get());
    btc_upper_on_l2cap_pdu(&h.up, f.get(), (uint16_t)b.size());
}

/* The payloads the host sent to `cid`, taken out of the inbox. */
inline std::vector<Bytes> take(uint16_t cid)
{
    std::vector<Bytes> out, keep;
    for (auto &f : g_wire->raw) {
        if (f.size() >= 4u && (uint16_t)(f[2] | (f[3] << 8)) == cid) {
            out.emplace_back(f.begin() + 4, f.end());
        } else {
            keep.push_back(f);
        }
    }
    g_wire->raw = keep;
    return out;
}

/* An AVRCP VENDOR DEPENDENT frame. */
inline Bytes vendor(uint8_t hdr, uint8_t ctype, uint8_t pdu, const Bytes &params, uint8_t packet = 0)
{
    Bytes b = { hdr, 0x11, 0x0E, ctype, 0x48, 0x00, 0x00, 0x19, 0x58, pdu, packet, (uint8_t)(params.size() >> 8),
                (uint8_t)params.size() };
    b.insert(b.end(), params.begin(), params.end());
    return b;
}

inline uint16_t rd_le(const Bytes &b, size_t at)
{
    return (uint16_t)(b[at] | (b[at + 1] << 8));
}

/* The scripted peer opens a channel to the host; returns the host's CID, 0 when refused (*result: the result). */
inline uint16_t raw_open(Host &h, uint16_t psm, uint16_t their_cid, uint16_t mtu = 672, uint16_t *result = nullptr)
{
    to_host(h, 1,
            { 0x02, 0x31, 4, 0, (uint8_t)psm, (uint8_t)(psm >> 8), (uint8_t)their_cid, (uint8_t)(their_cid >> 8) });
    uint16_t our = 0, res = 0xFFFF;
    uint8_t  their_ident = 0;
    for (const Bytes &p : take(1)) {
        if (p[0] == 0x03 && p.size() >= 12) {
            our = rd_le(p, 4);
            res = rd_le(p, 8);
        } else if (p[0] == 0x04) {
            their_ident = p[1];
        }
    }
    if (result) *result = res;
    if (res != 0) return 0;
    to_host(h, 1, { 0x04, 0x32, 8, 0, (uint8_t)our, (uint8_t)(our >> 8), 0, 0, 0x01, 0x02, (uint8_t)mtu,
                    (uint8_t)(mtu >> 8) });
    to_host(h, 1, { 0x05, their_ident, 6, 0, (uint8_t)our, (uint8_t)(our >> 8), 0, 0, 0, 0 });
    take(1);
    return our;
}

/* SNR in dB of `out` against `in` (both interleaved stereo), at the delay that fits best. */
inline double snr_db(const std::vector<int16_t> &in, const std::vector<int16_t> &out, size_t *delay_out)
{
    const size_t frames = std::min(in.size(), out.size()) / 2u;
    double best = -1e9;
    for (size_t d = 0; d < 300 && d + 2048 < frames; d++) {
        double sig = 0, err = 1e-9;
        for (size_t n = 1024; n + d < frames; n++) {
            for (size_t c = 0; c < 2; c++) {
                const double s = in[2 * n + c], e = out[2 * (n + d) + c] - s;
                sig += s * s;
                err += e * e;
            }
        }
        const double snr = 10.0 * std::log10(sig / err);
        if (snr > best) {
            best = snr;
            if (delay_out) *delay_out = d;
        }
    }
    return best;
}
