/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The sink end to end on the host, as on the chip but for the tasks: a source and a sink of ours back to back
 * (btc_upper), the media packets through src/sink_media.c (RTP, SBC decoder, silence for what is lost) into
 * src/sink_jbuf.c, read out in blocks on the output's clock.
 *
 * The packets come late by a random amount and some are held back; three are lost (the source gives them up, as
 * btc_media_queue.h does on a link that is too slow) and one frame is damaged on the way. What comes out must be the
 * input, in time: silence only where something was lost, and everything else as loud and as clean as it was sent.
 */
#include "sink_harness.h"

#include <algorithm>

#include "sink_jbuf.h"
#include "sink_media.h"

Wire *g_wire = nullptr;

static constexpr uint32_t kBlock   = 256u;
static constexpr uint32_t kFrames  = 5u;    /* SBC frames in a packet: what fits the sink's MTU at bitpool 53 */
static constexpr uint32_t kPackets = 1378u; /* 20 s at 44.1 kHz */

struct Sink {
    Host         h;
    sink_media_t media{};
    sink_jbuf_t  jb{};
    bool         scms = false;
    int          damage = -1; /* the packet whose fourth frame is damaged */
    int          packet = 0;
};

static double rnd(void)
{
    static uint64_t x = 0x2545F4914F6CDD1Dull;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    return (double)((x * 2685821657736338717ull) >> 11) / 9007199254740992.0;
}

static int run(void)
{
    static Wire w;
    g_wire = &w;
    static Host src;
    static Sink snk;
    static int16_t jbuf[2u * 20000u];
    src.peer   = &snk.h;
    snk.h.peer = &src;
    host_init(src, BTC_UPPER_SOURCE);

    const sink_media_ops_t mops = {
        .put = [](void *c, const int16_t *pcm, uint32_t n) {
            Sink *s = static_cast<Sink *>(c);
            if (pcm) {
                sink_jbuf_write(&s->jb, pcm, n);
            } else {
                sink_jbuf_write_silence(&s->jb, n);
            }
        },
        .raw = nullptr,
        .ctx = &snk,
    };
    sink_media_init(&snk.media, &mops);
    const uint32_t cap = sink_jbuf_capacity(150u, 48000u);
    CHECK(cap <= 20000u, "the test's buffer");
    sink_jbuf_init(&snk.jb, jbuf, cap, 0u); /* no drift correction: the output can be compared sample by sample */

    btc_upper_ops_t ops = host_ops(&snk.h);
    ops.ctx = &snk;
    ops.send_l2cap_pdu = [](void *c, const uint8_t *sdu, uint16_t len) {
        return cb_send(&static_cast<Sink *>(c)->h, sdu, len);
    };
    ops.on_stream_config = [](void *c, const btc_stream_cfg_t *k) {
        static_cast<Sink *>(c)->scms = k && k->scms_t;
    };
    ops.on_stream_state = [](void *c, bool on) {
        Sink *s = static_cast<Sink *>(c);
        if (on) {
            sink_jbuf_start(&s->jb, 44100u, 150u);
            sink_media_start(&s->media, s->scms, s->jb.target);
        } else {
            sink_jbuf_stop(&s->jb);
        }
    };
    ops.on_media_rx = [](void *c, const uint8_t *p, uint16_t n) {
        Sink *s = static_cast<Sink *>(c);
        Bytes pkt(p, p + n);
        if (s->packet++ == s->damage) {
            uint16_t at = 13;
            for (int f = 0; f < 3; f++) at = (uint16_t)(at + btc_sbc_frame_bytes(&pkt[at], n - at, nullptr));
            pkt[at + 4u] ^= 0x10u; /* a scale factor of the fourth frame: its CRC no longer holds */
        }
        sink_media_feed(&s->media, pkt.data(), n);
    };
    /* The harness's other callbacks expect a Host: none of them is needed here. */
    ops.on_avdtp_ready  = nullptr;
    ops.on_avrcp_state  = nullptr;
    ops.on_media_cmd    = nullptr;
    ops.on_peer_volume  = nullptr;
    ops.on_delay_report = nullptr;
    ops.on_avdtp_result = nullptr;
    ops.on_avrcp_event  = nullptr;
    btc_upper_init(&snk.h.up, &ops, 53u, true);
    btc_upper_set_role(&snk.h.up, BTC_UPPER_SINK);

    btc_upper_start_initiator(&src.up);
    pump();
    CHECK(src.ready && sbc_sample_rate_hz(src.ready_sbc.freq) == 44100u, "stream open at 44.1 kHz");
    CHECK(btc_upper_request_start(&src.up), "start");
    pump();
    CHECK(src.streaming && snk.jb.state == SINK_JBUF_PRIMING, "streaming, the sink's buffer priming");

    const sbc_params_t p = src.ready_sbc;
    static sbc_enc_t enc;
    sbc_enc_init(&enc, &p);
    const uint16_t flen = sbc_frame_length(&p);
    const uint32_t spf  = sbc_pcm_samples_per_frame(&p);
    const uint32_t P    = kFrames * spf;
    CHECK((uint32_t)flen * kFrames + 13u <= src.media_mtu, "the packet fits the MTU");

    std::vector<int16_t> in((size_t)kPackets * P * 2u), out;
    for (size_t n = 0; n < (size_t)kPackets * P; n++) {
        const double t = (double)n / 44100.0;
        in[2u * n]      = (int16_t)std::lrint(11000.0 * std::sin(2 * M_PI * 997.0 * t));
        in[2u * n + 1u] = (int16_t)std::lrint(9000.0 * std::sin(2 * M_PI * 1777.0 * t + 0.3));
    }
    const uint32_t lost[3] = { 200u, 500u, 501u };
    snk.damage = 700 - 3; /* counted at the sink, after three lost ones */

    std::vector<double> deliver(kPackets);
    double last = 0.0, stall = -1.0;
    for (uint32_t k = 0; k < kPackets; k++) {
        const double made = (double)(k + 1u) * P / 44100.0;
        double       at   = made + 0.005 + 0.015 * rnd();
        if (stall < made && rnd() < 0.005) stall = made + 0.060 * rnd();
        at         = std::max({ at, stall, last });
        deliver[k] = last = at;
    }

    int16_t  block[2u * kBlock];
    uint32_t next = 0, silent_before = 0;
    size_t   audio = 0;
    bool     heard = false, stopped = false;
    for (uint64_t n_out = 0; n_out < (uint64_t)kPackets * P + 3u * 44100u; n_out += kBlock) {
        const double t = (double)n_out / 44100.0;
        for (; next < kPackets && deliver[next] <= t; next++) {
            const int16_t *x = &in[(size_t)next * P * 2u];
            Bytes frames((size_t)kFrames * flen);
            for (uint32_t f = 0; f < kFrames; f++) {
                CHECK(sbc_encode_frame(&enc, &x[2u * f * spf], 2, &frames[(size_t)f * flen], flen) == flen, "encode");
            }
            if (std::find(std::begin(lost), std::end(lost), next) != std::end(lost)) {
                btc_upper_skip_media_packet(&src.up, (uint8_t)kFrames, (uint16_t)spf);
            } else {
                CHECK(btc_upper_send_media_packet(&src.up, frames.data(), (uint16_t)frames.size(), (uint8_t)kFrames,
                                                  (uint16_t)spf), "send");
                pump();
            }
        }
        if (next == kPackets && !stopped) {
            stopped = true;
            btc_upper_request_suspend(&src.up);
            pump();
            CHECK(!src.streaming && snk.jb.state == SINK_JBUF_DRAINING, "suspended: the buffer plays out");
        }
        const uint32_t a = sink_jbuf_read(&snk.jb, block, kBlock);
        audio += a;
        heard = heard || a > 0u;
        if (!heard) {
            silent_before += kBlock;
        }
        out.insert(out.end(), block, block + 2u * kBlock);
        if (stopped && snk.jb.state == SINK_JBUF_IDLE) {
            break;
        }
    }

    const sink_jbuf_stats_t &st = snk.jb.st;
    CHECK(next == kPackets && snk.jb.state == SINK_JBUF_IDLE, "everything sent and played");
    CHECK(st.underruns == 0u && st.overruns == 0u && st.removed == 0u && st.inserted == 0u, "no underrun, overrun");
    CHECK(snk.media.rx.st.lost == 3u && snk.media.frames_bad == 1u, "three packets lost, one frame damaged");
    CHECK(snk.media.concealed == 3u * P + spf && st.concealed == snk.media.concealed, "silence for exactly those");
    CHECK(snk.media.frames == (kPackets - 3u) * kFrames - 1u, "every other frame decoded");
    CHECK(audio == (size_t)kPackets * P, "every sample sent came out once, silence for the lost ones among them");

    /* Compared with the input at the codec's delay (found on the first second): silent where something was lost, the
     * same otherwise. The decoder's filters reach a few frames over a gap, which are left out after each. */
    auto snr = [&](size_t from, size_t to, size_t delay) {
        double sig = 0, err = 1e-9;
        for (size_t n = from; n < to; n++) {
            for (size_t c = 0; c < 2; c++) {
                const double s = in[2 * n + c], e = out[2 * (silent_before + n + delay) + c] - s;
                sig += s * s;
                err += e * e;
            }
        }
        return 10.0 * std::log10(sig / err);
    };
    size_t delay = 0;
    double best  = -1e9;
    for (size_t d = 0; d < 300; d++) {
        const double q = snr(2000, 44100, d);
        if (q > best) best = q, delay = d;
    }
    std::vector<bool> gap(kPackets * kFrames, false);
    for (uint32_t l : lost) std::fill_n(gap.begin() + l * kFrames, kFrames, true);
    gap[700u * kFrames + 3u] = true;
    double worst = 1e9;
    size_t silent = 0;
    for (size_t f = 1; f + 4u < gap.size(); f++) {
        if (gap[f]) {
            double e = 0;
            for (size_t n = f * spf; n < (f + 1u) * spf; n++) {
                e += std::fabs((double)out[2 * (silent_before + n)]) + std::fabs((double)out[2 * (silent_before + n) + 1]);
            }
            silent += e == 0.0 ? 1u : 0u;
            continue;
        }
        bool after = false;
        for (size_t k = 1; k <= 3u && k <= f; k++) after = after || gap[f - k];
        if (after || gap[f + 1u]) continue;
        worst = std::min(worst, snr(f * spf, (f + 1u) * spf, delay));
    }
    CHECK(silent == 3u * kFrames + 1u, "silence where packets and the frame were lost, at their own time");
    CHECK(best > 50.0 && worst > 35.0, "the rest is the input");
    std::printf("  end to end: %u packets, 3 lost and 1 frame damaged became silence of their length; the rest at "
                "%.1f dB SNR (worst frame %.1f dB), %.0f ms of buffer before the first sound, no underrun\n",
                kPackets, best, worst, silent_before * 1000.0 / 44100.0);
    return 0;
}

int main(void)
{
    std::printf("=== A2DP sink: source to output ===\n");
    const int rc = run();
    std::printf(rc ? "FAILED\n" : "ALL PASS\n");
    return rc;
}
