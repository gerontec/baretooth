/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The media packets of an A2DP sink (see btc_media_rx.h).
 */
#include "btc_media_rx.h"

#include <string.h>

namespace {

uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)rd16(p) << 16) | rd16(&p[2]);
}

/* The rest of a frame given up: its later fragments are passed over, not counted as bad. */
const uint8_t kSkipRest = 0xFFu;

void drop_fragment(btc_media_rx_t *rx)
{
    if (rx->frag_on) {
        rx->st.frag_dropped++;
        rx->frag_on   = false;
        rx->frag_left = kSkipRest;
    }
}

void frame_out(btc_media_rx_t *rx, const uint8_t *f, uint16_t len, uint32_t ts)
{
    rx->st.frames++;
    if (rx->cb) {
        rx->cb(rx->ctx, f, len, ts);
    }
}

} /* namespace */

extern "C" uint16_t btc_sbc_frame_bytes(const uint8_t *h, size_t len, uint16_t *samples)
{
    if (h == nullptr || len < 4u || h[0] != 0x9Cu) {
        return 0u;
    }
    const unsigned blocks   = 4u * (((h[1] >> 4) & 0x03u) + 1u);
    const unsigned mode     = (h[1] >> 2) & 0x03u;
    const unsigned subbands = (h[1] & 0x01u) ? 8u : 4u;
    const unsigned channels = mode == 0u ? 1u : 2u;
    const unsigned bitpool  = h[2];
    const bool     shared   = mode >= 2u; /* stereo, joint stereo: one bitpool for both channels */
    if (bitpool < 2u || bitpool > (shared ? 32u : 16u) * subbands || bitpool > 250u) {
        return 0u;
    }
    unsigned bits = blocks * bitpool * (shared ? 1u : channels) + (mode == 3u ? subbands : 0u);
    if (samples) {
        *samples = (uint16_t)(blocks * subbands);
    }
    return (uint16_t)(4u + subbands * channels / 2u + (bits + 7u) / 8u);
}

extern "C" void btc_media_rx_init(btc_media_rx_t *rx, btc_media_rx_frame_cb_t cb, void *ctx)
{
    if (rx) {
        memset(rx, 0, sizeof(*rx));
        rx->cb  = cb;
        rx->ctx = ctx;
    }
}

extern "C" void btc_media_rx_set_scms_t(btc_media_rx_t *rx, bool on)
{
    if (rx) {
        rx->cp_header = on;
        rx->have_seq  = false;
        rx->frag_on   = false;
    }
}

extern "C" void btc_media_rx_feed(btc_media_rx_t *rx, const uint8_t *pkt, uint16_t len)
{
    if (!rx || !pkt) {
        return;
    }
    /* RTP: V=2, P, X, CC; M, PT; sequence number; timestamp; SSRC; CSRCs; extension. */
    if (len < 12u || (pkt[0] >> 6) != 2u) {
        rx->st.bad++;
        return;
    }
    uint32_t at  = 12u + 4u * (pkt[0] & 0x0Fu);
    uint32_t end = len;
    if (pkt[0] & 0x10u) {
        if (at + 4u > end) {
            rx->st.bad++;
            return;
        }
        at += 4u + 4u * (uint32_t)rd16(&pkt[at + 2u]);
    }
    if (pkt[0] & 0x20u) {
        const uint8_t pad = pkt[len - 1u];
        if (pad == 0u || pad > end) {
            rx->st.bad++;
            return;
        }
        end -= pad;
    }
    if (rx->cp_header) {
        at++; /* SCMS-T: the copy bits, not used here */
    }
    if (at >= end) {
        rx->st.bad++;
        return;
    }

    const uint16_t seq = rd16(&pkt[2]);
    const uint32_t ts  = rd32(&pkt[4]);
    if (rx->have_seq) {
        const uint16_t gap = (uint16_t)(seq - rx->next_seq);
        if (gap >= 0x8000u) {
            rx->st.late++;
            return;
        }
        if (gap != 0u) {
            rx->st.lost += gap;
            drop_fragment(rx); /* its next fragment may be among the lost */
        }
    }
    rx->have_seq = true;
    rx->next_seq = (uint16_t)(seq + 1u);
    rx->st.packets++;

    const uint8_t  ph    = pkt[at++];
    const uint8_t  count = (uint8_t)(ph & 0x0Fu);
    const uint8_t *p     = &pkt[at];
    const uint32_t n     = end - at;

    if ((ph & 0x80u) == 0u) {
        /* Whole frames. */
        drop_fragment(rx);
        rx->frag_left = 0u;
        uint32_t used = 0u, t = ts;
        for (uint8_t i = 0u; i < count; i++) {
            uint16_t samples = 0u;
            const uint16_t fl = btc_sbc_frame_bytes(&p[used], n - used, &samples);
            if (fl == 0u || used + fl > n) {
                rx->st.bad++;
                return;
            }
            frame_out(rx, &p[used], fl, t);
            used += fl;
            t += samples;
        }
        return;
    }

    /* One fragment of a frame. */
    if (ph & 0x40u) {
        drop_fragment(rx);
        rx->frag_on  = true;
        rx->frag_len = 0u;
        rx->frag_ts  = ts;
    } else if (!rx->frag_on) {
        if (rx->frag_left != kSkipRest) {
            rx->st.bad++; /* a fragment of no frame begun */
        } else if (ph & 0x20u) {
            rx->frag_left = 0u; /* the last of a frame given up */
        }
        return;
    } else if (count + 1u != rx->frag_left) {
        drop_fragment(rx); /* out of step */
        return;
    }
    rx->frag_left = count;
    if (count == 0u || rx->frag_len + n > sizeof(rx->frag)) {
        drop_fragment(rx);
        return;
    }
    memcpy(&rx->frag[rx->frag_len], p, n);
    rx->frag_len = (uint16_t)(rx->frag_len + n);
    if ((ph & 0x20u) == 0u) {
        return; /* more to come */
    }
    rx->frag_on   = false;
    rx->frag_left = 0u;
    const uint16_t fl = btc_sbc_frame_bytes(rx->frag, rx->frag_len, nullptr);
    if (count != 1u || fl == 0u || fl > rx->frag_len) {
        rx->st.frag_dropped++;
        return;
    }
    frame_out(rx, rx->frag, fl, rx->frag_ts);
}
