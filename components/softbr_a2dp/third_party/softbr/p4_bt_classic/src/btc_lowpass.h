/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Low-pass for taking 44.1 or 48 kHz sound down to 32 kHz: what lies above the new rate's 16 kHz would otherwise fold
 * back into the audible band. 31 taps, a Kaiser-windowed sinc (beta 4.55) cut at 15 kHz for 44.1 kHz input, in Q15
 * with a DC gain of exactly 1: flat to 13 kHz (-0.1 dB), -6 dB at 15 kHz, -40 dB at 17 kHz, -60 dB and lower from
 * 18 kHz. At 48 kHz input every frequency is 9 % higher. About 32 multiplications per stereo frame.
 *
 * Plain data and functions: one history per stereo stream, fed every input frame in order.
 */
#pragma once

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BTC_LOWPASS_TAPS 31u

/* Taps 0..15; the filter is symmetric (tap 30 - k equals tap k). */
static const int16_t kBtcLowpassQ15[16] = { 23,  -73,   57,   92,  -273, 223,  198,   -697,
                                            640, 316,   -1581, 1733, 410,  -4557, 8725, 22296 };

/* hist: the last BTC_LOWPASS_TAPS stereo frames; pos: where the next one goes. */
static inline void btc_lowpass_reset(int16_t hist[BTC_LOWPASS_TAPS][2], uint8_t *pos)
{
    memset(hist, 0, sizeof(int16_t) * 2u * BTC_LOWPASS_TAPS);
    *pos = 0u;
}

static inline int16_t btc_lowpass_sat(int32_t acc)
{
    acc = (acc + 16384) >> 15;
    return (int16_t)(acc > 32767 ? 32767 : (acc < -32768 ? -32768 : acc));
}

/* Takes the next input frame in *l, *r and leaves the filtered frame there (delayed by 15 frames, the same for every
 * frequency). The sums stay within int32: the taps' magnitudes add up to 61,492, so at most 2.02e9. */
static inline void btc_lowpass_step(int16_t hist[BTC_LOWPASS_TAPS][2], uint8_t *pos, int16_t *l, int16_t *r)
{
    const uint8_t p = *pos;
    hist[p][0]      = *l;
    hist[p][1]      = *r;
    uint8_t newer   = p;                                               /* x[n - k] */
    uint8_t older   = (uint8_t)(p + 1u == BTC_LOWPASS_TAPS ? 0u : p + 1u); /* x[n - 30 + k] */
    int32_t al = 0, ar = 0;
    for (uint8_t k = 0u; k < 15u; k++) {
        al += (int32_t)kBtcLowpassQ15[k] * ((int32_t)hist[newer][0] + hist[older][0]);
        ar += (int32_t)kBtcLowpassQ15[k] * ((int32_t)hist[newer][1] + hist[older][1]);
        newer = (uint8_t)(newer == 0u ? BTC_LOWPASS_TAPS - 1u : newer - 1u);
        older = (uint8_t)(older + 1u == BTC_LOWPASS_TAPS ? 0u : older + 1u);
    }
    al += (int32_t)kBtcLowpassQ15[15] * hist[newer][0]; /* the middle tap: newer == older here */
    ar += (int32_t)kBtcLowpassQ15[15] * hist[newer][1];
    *l   = btc_lowpass_sat(al);
    *r   = btc_lowpass_sat(ar);
    *pos = (uint8_t)(p + 1u == BTC_LOWPASS_TAPS ? 0u : p + 1u);
}

#ifdef __cplusplus
}
#endif
