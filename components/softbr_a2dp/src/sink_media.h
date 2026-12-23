/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The sink's media path between the protocol layer and the jitter buffer: media packets (RTP header onwards) are
 * taken apart (btc_media_rx.h), each SBC frame decoded, and the PCM handed on in order. What is lost on the way
 * becomes silence of its length, so that the sound after it stays in time: packets missing by their sequence numbers
 * (as far as the RTP timestamps agree, and up to max_gap samples: after more the buffer is better off running dry and
 * priming again), and frames that do not decode.
 *
 * Plain functions, no heap, no locks: one per stream, fed by one task. About 2.8 KB, most of it the decoder.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "btc_media_rx.h"
#include "sbc_dec.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* `frames` stereo frames (interleaved), or that much silence when pcm is NULL. */
    void (*put)(void *ctx, const int16_t *pcm, uint32_t frames);
    /* Asked first with each SBC frame as received, with its RTP timestamp: true when it takes the frame (no decoding).
     * NULL: every frame is decoded. */
    bool (*raw)(void *ctx, const uint8_t *frame, uint16_t len, uint32_t rtp_timestamp);
    void *ctx;
} sink_media_ops_t;

typedef struct {
    sink_media_ops_t ops;
    btc_media_rx_t   rx;
    sbc_decoder_t    dec;
    int16_t          pcm[2u * SBC_DECODER_MAX_FRAME_SAMPLES];
    bool             have_ts;   /* next_ts: the timestamp expected after the last frame */
    uint32_t         next_ts;
    uint32_t         lost_seen; /* rx.st.lost at the last frame */
    uint32_t         max_gap;
    uint32_t         frames;    /* SBC frames decoded, or taken by ops.raw */
    uint32_t         frames_bad;
    uint32_t         concealed; /* samples of silence for lost packets and bad frames */
} sink_media_t;

/* A new stream: all counters from zero. */
void sink_media_init(sink_media_t *m, const sink_media_ops_t *ops);
/* The stream started (again): the decoder's filters and the packets' sequence numbers from the start. scms_t: each
 * packet has a content protection byte. max_gap: the longest gap of lost packets filled with silence, in samples. */
void sink_media_start(sink_media_t *m, bool scms_t, uint32_t max_gap);
void sink_media_feed(sink_media_t *m, const uint8_t *pkt, uint16_t len);

#ifdef __cplusplus
}
#endif
