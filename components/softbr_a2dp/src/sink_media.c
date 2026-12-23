/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The sink's media path (see sink_media.h).
 */
#include "sink_media.h"

#include <string.h>

#include "sink_jbuf.h"

static void silence(sink_media_t *m, uint32_t frames)
{
    m->concealed += frames;
    m->ops.put(m->ops.ctx, NULL, frames);
}

static void on_frame(void *ctx, const uint8_t *frame, uint16_t len, uint32_t ts)
{
    sink_media_t *m = (sink_media_t *)ctx;
    if (m->ops.raw && m->ops.raw(m->ops.ctx, frame, len, ts)) {
        m->frames++;
        m->have_ts = false; /* nothing decoded in between: a gap is not filled */
        return;
    }
    sbc_frame_info_t fi;
    uint32_t   samples = 0u;
    const bool ok = sbc_decoder_decode(&m->dec, frame, len, m->pcm, sizeof(m->pcm) / sizeof(m->pcm[0]), &fi) ==
                    SBC_DECODER_OK;
    if (ok) {
        samples = fi.samples;
        m->frames++;
    } else {
        uint16_t n = 0u;
        (void)btc_sbc_frame_bytes(frame, len, &n); /* btc_media_rx found its length in the header: so here too */
        samples = n;
        m->frames_bad++;
    }
    if (samples == 0u) {
        return;
    }
    if (m->have_ts) {
        const uint32_t gap = sink_jbuf_gap(m->next_ts, ts, m->rx.st.lost != m->lost_seen, m->max_gap);
        if (gap > 0u) {
            silence(m, gap);
        }
    }
    if (ok) {
        m->ops.put(m->ops.ctx, m->pcm, samples);
    } else {
        silence(m, samples);
    }
    m->have_ts   = true;
    m->next_ts   = ts + samples;
    m->lost_seen = m->rx.st.lost;
}

void sink_media_init(sink_media_t *m, const sink_media_ops_t *ops)
{
    memset(m, 0, sizeof(*m));
    m->ops = *ops;
    btc_media_rx_init(&m->rx, on_frame, m);
    sbc_decoder_init(&m->dec, false, true);
}

void sink_media_start(sink_media_t *m, bool scms_t, uint32_t max_gap)
{
    sbc_decoder_init(&m->dec, false, true);
    btc_media_rx_set_scms_t(&m->rx, scms_t);
    m->have_ts   = false;
    m->lost_seen = m->rx.st.lost;
    m->max_gap   = max_gap;
}

void sink_media_feed(sink_media_t *m, const uint8_t *pkt, uint16_t len)
{
    btc_media_rx_feed(&m->rx, pkt, len);
}
