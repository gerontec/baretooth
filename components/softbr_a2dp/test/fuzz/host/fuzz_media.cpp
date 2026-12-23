/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for the A2DP sink media path: RTP and SBC framing (btc_media_rx.cpp), the sink media glue
 * (sink_media.c), the SBC/mSBC decoder (sbc_dec.c + third_party/oi_sbc), and the jitter buffer (sink_jbuf.c).
 *
 * Caller contract (from softbr_a2dp_sink.c on_media / on_streaming / out_task and btc_host.cpp):
 *  - btc_media_rx_feed() / sink_media_feed(m, pkt, len): pkt is non-NULL; len <= BTC_L2CAP_LOCAL_MTU (668 bytes,
 *    from btc_host.cpp kRxItemMax).
 *  - Each peer packet or raw SBC/mSBC frame is copied into an exact-sized heap buffer before passing on so ASan
 *    catches any out-of-bounds read (including sbc_dec.c's 3-byte read-ahead copy).
 *  - sbc_decoder_decode(): pcm is non-NULL and pcm_cap >= 2 * SBC_DECODER_MAX_FRAME_SAMPLES (256 int16_t) in normal
 *    operation; smaller pcm_cap is also valid and returns SBC_DECODER_ERR_SPACE.
 *  - sink_jbuf_init(jb, buf, cap, max_ppm): cap = sink_jbuf_capacity(150, 48000) and buf holds cap * 2 int16_t;
 *    sink_jbuf_start() uses a valid rate (16000, 32000, 44100 or 48000 Hz) and target_ms in 20..150 ms.
 *  - third_party/oi_sbc/srce/ is built with -fwrapv -fno-sanitize=shift,signed-integer-overflow as in
 *    test/sink/run.sh (documented known behaviour on noisy frames).
 *  - No mutable static state exists in btc_media_rx.cpp, sink_media.c, sbc_dec.c, oi_sbc or sink_jbuf.c.
 */
#include "btc_l2cap_avdtp.h"
#include "btc_media_rx.h"
#include "sbc_dec.h"
#include "sink_jbuf.h"
#include "sink_media.h"

#include <cstdlib>
#include <cstring>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <vector>

namespace {

constexpr uint16_t kMaxMediaPkt  = static_cast<uint16_t>(BTC_L2CAP_LOCAL_MTU); /* 668 B */
constexpr uint16_t kMaxRawFrame  = static_cast<uint16_t>(SBC_DECODER_MAX_FRAME_BYTES + 16u);
constexpr uint32_t kMaxTargetMs  = 150u;
constexpr uint32_t kMaxRate      = 48000u;
constexpr uint32_t kMaxReadFrms  = 512u;
constexpr size_t   kMaxSteps     = 256u;

const uint32_t kRates[4] = { 16000u, 32000u, 44100u, 48000u };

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

struct MediaState {
    sink_media_t     media   = {};
    btc_media_rx_t   mono_rx = {};
    sbc_decoder_t    alt_dec = {};
    sink_jbuf_t      jb      = {};
    uint8_t          mode    = 0u;
    volatile int32_t sink    = 0;
};

void cb_put_pcm(void *ctx, const int16_t *pcm, uint32_t frames)
{
    MediaState *st = static_cast<MediaState *>(ctx);
    if (pcm) {
        (void)sink_jbuf_write(&st->jb, pcm, frames);
    } else {
        (void)sink_jbuf_write_silence(&st->jb, frames);
    }
}

void cb_mono_frame(void *ctx, const uint8_t *frame, uint16_t len, uint32_t ts)
{
    MediaState      *st = static_cast<MediaState *>(ctx);
    int16_t          pcm[2u * SBC_DECODER_MAX_FRAME_SAMPLES];
    int16_t          stereo[2u * SBC_DECODER_MAX_FRAME_SAMPLES];
    sbc_frame_info_t fi = {};
    st->sink ^= static_cast<int32_t>(ts);
    if (sbc_decoder_decode(&st->alt_dec, frame, len, pcm, 2u * SBC_DECODER_MAX_FRAME_SAMPLES, &fi) == SBC_DECODER_OK) {
        if (fi.channels == 1u) {
            for (uint16_t i = 0u; i < fi.samples; i++) {
                stereo[2u * i]      = pcm[i];
                stereo[2u * i + 1u] = pcm[i];
            }
            (void)sink_jbuf_write(&st->jb, stereo, fi.samples);
        } else {
            (void)sink_jbuf_write(&st->jb, pcm, fi.samples);
        }
    } else {
        uint16_t samples = 0u;
        if (btc_sbc_frame_bytes(frame, len, &samples) > 0u && samples > 0u) {
            (void)sink_jbuf_write_silence(&st->jb, samples);
        }
    }
}

void prime_jbuf(sink_jbuf_t *jb)
{
    const uint32_t need = jb->target;
    if (need > 0u) {
        (void)sink_jbuf_write_silence(jb, need);
    }
}

void init_state(MediaState *st, int16_t *jbuf_mem, uint32_t cap, uint8_t mode)
{
    st->mode = static_cast<uint8_t>(mode % 6u);
    uint32_t rate      = 44100u;
    uint32_t target_ms = 150u;
    uint32_t max_ppm   = 1000u;
    bool     scms_t    = false;
    bool     pre_prime = false;

    switch (st->mode) {
    case 0u:
        break;
    case 1u:
        rate   = 48000u;
        scms_t = true;
        break;
    case 2u:
        rate      = 44100u;
        target_ms = 40u;
        max_ppm   = 5000u;
        pre_prime = true;
        break;
    case 3u:
        rate      = 16000u;
        target_ms = 20u;
        max_ppm   = SINK_JBUF_PPM_MAX;
        pre_prime = true;
        break;
    case 4u:
        rate      = 32000u;
        target_ms = 60u;
        max_ppm   = 1000u;
        break;
    default: /* mode 5: mSBC */
        rate      = 16000u;
        target_ms = 40u;
        max_ppm   = 1000u;
        pre_prime = true;
        break;
    }

    sink_jbuf_init(&st->jb, jbuf_mem, cap, max_ppm);
    sink_jbuf_start(&st->jb, rate, target_ms);

    const sink_media_ops_t mops = { cb_put_pcm, nullptr, st };
    sink_media_init(&st->media, &mops);
    sink_media_start(&st->media, scms_t, st->jb.target);

    btc_media_rx_init(&st->mono_rx, cb_mono_frame, st);
    btc_media_rx_set_scms_t(&st->mono_rx, scms_t);
    sbc_decoder_init(&st->alt_dec, st->mode == 5u, false);

    if (pre_prime) {
        prime_jbuf(&st->jb);
    }
}

} /* namespace */

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!data || size < 1u) {
        return 0;
    }

    const uint32_t cap = sink_jbuf_capacity(kMaxTargetMs, kMaxRate);
    std::vector<int16_t> jbuf_mem(static_cast<size_t>(cap) * 2u, 0);

    Reader        r{ data, size, 0u };
    const uint8_t mode = r.u8();

    MediaState st;
    init_state(&st, jbuf_mem.data(), cap, mode);

    int16_t read_out[2u * kMaxReadFrms];

    for (size_t step = 0u; step < kMaxSteps && r.has(1u); step++) {
        const uint8_t op = static_cast<uint8_t>(r.u8() & 0x0Fu);
        if (op <= 7u) {
            if (!r.has(2u)) {
                break;
            }
            size_t len = static_cast<size_t>(r.u16_le() % (kMaxMediaPkt + 1u));
            if (len > r.rem()) {
                len = r.rem();
            }
            ExactBuf buf(r.p + r.pos, len);
            r.pos += len;
            if (!buf.ok) {
                return 0;
            }
            if (st.mode <= 3u) {
                sink_media_feed(&st.media, buf.data(), static_cast<uint16_t>(len));
            } else if (st.mode == 4u) {
                btc_media_rx_feed(&st.mono_rx, buf.data(), static_cast<uint16_t>(len));
            } else {
                int16_t          pcm[SBC_DECODER_MAX_FRAME_SAMPLES];
                int16_t          stereo[2u * SBC_DECODER_MAX_FRAME_SAMPLES];
                sbc_frame_info_t fi = {};
                if (sbc_decoder_decode(&st.alt_dec, buf.data(), len, pcm, SBC_DECODER_MAX_FRAME_SAMPLES, &fi) ==
                    SBC_DECODER_OK) {
                    for (uint16_t i = 0u; i < fi.samples; i++) {
                        stereo[2u * i]      = pcm[i];
                        stereo[2u * i + 1u] = pcm[i];
                    }
                    (void)sink_jbuf_write(&st.jb, stereo, fi.samples);
                }
            }
            continue;
        }

        switch (op) {
        case 8u:
        case 9u:
        case 10u: {
            const uint8_t  b      = r.u8();
            const uint32_t frames = (b == 0u) ? 256u : static_cast<uint32_t>(b) * 2u;
            const uint32_t got    = sink_jbuf_read(&st.jb, read_out, frames);
            st.sink ^= static_cast<int32_t>(got ^ sink_jbuf_avg(&st.jb));
            if (got > 0u) {
                st.sink ^= read_out[0] ^ read_out[2u * got - 1u];
            }
            break;
        }
        case 11u: {
            if (!r.has(2u)) {
                break;
            }
            size_t len = static_cast<size_t>(r.u16_le() % (kMaxRawFrame + 1u));
            if (len > r.rem()) {
                len = r.rem();
            }
            ExactBuf buf(r.p + r.pos, len);
            r.pos += len;
            if (!buf.ok) {
                return 0;
            }
            sbc_frame_info_t fi = {};
            int16_t          pcm[2u * SBC_DECODER_MAX_FRAME_SAMPLES];
            const bool       msbc = (st.mode == 5u);
            (void)sbc_frame_probe(buf.data(), len, msbc, &fi);
            (void)sbc_decoder_decode(&st.alt_dec, buf.data(), len, pcm, 2u * SBC_DECODER_MAX_FRAME_SAMPLES, &fi);
            st.sink ^= static_cast<int32_t>(fi.bytes ^ fi.samples);
            break;
        }
        case 12u: {
            const uint8_t  cfg  = r.u8();
            const uint8_t  t_b  = r.u8();
            const uint32_t rate = kRates[cfg & 0x03u];
            const bool     scms = (cfg & 0x04u) != 0u;
            const uint32_t tms  = 20u + static_cast<uint32_t>(t_b % (kMaxTargetMs - 19u));
            sink_jbuf_start(&st.jb, rate, tms);
            sink_media_start(&st.media, scms, st.jb.target);
            btc_media_rx_set_scms_t(&st.mono_rx, scms);
            break;
        }
        case 13u:
            sink_jbuf_stop(&st.jb);
            break;
        case 14u:
            sink_jbuf_flush(&st.jb);
            break;
        default: {
            const uint8_t n = r.u8();
            if (n > 0u) {
                (void)sink_jbuf_write_silence(&st.jb, static_cast<uint32_t>(n) * 8u);
            }
            sink_jbuf_clear_stats(&st.jb);
            break;
        }
        }
    }
    return 0;
}
