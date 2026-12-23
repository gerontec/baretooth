/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The audio of a voice link (HFP, HSP): 16-bit PCM to the 30-byte packets of a SCO or eSCO link and back, with CVSD
 * (8 kHz, one byte per sample) or mSBC (16 kHz, wide band speech: a 57-byte frame of 120 samples in two packets),
 * and a simple packet loss concealment. No heap, no globals.
 *
 * Sending: voice_audio_tx_need says how many samples the next packet takes (CVSD 30; mSBC 120 for the first packet
 * of a frame, 0 for the second), voice_audio_tx makes the packet. Receiving: voice_audio_rx takes a packet with the
 * engine's packet status (0 good, 1 an EV3 whose CRC failed, 2 nothing received) and writes what it decoded or
 * concealed: CVSD 30 samples a packet; mSBC 120 a frame, so 0, 120 or 240 a packet. mSBC keeps time by the
 * packets (60 samples each), not by the frames' sequence numbers: a frame is concealed when the output falls a frame
 * and a half behind before a frame that came (so in the lost frame's place), or two frames behind when none comes.
 * Losses before the stream starts, both halves of a frame lost, or a peer that numbers its frames wrongly cannot make
 * the output run ahead or fall behind by more than a frame.
 *
 * Concealment: a lost stretch is filled with the last pitch period of what was played before it (found by
 * correlation, 2.5 to 15 ms), repeated; after 10 ms it fades out over 40 ms; when packets come again the first 2 ms
 * cross-fade from the repetition to them. A packet with status 1 or 2 counts as lost (a CVSD packet with a few
 * flipped bits plays as it is: it has no CRC to tell). The CVSD decoder keeps its state over a loss (its step size
 * stays close to the sender's). The mSBC decoder decodes a frame of silence instead of a lost one, so that its
 * filters are in a known state, and the first 2.25 ms of the next good frame (the synthesis filter settling) are
 * taken from the repetition before the cross-fade: the structure of the example concealment in the HFP
 * specification.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sbc_dec.h"
#include "sbc_enc.h"
#include "softbr_features.h"
#include "voice_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VOICE_PKT_BYTES     30u
#define VOICE_CVSD_SAMPLES  30u  /* a packet at 8 kHz */
#define VOICE_MSBC_SAMPLES  120u /* a frame at 16 kHz */
#define VOICE_MSBC_BITPOOL  26u  /* HFP 1.8, 5.7.4 */
#define VOICE_AUDIO_RX_MAX  (4u * VOICE_MSBC_SAMPLES) /* one packet's worth at most: a gap of 3 frames, then one */
#define CVSD_DELAY          ((CVSD_FILTER_TAPS - 1u) / 8u) /* 36: the CVSD encoder and decoder's delay at 8 kHz */
#define VOICE_IDLE_CVSD     0x55u /* alternate bits: the CVSD decoder's step falls, its output stays */
#ifndef VOICE_CVSD_LOSS_IDLE
#define VOICE_CVSD_LOSS_IDLE 0     /* 1: the CVSD decoder is fed the idle pattern for a lost packet */
#endif

typedef enum {
    VOICE_AUDIO_CVSD = 1, /* the codec IDs of AT+BCS */
    VOICE_AUDIO_MSBC = 2,
} voice_audio_codec_t;

/* Concealment state; hist holds the last 30 ms that were played, at the codec's rate. */
#define VOICE_PLC_HIST 480u
typedef struct {
    int16_t  hist[VOICE_PLC_HIST];
    uint16_t rate;      /* 8000 or 16000 */
    uint16_t replace;   /* the first samples after a loss that are taken from the repetition (the decoder settling) */
    uint16_t xfade;     /* then cross-faded to what was received over this many */
    uint16_t period;    /* samples, while concealing */
    uint16_t phase;     /* position in the period */
    uint32_t lost_run;  /* samples concealed in this stretch */
    bool     active;
} voice_plc_t;

typedef struct {
    voice_audio_codec_t codec;
    union {
        struct {
            cvsd_enc_t enc;
            cvsd_dec_t dec;
        } cvsd;
#if SOFTBR_WITH_MSBC
        struct {
            sbc_enc_t     enc;
            sbc_decoder_t dec;
            msbc_rx_t     rx;
            uint8_t       air[MSBC_AIR_BYTES]; /* the frame being sent */
            uint8_t       seq;
            bool          second;              /* its second packet is next */
            uint64_t      rx_out;              /* samples given out since voice_audio_init */
            uint8_t       zero[MSBC_FRAME_BYTES]; /* a frame of silence: decoded for a lost one */
        } msbc;
#endif
    } u;
    voice_plc_t plc;
    bool        silence; /* lost audio is silent instead of concealed (to compare); the decoders are kept as they are */
    /* counters since voice_audio_init */
    uint32_t pkts_rx, pkts_lost, frames_ok, frames_lost, frames_bad, samples_concealed;
} voice_audio_t;

void voice_audio_init(voice_audio_t *a, voice_audio_codec_t codec);
uint16_t voice_audio_rate(const voice_audio_t *a); /* 8000 or 16000 */

size_t voice_audio_tx_need(const voice_audio_t *a);
/* pcm has voice_audio_tx_need samples (may be NULL when that is 0); out gets VOICE_PKT_BYTES. */
void voice_audio_tx(voice_audio_t *a, const int16_t *pcm, uint8_t out[VOICE_PKT_BYTES]);

/* pkt has VOICE_PKT_BYTES (may be NULL with status 2); pcm has room for VOICE_AUDIO_RX_MAX. Returns the samples
 * written. */
size_t voice_audio_rx(voice_audio_t *a, const uint8_t *pkt, uint8_t status, int16_t *pcm);

/* The concealment alone (exposed for the tests): n samples of good audio played, or n samples to fill. */
void voice_plc_init(voice_plc_t *p, uint16_t rate);
void voice_plc_good(voice_plc_t *p, int16_t *pcm, size_t n);
void voice_plc_fill(voice_plc_t *p, int16_t *pcm, size_t n);

#ifdef __cplusplus
}
#endif
