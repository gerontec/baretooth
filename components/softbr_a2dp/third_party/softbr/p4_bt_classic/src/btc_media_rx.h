/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The media packets of an A2DP sink, taken apart: RTP (RFC 3550: version 2, CSRC list, header extension and padding
 * skipped), the SCMS-T content protection header when the stream has one, and the SBC payload header (A2DP 1.3,
 * 4.3.4): either whole frames, as many as its count says, or one frame in fragments (F set; S on the first, L on the
 * last; the count is the fragments still to come with this one). Every frame goes to the callback with the RTP
 * timestamp of its first sample. Sequence numbers tell lost packets (counted) and late ones (repeated or out of order,
 * dropped).
 *
 * Plain data and functions, no heap: one per stream, fed by the task that takes the media channel
 * (btc_upper_ops_t.on_media_rx). About 560 bytes, most of it the buffer for one fragmented frame.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The longest SBC frame: dual channel, 8 subbands, 16 blocks, bitpool 128. */
#define BTC_MEDIA_RX_FRAME_MAX 524u

typedef void (*btc_media_rx_frame_cb_t)(void *ctx, const uint8_t *frame, uint16_t len, uint32_t rtp_timestamp);

typedef struct {
    uint32_t packets;      /* packets taken */
    uint32_t lost;         /* packets missing, by the sequence numbers */
    uint32_t late;         /* packets older than one taken before them (repeated or reordered): dropped */
    uint32_t frames;       /* SBC frames handed on */
    uint32_t bad;          /* packets, or frames in them, that did not parse: dropped */
    uint32_t frag_dropped; /* fragmented frames given up for a missing fragment */
} btc_media_rx_stats_t;

typedef struct {
    btc_media_rx_frame_cb_t cb;
    void                   *ctx;
    bool                    cp_header; /* SCMS-T: one content protection byte before the payload header */
    bool                    have_seq;
    uint16_t                next_seq;
    btc_media_rx_stats_t    st;
    bool                    frag_on;   /* a fragmented frame is being put together */
    uint8_t                 frag_left; /* the fragments the last one said were still to come, itself included */
    uint16_t                frag_len;
    uint32_t                frag_ts;
    uint8_t                 frag[BTC_MEDIA_RX_FRAME_MAX];
} btc_media_rx_t;

void btc_media_rx_init(btc_media_rx_t *rx, btc_media_rx_frame_cb_t cb, void *ctx);
/* Whether the stream carries SCMS-T (btc_stream_cfg_t.scms_t); also starts the sequence numbers again. */
void btc_media_rx_set_scms_t(btc_media_rx_t *rx, bool on);
void btc_media_rx_feed(btc_media_rx_t *rx, const uint8_t *pkt, uint16_t len);

/* The length of the SBC frame whose header is at `hdr` and its samples per channel, from the header (4 bytes of it);
 * 0 when it is no SBC frame header. */
uint16_t btc_sbc_frame_bytes(const uint8_t *hdr, size_t len, uint16_t *samples);

#ifdef __cplusplus
}
#endif
