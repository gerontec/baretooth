/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * SBC decoder for a stream that is received: any frame of A2DP Appendix B (mono, dual channel, stereo and joint
 * stereo, 4 or 8 subbands, 4 to 16 blocks, loudness or SNR allocation, 16 to 48 kHz) and mSBC (HFP wide band speech).
 * Integer arithmetic, no heap. A wrapper around the OI decoder in third_party/oi_sbc.
 *
 * (sbc_decode_frame in sbc_enc.h is another decoder: floating point, 8 subbands, for the tests of the encoder.)
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SBC_DECODER_MAX_FRAME_BYTES   524u /* dual channel, 8 subbands, 16 blocks, bitpool 128 */
#define SBC_DECODER_MAX_FRAME_SAMPLES 128u /* per channel */

typedef enum {
    SBC_DECODER_OK         = 0,
    SBC_DECODER_ERR_ARG    = -1, /* NULL pointer */
    SBC_DECODER_ERR_SHORT  = -2, /* the input ends before the frame does */
    SBC_DECODER_ERR_SYNC   = -3, /* the input does not begin with the syncword (0x9C, for mSBC 0xAD) */
    SBC_DECODER_ERR_HEADER = -4, /* a bitpool that the frame's mode and subbands do not allow */
    SBC_DECODER_ERR_CRC    = -5, /* header, join flags or scale factors are damaged */
    SBC_DECODER_ERR_SPACE  = -6, /* the PCM buffer is too small for the frame */
} sbc_decoder_err_t;

typedef struct {
    uint32_t sample_rate; /* Hz */
    uint16_t samples;     /* per channel: blocks * subbands */
    uint16_t bytes;       /* length of the encoded frame */
    uint8_t  blocks;      /* 4, 8, 12, 16; 15 for mSBC */
    uint8_t  subbands;    /* 4 or 8 */
    uint8_t  channels;    /* in the frame: 1 or 2 */
    uint8_t  mode;        /* 0 mono, 1 dual channel, 2 stereo, 3 joint stereo (as sbc_mode_t) */
    uint8_t  alloc;       /* 0 loudness, 1 SNR */
    uint8_t  bitpool;
} sbc_frame_info_t;

/* Synthesis history per channel in units of 8 samples, 16 at the least. A longer one is moved less often: 27 saves
 * about 1 % of the decoder's time for 352 bytes more. */
#ifndef SBC_DECODER_FILTER_BUFFERS
#define SBC_DECODER_FILTER_BUFFERS 16u
#endif

/* The decoder's whole state: 1640 bytes on a 32-bit chip. Decoding also takes about 750 bytes of stack. */
typedef struct {
    void    *ctx[24];
    uint32_t data[(1024u + 32u * SBC_DECODER_FILTER_BUFFERS) / 4u];
    uint32_t rate;     /* the stream's format so far: a change starts the filters again */
    uint8_t  subbands;
    uint8_t  channels;
    bool     msbc;
    bool     stereo_out;
} sbc_decoder_t;

/* msbc: decode mSBC frames instead of SBC ones. stereo_out: mono frames give both channels, so that the output always
 * is interleaved stereo; otherwise the output has the channels of the frame. */
void sbc_decoder_init(sbc_decoder_t *dec, bool msbc, bool stereo_out);

/* The format and the length of the frame at `in` from its header, of which 4 bytes must be there: `info` is filled
 * also when the frame is longer than `len` (SBC_DECODER_ERR_SHORT with info->bytes set). The CRC is not checked. */
int sbc_frame_probe(const uint8_t *in, size_t len, bool msbc, sbc_frame_info_t *info);

/* Decodes the frame at the start of `in`: info->samples samples per channel to `pcm`, which has room for `pcm_cap`
 * int16_t in all. info->bytes is where the next frame starts; `info` may be NULL. Returns SBC_DECODER_OK or an error,
 * with which nothing is written to `pcm` and the filters stay as they were. */
int sbc_decoder_decode(sbc_decoder_t *dec, const uint8_t *in, size_t len, int16_t *pcm, size_t pcm_cap,
                       sbc_frame_info_t *info);

#ifdef __cplusplus
}
#endif
