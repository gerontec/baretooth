/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/* The audio of a voice link: see voice_audio.h. */
#include "voice_audio.h"

#include <string.h>

#define PLC_MIN_MS      25u  /* tenths of a millisecond: the shortest pitch period looked for */
#define PLC_MAX_MS      150u /* the longest */
#define PLC_HOLD_MS     10u  /* full level this long */
#define PLC_FADE_MS     40u  /* then down to nothing over this */
#define PLC_XFADE_MS    2u   /* back to received audio */
#define MSBC_SETTLE     36u  /* samples at 16 kHz: the mSBC decoder's output after a silent frame, replaced */
#define MSBC_XFADE      16u

/* ==== Concealment ==== */

void voice_plc_init(voice_plc_t *p, uint16_t rate)
{
    memset(p, 0, sizeof(*p));
    p->rate  = rate;
    p->xfade = (uint16_t)(rate * PLC_XFADE_MS / 1000u);
}

static void plc_push(voice_plc_t *p, const int16_t *pcm, size_t n)
{
    if (n >= VOICE_PLC_HIST) {
        memcpy(p->hist, &pcm[n - VOICE_PLC_HIST], VOICE_PLC_HIST * sizeof(int16_t));
        return;
    }
    memmove(p->hist, &p->hist[n], (VOICE_PLC_HIST - n) * sizeof(int16_t));
    memcpy(&p->hist[VOICE_PLC_HIST - n], pcm, n * sizeof(int16_t));
}

/* The pitch period of the end of the history: the lag with the best normalised correlation of its last window. */
static uint16_t plc_period(const voice_plc_t *p)
{
    const uint32_t pmin = p->rate * PLC_MIN_MS / 10000u, pmax = p->rate * PLC_MAX_MS / 10000u;
    const uint32_t win  = pmin;
    const int16_t *end  = &p->hist[VOICE_PLC_HIST];
    uint32_t best = pmax;
    int64_t  best_num = 0, best_den = 1;
    const uint32_t step = p->rate > 8000u ? 2u : 1u; /* 16 kHz: every other lag first, then its neighbours */
    for (uint32_t lag = pmin; lag <= pmax; lag += step) {
        int64_t num = 0, den = 1;
        for (uint32_t i = 0; i < win; i++) {
            const int32_t a = end[(int32_t)i - (int32_t)win];
            const int32_t b = end[(int32_t)i - (int32_t)win - (int32_t)lag];
            num += (int64_t)a * b;
            den += (int64_t)b * b;
        }
        /* num / sqrt(den) compared without the root: num^2 / den, positive correlations only */
        if (num > 0 && (best_num <= 0 || (double)num * (double)num * (double)best_den >
                                         (double)best_num * (double)best_num * (double)den)) {
            best = lag;
            best_num = num;
            best_den = den;
        }
    }
    if (step == 2u && best > pmin && best < pmax) {
        const uint32_t c = best;
        for (uint32_t lag = c - 1u; lag <= c + 1u; lag += 2u) {
            int64_t num = 0, den = 1;
            for (uint32_t i = 0; i < win; i++) {
                const int32_t a = end[(int32_t)i - (int32_t)win];
                const int32_t b = end[(int32_t)i - (int32_t)win - (int32_t)lag];
                num += (int64_t)a * b;
                den += (int64_t)b * b;
            }
            if (num > 0 && (double)num * (double)num * (double)best_den >
                               (double)best_num * (double)best_num * (double)den) {
                best = lag;
                best_num = num;
                best_den = den;
            }
        }
    }
    return (uint16_t)best;
}

/* The continuation j samples after the end of the history (j < 0: in it), while concealing: the history ends in
 * the repetition, which is periodic. */
static int16_t plc_ahead(const voice_plc_t *p, int32_t j)
{
    if (j < 0) {
        return p->hist[(int32_t)VOICE_PLC_HIST + j];
    }
    return p->hist[VOICE_PLC_HIST - p->period + (uint32_t)j % p->period];
}

/* The repetition, sample after sample, at full level (no fade, no history update). */
static int16_t plc_next(voice_plc_t *p)
{
    const int16_t s = p->hist[VOICE_PLC_HIST - p->period + p->phase];
    p->phase = (uint16_t)((p->phase + 1u) % p->period);
    return s;
}

void voice_plc_fill(voice_plc_t *p, int16_t *pcm, size_t n)
{
    if (!p->active) {
        p->active   = true;
        p->period   = plc_period(p);
        p->phase    = 0u;
        p->lost_run = 0u;
    }
    const uint32_t hold = p->rate * PLC_HOLD_MS / 1000u, fade = p->rate * PLC_FADE_MS / 1000u;
    for (size_t i = 0; i < n; i++) {
        int32_t s = plc_next(p);
        const uint32_t k = p->lost_run + (uint32_t)i;
        if (k >= hold + fade) {
            s = 0;
        } else if (k > hold) {
            s = (int32_t)((int64_t)s * (int64_t)(hold + fade - k) / (int64_t)fade);
        }
        pcm[i] = (int16_t)s;
    }
    p->lost_run += (uint32_t)n;
    /* The history goes on with the repetition at full level, so that it stays continuous in time (the pitch search
     * of a later loss looks across this one) and the repetition goes on from its end: y(t) = y(t - period). */
    for (size_t done = 0; done < n;) {
        int16_t tmp[VOICE_PLC_HIST / 2u]; /* the longest period: 15 ms at 16 kHz */
        size_t k = n - done;
        if (k > p->period) {
            k = p->period;
        }
        for (size_t i = 0; i < k; i++) {
            tmp[i] = p->hist[VOICE_PLC_HIST - p->period + i];
        }
        plc_push(p, tmp, k);
        done += k;
    }
    p->phase = 0u;
}

void voice_plc_good(voice_plc_t *p, int16_t *pcm, size_t n)
{
    if (p->active) {
        /* the repetition goes on (at its level) for `replace` samples, then cross-fades to the received audio */
        const uint32_t hold = p->rate * PLC_HOLD_MS / 1000u, fade = p->rate * PLC_FADE_MS / 1000u;
        const uint32_t r = p->replace, x = p->xfade ? p->xfade : 1u;
        for (uint32_t i = 0; i < r + x && i < n; i++) {
            int32_t s = plc_next(p);
            const uint32_t k = p->lost_run + i;
            if (k >= hold + fade) {
                s = 0;
            } else if (k > hold) {
                s = (int32_t)((int64_t)s * (int64_t)(hold + fade - k) / (int64_t)fade);
            }
            if (i < r) {
                pcm[i] = (int16_t)s;
            } else {
                const int64_t j = (int64_t)(i - r);
                pcm[i] = (int16_t)(((int64_t)s * ((int64_t)x - j) + (int64_t)pcm[i] * j) / (int64_t)x);
            }
        }
        p->active = false;
    }
    plc_push(p, pcm, n);
}

/* ==== mSBC ==== */

#if SOFTBR_WITH_MSBC
static uint8_t sbc_crc8(uint8_t crc, const uint8_t *d, size_t bits)
{
    for (size_t i = 0; i < bits; i++) {
        const uint8_t in = (uint8_t)((d[i >> 3] >> (7u - (i & 7u))) & 1u);
        crc = (uint8_t)((uint8_t)(crc << 1) ^ ((in ^ (crc >> 7)) ? 0x1Du : 0u));
    }
    return crc;
}

/* One mSBC frame (HFP 1.8 5.7.4): the SBC encoder with 15 blocks, then the mSBC header (0xAD, two reserved bytes)
 * and its CRC over the header and the 8 scale factors. */
static void msbc_encode(sbc_enc_t *enc, const int16_t *pcm, uint8_t out[MSBC_FRAME_BYTES])
{
    uint8_t buf[64];
    const size_t n = sbc_encode_frame(enc, pcm, 1, buf, sizeof(buf));
    if (n != MSBC_FRAME_BYTES) {
        memset(out, 0, MSBC_FRAME_BYTES);
        return;
    }
    buf[0] = 0xADu;
    buf[1] = 0x00u;
    buf[2] = 0x00u;
    buf[3] = sbc_crc8(sbc_crc8(0x0Fu, &buf[1], 16u), &buf[4], 32u);
    memcpy(out, buf, MSBC_FRAME_BYTES);
}
#endif

/* ==== The codec ==== */

/* Constant without mSBC (softbr_features.h), so that its code is dropped */
static inline __attribute__((always_inline)) bool is_msbc(const voice_audio_t *a)
{
    return SOFTBR_WITH_MSBC != 0 && a->codec == VOICE_AUDIO_MSBC;
}

void voice_audio_init(voice_audio_t *a, voice_audio_codec_t codec)
{
    memset(a, 0, sizeof(*a));
    a->codec = SOFTBR_WITH_MSBC != 0 && codec == VOICE_AUDIO_MSBC ? VOICE_AUDIO_MSBC : VOICE_AUDIO_CVSD;
#if SOFTBR_WITH_MSBC
    if (is_msbc(a)) {
        const sbc_params_t p = { SBC_FREQ_16000, 16u, SBC_MODE_MONO, SBC_ALLOC_LOUDNESS, 8u, VOICE_MSBC_BITPOOL };
        static const int16_t silence[VOICE_MSBC_SAMPLES];
        for (int k = 0; k < 2; k++) { /* the first time for the frame of silence, then afresh for sending */
            sbc_enc_init(&a->u.msbc.enc, &p);
            a->u.msbc.enc.params.blocks = 15u; /* mSBC's block count, which sbc_enc_init does not take */
            if (k == 0) {
                msbc_encode(&a->u.msbc.enc, silence, a->u.msbc.zero);
            }
        }
        sbc_decoder_init(&a->u.msbc.dec, true, false);
        msbc_rx_init(&a->u.msbc.rx);
    } else
#endif
    {
        cvsd_enc_init(&a->u.cvsd.enc);
        cvsd_dec_init(&a->u.cvsd.dec);
    }
    voice_plc_init(&a->plc, voice_audio_rate(a));
    if (is_msbc(a)) {
        a->plc.replace = MSBC_SETTLE;
        a->plc.xfade   = MSBC_XFADE;
    }
}

uint16_t voice_audio_rate(const voice_audio_t *a)
{
    return is_msbc(a) ? 16000u : 8000u;
}

size_t voice_audio_tx_need(const voice_audio_t *a)
{
#if SOFTBR_WITH_MSBC
    if (is_msbc(a)) {
        return a->u.msbc.second ? 0u : VOICE_MSBC_SAMPLES;
    }
#else
    (void)a;
#endif
    return VOICE_CVSD_SAMPLES;
}

void voice_audio_tx(voice_audio_t *a, const int16_t *pcm, uint8_t out[VOICE_PKT_BYTES])
{
    if (!is_msbc(a)) {
        cvsd_encode(&a->u.cvsd.enc, pcm, VOICE_CVSD_SAMPLES, out);
        return;
    }
#if SOFTBR_WITH_MSBC
    if (!a->u.msbc.second) {
        uint8_t frame[MSBC_FRAME_BYTES];
        msbc_encode(&a->u.msbc.enc, pcm, frame);
        msbc_wrap(frame, a->u.msbc.seq, a->u.msbc.air);
        a->u.msbc.seq = (uint8_t)((a->u.msbc.seq + 1u) & 3u);
        memcpy(out, a->u.msbc.air, VOICE_PKT_BYTES);
        a->u.msbc.second = true;
    } else {
        memcpy(out, &a->u.msbc.air[VOICE_PKT_BYTES], VOICE_PKT_BYTES);
        a->u.msbc.second = false;
    }
#endif
}

#if SOFTBR_WITH_MSBC
/* A frame concealed: the decoder decodes a frame of silence (its filters in a known state), the output is the
 * repetition. */
static void msbc_conceal(voice_audio_t *a, int16_t *dst)
{
    sbc_decoder_decode(&a->u.msbc.dec, a->u.msbc.zero, MSBC_FRAME_BYTES, dst, VOICE_MSBC_SAMPLES, NULL);
    voice_plc_fill(&a->plc, dst, VOICE_MSBC_SAMPLES);
    if (a->silence) {
        memset(dst, 0, VOICE_MSBC_SAMPLES * sizeof(int16_t));
    }
    a->samples_concealed += VOICE_MSBC_SAMPLES;
}
#endif

size_t voice_audio_rx(voice_audio_t *a, const uint8_t *pkt, uint8_t status, int16_t *pcm)
{
    a->pkts_rx++;
    const bool good = status == 0u && pkt != NULL;
    if (!good) {
        a->pkts_lost++;
    }
    if (!is_msbc(a)) {
        if (good) {
            cvsd_decode(&a->u.cvsd.dec, pkt, VOICE_CVSD_SAMPLES, pcm);
            voice_plc_good(&a->plc, pcm, VOICE_CVSD_SAMPLES);
            a->frames_ok++;
        } else {
            uint8_t bits[VOICE_CVSD_SAMPLES];
            int16_t junk[VOICE_CVSD_SAMPLES];
#if VOICE_CVSD_LOSS_IDLE
            memset(bits, VOICE_IDLE_CVSD, sizeof(bits));
            voice_plc_fill(&a->plc, pcm, VOICE_CVSD_SAMPLES);
#else
            /* The concealment, encoded from the decoder's own loop state and decoded, so that the decoder's loop
             * and filter follow the signal through the loss as the sender's do. What is played is the sender's
             * input of 36 samples ago (CVSD_DELAY: interpolator and decimator); the lost packet's bits were made
             * from input that far ahead of it, so the encoder is fed the repetition that far ahead too. */
            voice_plc_fill(&a->plc, pcm, VOICE_CVSD_SAMPLES);
            cvsd_enc_t sc;
            int16_t    ahead[VOICE_CVSD_SAMPLES];
            const int32_t lead = (int32_t)CVSD_DELAY - (int32_t)VOICE_CVSD_SAMPLES; /* after the end of pcm */
            sc.loop = a->u.cvsd.dec.loop;
            for (int32_t i = 0; i < (int32_t)CVSD_INTERP_HIST; i++) {
                sc.interp_hist[i] = plc_ahead(&a->plc, lead - 1 - i); /* newest first */
            }
            for (int32_t i = 0; i < (int32_t)VOICE_CVSD_SAMPLES; i++) {
                ahead[i] = plc_ahead(&a->plc, lead + i);
            }
            cvsd_encode(&sc, ahead, VOICE_CVSD_SAMPLES, bits);
#endif
            cvsd_decode(&a->u.cvsd.dec, bits, VOICE_CVSD_SAMPLES, junk);
            if (a->silence) {
                memset(pcm, 0, VOICE_CVSD_SAMPLES * sizeof(int16_t));
            }
            a->frames_lost++;
            a->samples_concealed += VOICE_CVSD_SAMPLES;
        }
        return VOICE_CVSD_SAMPLES;
    }
#if SOFTBR_WITH_MSBC
    uint8_t frames[4][MSBC_FRAME_BYTES];
    uint8_t seq[4];
    bool    lost[4];
    /* NULL for a lost packet: a frame begun is dropped. The reassembler's placeholders for lost frames are not used:
     * the time does it. Every packet is 60 samples of time; a frame is concealed when the output is a frame and a
     * half behind (before a frame that came late, so in its place) or two frames behind (nothing comes). */
    const size_t nf = msbc_rx_push(&a->u.msbc.rx, good ? pkt : NULL, VOICE_PKT_BYTES, frames, seq, lost, 4u);
    const int64_t now = (int64_t)a->pkts_rx * (int64_t)(VOICE_MSBC_SAMPLES / 2u);
    const int64_t f1  = (int64_t)VOICE_MSBC_SAMPLES;
    size_t out = 0;
    for (size_t f = 0; f < nf; f++) {
        if (lost[f]) {
            continue;
        }
        while (now - (int64_t)(a->u.msbc.rx_out + out) >= f1 + f1 / 2 && out + 2u * VOICE_MSBC_SAMPLES <= VOICE_AUDIO_RX_MAX) {
            msbc_conceal(a, &pcm[out]);
            a->frames_lost++;
            out += VOICE_MSBC_SAMPLES;
        }
        if (out + VOICE_MSBC_SAMPLES > VOICE_AUDIO_RX_MAX) {
            break;
        }
        int16_t *dst = &pcm[out];
        sbc_frame_info_t fi;
        if (sbc_decoder_decode(&a->u.msbc.dec, frames[f], MSBC_FRAME_BYTES, dst, VOICE_MSBC_SAMPLES, &fi) ==
                SBC_DECODER_OK && fi.samples == VOICE_MSBC_SAMPLES) {
            voice_plc_good(&a->plc, dst, VOICE_MSBC_SAMPLES);
            a->frames_ok++;
        } else {
            msbc_conceal(a, dst);
            a->frames_bad++;
        }
        out += VOICE_MSBC_SAMPLES;
    }
    if (now - (int64_t)(a->u.msbc.rx_out + out) >= 2 * f1 && out + VOICE_MSBC_SAMPLES <= VOICE_AUDIO_RX_MAX) {
        msbc_conceal(a, &pcm[out]);
        a->frames_lost++;
        out += VOICE_MSBC_SAMPLES;
    }
    a->u.msbc.rx_out += out;
    return out;
#else
    return 0u;
#endif
}
