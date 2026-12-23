/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AAC pass-through: access units taken from a file as they are (no decoding, no encoding) and sent as A2DP media
 * packets.
 *
 * A2DP 1.4.1 section 4.5: the codec information element (6 octets), and the payload is MPEG-4 LATM as RFC 6416
 * section 6 defines it, with muxConfigPresent = 1: every AudioMuxElement carries its StreamMuxConfig in band.
 * MPEG-2 AAC LC goes out the same way, as MPEG-4 AAC LC (object type 2). Here one AudioMuxElement holds one access
 * unit (numSubFrames 0, one program, one layer), the configuration is in every element (as Android's encoder sends
 * it), and an element that does not fit one media packet is cut into several (RFC 6416 section 6.3): all of them
 * have the access unit's timestamp, the last one has the marker bit.
 *
 * Plain data and functions, no locking, nothing allocated: host-testable. Built with SOFTBR_WITH_AAC=1
 * (CONFIG_SOFTBR_AAC).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "btc_media_queue.h"
#include "softbr_features.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BTC_CODEC_SBC 0u
#define BTC_CODEC_AAC 2u /* A2DP media codec type MPEG-2,4 AAC */

#define BTC_AAC_IE_LEN       6u    /* the codec information element */
#define BTC_AAC_UNIT_SAMPLES 1024u /* samples per channel in one AAC-LC access unit */
/* The largest access unit: 6144 bits for each of two channels (ISO/IEC 14496-3, 4.5.3.2). */
#define BTC_AAC_UNIT_MAX 1536u
/* ... and its AudioMuxElement at most: ten bytes of head, seven of length. */
#define BTC_AAC_ELEMENT_MAX (BTC_AAC_UNIT_MAX + 17u)
/* How many end points with AAC-LC of a sink are remembered. */
#define BTC_AAC_SEPS 3u
/* The RTP header before the LATM bytes in a media packet. */
#define BTC_AAC_RTP_HDR 12u
/* audioMuxVersion of the elements btc_aac_tx_init sets up: 1 as Android sends, 0 for a sink that takes only that. */
#ifndef BTC_AAC_MUX_VERSION
#define BTC_AAC_MUX_VERSION 1u
#endif

/* Octet 0 of the element: object types. */
#define BTC_AAC_OBJ_MPEG2_LC 0x80u
#define BTC_AAC_OBJ_MPEG4_LC 0x40u
#define BTC_AAC_OBJ_HE       0x08u /* A2DP 1.4 */
#define BTC_AAC_OBJ_HE_V2    0x04u /* A2DP 1.4 */
/* Octet 2, low half: channels. */
#define BTC_AAC_CH_ONE 0x08u
#define BTC_AAC_CH_TWO 0x04u
/* Octet 3, top bit. */
#define BTC_AAC_VBR 0x80u

/* The 12-bit sampling frequency field (octet 1 and the top half of octet 2) for a rate: 8000 Hz is bit 11, 96000 Hz
 * bit 0; 0 for a rate the field has no bit for. */
uint16_t btc_aac_rate_bits(uint32_t sample_rate);
uint16_t btc_aac_ie_rates(const uint8_t ie[BTC_AAC_IE_LEN]);
uint32_t btc_aac_ie_bitrate(const uint8_t ie[BTC_AAC_IE_LEN]);
/* The rate and the channel count a configuration names (one bit each); 0 when it names none. */
uint32_t btc_aac_ie_rate(const uint8_t ie[BTC_AAC_IE_LEN]);
uint8_t  btc_aac_ie_channels(const uint8_t ie[BTC_AAC_IE_LEN]);

/* The configuration for a stream of `sample_rate` and `channels` (1 or 2) that a sink with capabilities `caps`
 * takes: MPEG-2 AAC LC when the sink offers it (every sink has to), else MPEG-4 AAC LC; VBR when offered; the bit
 * rate is `peak_bitrate` (bit/s, 0 when not known), no higher than the sink's when it gives one. False: the sink
 * takes no AAC-LC at that rate and channel count. */
bool btc_aac_pick(const uint8_t caps[BTC_AAC_IE_LEN], uint32_t sample_rate, uint8_t channels, uint32_t peak_bitrate,
                    uint8_t cfg[BTC_AAC_IE_LEN]);

/* The head of every AudioMuxElement: useSameStreamMux = 0, then the StreamMuxConfig with an AudioSpecificConfig for
 * AAC-LC (object type 2, the rate's index, the channels, 1024 samples a frame). */
typedef struct {
    uint8_t head[10];
    uint8_t head_bits;
} btc_latm_t;

/* `mux_version` 0 or 1 (audioMuxVersion; 1 adds taraBufferFullness and the config's length, as Android sends).
 * False: no AAC sampling frequency index for the rate, or channels not 1 or 2. */
bool btc_latm_init(btc_latm_t *l, uint32_t sample_rate, uint8_t channels, uint8_t mux_version);

/* Bytes of the AudioMuxElement for an access unit of `unit_len` bytes. */
uint16_t btc_latm_len(const btc_latm_t *l, uint16_t unit_len);

/* Bytes [from, from + n) of the AudioMuxElement of the access unit that lies in `a` then `b` (the two parts of a
 * ring buffer; `b` may be empty), written to `out`. The element is never held whole: a caller cuts it into media
 * packets as it goes. */
void btc_latm_read(const btc_latm_t *l, const uint8_t *a, uint16_t a_len, const uint8_t *b, uint16_t b_len,
                   uint16_t from, uint16_t n, uint8_t *out);

/* The sender: RTP numbering and the cutting of elements into media packets of at most `frag_max` LATM bytes. */
typedef struct {
    btc_latm_t latm;
    uint32_t   ssrc;
    uint32_t   ts;        /* of the next access unit, in samples */
    uint16_t   seq;       /* of the next media packet */
    uint16_t   frag_max;
    /* Counters since btc_aac_tx_init. */
    uint32_t   units_sent;  /* queued, that is */
    uint32_t   units_lost;  /* given up (btc_aac_tx_skip) */
    uint32_t   units_split; /* that needed more than one media packet */
    uint16_t   largest;     /* the longest access unit */
} btc_aac_tx_t;

/* `media_mtu`: the peer's MTU on the media channel; `pkt_max`: the most bytes the sending side takes in one L2CAP
 * payload (both RTP header included). False: too short (btc_aac_mtu_ok), or a rate or channel count AAC does not have. */
bool btc_aac_tx_init(btc_aac_tx_t *t, uint32_t sample_rate, uint8_t channels, uint16_t media_mtu, uint16_t pkt_max);

/* Whether the media packets of the largest access unit all fit in the queue on a media channel of that MTU: 142 bytes
 * and up with 12 packets, 61 with 32. A shorter one, which L2CAP allows, would never carry such a unit. */
bool btc_aac_mtu_ok(uint16_t media_mtu);

/* Media packets an access unit of `unit_len` bytes takes; 0 before a btc_aac_tx_init that worked. */
uint8_t btc_aac_tx_packets(const btc_aac_tx_t *t, uint16_t unit_len);

/* Puts the media packets of one access unit (in `a` then `b`) at the end of the queue, RTP header and all: each
 * queue entry is a whole L2CAP payload, `frames` 1 on the last packet of the unit. False, and nothing queued, when the
 * queue has no room for all of them or the unit is empty or longer than BTC_AAC_UNIT_MAX. */
bool btc_aac_tx_queue(btc_aac_tx_t *t, btc_media_queue_t *q, const uint8_t *a, uint16_t a_len, const uint8_t *b,
                      uint16_t b_len);

/* An access unit given up: its numbers are skipped, so that the receiver sees one packet missing. */
void btc_aac_tx_skip(btc_aac_tx_t *t);

/* 3-slot packets per second, in tenths, that a stream of `avg_bitrate` bit/s at `sample_rate` takes on a link of
 * `slot3_cap`-byte 3-slot packets (BR_DEFAULT_DH3_CAP): L2CAP, RTP and LATM headers included, and half a packet a
 * media packet for the last one that is not full. */
uint32_t btc_aac_link_load_x10(uint32_t avg_bitrate, uint32_t sample_rate, uint16_t slot3_cap);

#ifdef __cplusplus
}
#endif
