/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * SBC decoder: the OI decoder behind a small interface (see sbc_dec.h).
 */
#include "sbc_dec.h"

#include <string.h>

#include "oi_codec_sbc.h"

#define SYNC_SBC  0x9Cu
#define SYNC_MSBC 0xADu

/* The OI bit reader loads up to three bytes past the last one it uses. */
#define READ_AHEAD 3u

_Static_assert(sizeof(OI_CODEC_SBC_DECODER_CONTEXT) <= sizeof(((sbc_decoder_t *)0)->ctx), "room for the OI context");
_Static_assert(SBC_DECODER_FILTER_BUFFERS >= SBC_CODEC_MIN_FILTER_BUFFERS, "the OI decoder needs a longer history");
_Static_assert(sizeof(((sbc_decoder_t *)0)->data) ==
                   CODEC_DATA_WORDS(SBC_MAX_CHANNELS, SBC_DECODER_FILTER_BUFFERS) * sizeof(OI_UINT32),
               "the buffers the OI decoder asks for");

static void restart(sbc_decoder_t *dec)
{
    memset(dec->ctx, 0, sizeof(dec->ctx));
    memset(dec->data, 0, sizeof(dec->data));
    (void)OI_CODEC_SBC_DecoderReset((OI_CODEC_SBC_DECODER_CONTEXT *)dec->ctx, (OI_UINT32 *)dec->data,
                                    sizeof(dec->data), SBC_MAX_CHANNELS, SBC_MAX_CHANNELS, FALSE,
                                    dec->msbc ? TRUE : FALSE);
}

void sbc_decoder_init(sbc_decoder_t *dec, bool msbc, bool stereo_out)
{
    if (dec == NULL) {
        return;
    }
    memset(dec, 0, sizeof(*dec));
    dec->msbc       = msbc;
    dec->stereo_out = stereo_out;
    restart(dec);
}

int sbc_frame_probe(const uint8_t *in, size_t len, bool msbc, sbc_frame_info_t *info)
{
    static const uint16_t k_rate[4] = { 16000u, 32000u, 44100u, 48000u };

    if (in == NULL || info == NULL) {
        return SBC_DECODER_ERR_ARG;
    }
    memset(info, 0, sizeof(*info));
    if (len < SBC_HEADER_LEN) {
        return SBC_DECODER_ERR_SHORT;
    }
    if (in[0] != (msbc ? SYNC_MSBC : SYNC_SBC)) {
        return SBC_DECODER_ERR_SYNC;
    }
    if (msbc) {
        /* Bytes 1 and 2 are reserved, the format is fixed. */
        info->sample_rate = 16000u;
        info->blocks      = 15u;
        info->subbands    = 8u;
        info->channels    = 1u;
        info->bitpool     = 26u;
    } else {
        info->sample_rate = k_rate[in[1] >> 6];
        info->blocks      = (uint8_t)(4u * (((in[1] >> 4) & 0x03u) + 1u));
        info->mode        = (in[1] >> 2) & 0x03u;
        info->channels    = info->mode == SBC_MONO ? 1u : 2u;
        info->alloc       = (in[1] >> 1) & 0x01u;
        info->subbands    = (in[1] & 0x01u) ? 8u : 4u;
        info->bitpool     = in[2];
    }
    info->samples = (uint16_t)(info->blocks * info->subbands);

    /* One bitpool for both channels (stereo, joint stereo) or one for each. */
    const bool     shared = info->mode == SBC_STEREO || info->mode == SBC_JOINT_STEREO;
    const unsigned most   = (shared ? 32u : 16u) * info->subbands;
    if (info->bitpool < SBC_MIN_BITPOOL || info->bitpool > SBC_MAX_BITPOOL || info->bitpool > most) {
        return SBC_DECODER_ERR_HEADER;
    }
    unsigned bits = (unsigned)info->blocks * info->bitpool * (shared ? 1u : info->channels);
    if (info->mode == SBC_JOINT_STEREO) {
        bits += info->subbands;
    }
    info->bytes = (uint16_t)(SBC_HEADER_LEN + info->subbands * info->channels / 2u + (bits + 7u) / 8u);
    return info->bytes <= len ? SBC_DECODER_OK : SBC_DECODER_ERR_SHORT;
}

int sbc_decoder_decode(sbc_decoder_t *dec, const uint8_t *in, size_t len, int16_t *pcm, size_t pcm_cap,
                       sbc_frame_info_t *info)
{
    sbc_frame_info_t fi;
    if (dec == NULL || pcm == NULL) {
        return SBC_DECODER_ERR_ARG;
    }
    const int err = sbc_frame_probe(in, len, dec->msbc, &fi);
    if (info != NULL) {
        *info = fi;
    }
    if (err != SBC_DECODER_OK) {
        return err;
    }
    const uint8_t stride = (dec->stereo_out || fi.channels == 2u) ? 2u : 1u;
    if (pcm_cap < (size_t)fi.samples * stride) {
        return SBC_DECODER_ERR_SPACE;
    }

    OI_CODEC_SBC_DECODER_CONTEXT *ctx = (OI_CODEC_SBC_DECODER_CONTEXT *)dec->ctx;
    if (dec->rate != fi.sample_rate || dec->subbands != fi.subbands || dec->channels != fi.channels) {
        /* Another format, unless the header is damaged: then the filters must not be lost for it. */
        const OI_BYTE *at   = in;
        OI_UINT32      left = fi.bytes;
        if (OI_CODEC_SBC_SkipFrame(ctx, &at, &left) != OI_OK) {
            return SBC_DECODER_ERR_CRC;
        }
        restart(dec);
        dec->rate     = fi.sample_rate;
        dec->subbands = fi.subbands;
        dec->channels = fi.channels;
    }
    ctx->common.pcmStride = stride;

    uint8_t frame[SBC_DECODER_MAX_FRAME_BYTES + READ_AHEAD];
    memcpy(frame, in, fi.bytes);
    memset(&frame[fi.bytes], 0, READ_AHEAD);

    const OI_BYTE  *at    = frame;
    OI_UINT32       left  = fi.bytes;
    OI_UINT32       bytes = (OI_UINT32)(fi.samples * stride * sizeof(int16_t));
    const OI_STATUS st    = OI_CODEC_SBC_DecodeFrame(ctx, &at, &left, pcm, &bytes);
    if (st == OI_CODEC_SBC_CHECKSUM_MISMATCH) {
        return SBC_DECODER_ERR_CRC;
    }
    return OI_SUCCESS(st) ? SBC_DECODER_OK : SBC_DECODER_ERR_HEADER;
}
