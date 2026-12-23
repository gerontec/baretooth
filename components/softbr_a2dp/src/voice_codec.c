/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
#include "voice_codec.h"

#include <string.h>

/* On the chips the CVSD loops and their taps run from RAM: from flash their time moved with where the linker put
 * them (the cache), by half on the ESP32-C6 between two builds of the same code (docs/optimisations.md 56). */
#if defined(ESP_PLATFORM)
#include "esp_attr.h"
#define CVSD_HOT  IRAM_ATTR
#define CVSD_TAPS DRAM_ATTR
#else
#define CVSD_HOT
#define CVSD_TAPS
#endif

/*
 * 289-tap Kaiser-windowed sinc FIR low-pass filters, generated offline in
 * double precision at fs = 64000 Hz, cutoff = 3700 Hz, Kaiser beta = 4.0.
 * Coefficients are Q15 int16_t. The interpolator taps have DC gain 2 (1/4
 * per phase after zero-stuffing), so the encoder scales by 4 more; the
 * decimator taps have DC gain 4, so the decoder divides by 4. The CVSD loop
 * runs at unity gain, on the PCM's own scale, as a Bluetooth controller does:
 * a peer's decoder then plays it at the level it was sent. The
 * stopband starts at 4 kHz with more than 45 dB rejection, and the
 * passband to 3.4 kHz has less than 0.04 dB loss.
 */
static const int16_t CVSD_TAPS CVSD_INTERP_COEFF[CVSD_FILTER_TAPS] = {
        11,     14,     14,     12,      9,      4,     -2,     -9,    -15,    -20,
       -22,    -22,    -18,    -11,     -3,      7,     17,     26,     31,     33,
        30,     23,     12,     -1,    -16,    -29,    -40,    -46,    -46,    -40,
       -28,    -11,      9,     28,     45,     58,     63,     60,     48,     30,
         6,    -21,    -46,    -67,    -80,    -83,    -75,    -56,    -29,      5,
        39,     71,     95,    107,    106,     90,     61,     22,    -22,    -66,
      -103,   -129,   -139,   -130,   -104,    -62,     -9,     48,    102,    145,
       171,    175,    156,    115,     56,    -14,    -86,   -150,   -198,   -222,
      -217,   -183,   -122,    -41,     50,    139,    214,    265,    283,    264,
       208,    121,     12,   -104,   -214,   -301,   -353,   -360,   -319,   -232,
      -109,     37,    187,    321,    421,    470,    459,    385,    254,     79,
      -119,   -316,   -484,   -599,   -641,   -600,   -473,   -271,    -15,    267,
       538,    761,    902,    933,    838,    617,    285,   -129,   -579,  -1011,
     -1364,  -1581,  -1611,  -1415,   -975,   -293,    605,   1672,   2842,   4037,
      5170,   6157,   6923,   7408,   7574,   7408,   6923,   6157,   5170,   4037,
      2842,   1672,    605,   -293,   -975,  -1415,  -1611,  -1581,  -1364,  -1011,
      -579,   -129,    285,    617,    838,    933,    902,    761,    538,    267,
       -15,   -271,   -473,   -600,   -641,   -599,   -484,   -316,   -119,     79,
       254,    385,    459,    470,    421,    321,    187,     37,   -109,   -232,
      -319,   -360,   -353,   -301,   -214,   -104,     12,    121,    208,    264,
       283,    265,    214,    139,     50,    -41,   -122,   -183,   -217,   -222,
      -198,   -150,    -86,    -14,     56,    115,    156,    175,    171,    145,
       102,     48,     -9,    -62,   -104,   -130,   -139,   -129,   -103,    -66,
       -22,     22,     61,     90,    106,    107,     95,     71,     39,      5,
       -29,    -56,    -75,    -83,    -80,    -67,    -46,    -21,      6,     30,
        48,     60,     63,     58,     45,     28,      9,    -11,    -28,    -40,
       -46,    -46,    -40,    -29,    -16,     -1,     12,     23,     30,     33,
        31,     26,     17,      7,     -3,    -11,    -18,    -22,    -22,    -20,
       -15,     -9,     -2,      4,      9,     12,     14,     14,     11
};

static const int16_t CVSD_TAPS CVSD_DECIM_COEFF[CVSD_FILTER_TAPS] = {
        23,     27,     28,     25,     18,      8,     -5,    -18,    -31,    -40,
       -44,    -43,    -36,    -23,     -5,     15,     34,     51,     62,     66,
        61,     46,     25,     -2,    -31,    -58,    -79,    -91,    -91,    -79,
       -55,    -22,     17,     56,     91,    115,    126,    120,     97,     59,
        11,    -42,    -92,   -134,   -160,   -166,   -150,   -112,    -57,      9,
        79,    142,    189,    214,    212,    180,    122,     45,    -44,   -131,
      -206,   -258,   -278,   -261,   -208,   -124,    -18,     96,    204,    290,
       342,    351,    313,    231,    112,    -27,   -171,   -300,   -396,   -443,
      -434,   -365,   -244,    -82,     99,    278,    429,    531,    567,    528,
       417,    242,     25,   -208,   -427,   -602,   -705,   -719,   -638,   -465,
      -218,     73,    373,    642,    841,    940,    918,    770,    507,    158,
      -238,   -631,   -967,  -1197,  -1283,  -1200,   -947,   -543,    -30,    533,
      1075,   1522,   1803,   1865,   1677,   1235,    569,   -258,  -1158,  -2022,
     -2729,  -3163,  -3221,  -2830,  -1949,   -586,   1210,   3345,   5685,   8073,
     10339,  12314,  13845,  14816,  15148,  14816,  13845,  12314,  10339,   8073,
      5685,   3345,   1210,   -586,  -1949,  -2830,  -3221,  -3163,  -2729,  -2022,
     -1158,   -258,    569,   1235,   1677,   1865,   1803,   1522,   1075,    533,
       -30,   -543,   -947,  -1200,  -1283,  -1197,   -967,   -631,   -238,    158,
       507,    770,    918,    940,    841,    642,    373,     73,   -218,   -465,
      -638,   -719,   -705,   -602,   -427,   -208,     25,    242,    417,    528,
       567,    531,    429,    278,     99,    -82,   -244,   -365,   -434,   -443,
      -396,   -300,   -171,    -27,    112,    231,    313,    351,    342,    290,
       204,     96,    -18,   -124,   -208,   -261,   -278,   -258,   -206,   -131,
       -44,     45,    122,    180,    212,    214,    189,    142,     79,      9,
       -57,   -112,   -150,   -166,   -160,   -134,    -92,    -42,     11,     59,
        97,    120,    126,    115,     91,     56,     17,    -22,    -55,    -79,
       -91,    -91,    -79,    -58,    -31,     -2,     25,     46,     61,     66,
        62,     51,     34,     15,     -5,    -23,    -36,    -43,    -44,    -40,
       -31,    -18,     -5,      8,     18,     25,     28,     27,     23
};

/* The two leaks are x (den - 1) / den, rounded half away from zero, in 32 bits:
 * round(a (den - 1) / den) = a - floor((a + den / 2 - 1) / den) for a >= 0, exact. */
_Static_assert(CVSD_H_NUM == CVSD_H_DEN - 1 && CVSD_BETA_NUM == CVSD_BETA_DEN - 1, "the leaks are (den - 1) / den");

static inline uint32_t cvsd_leak(uint32_t a, uint32_t den)
{
    return a - (a + den / 2u - 1u) / den;
}

/* The loop's state in registers for a call (the history stores would otherwise make the compiler store it after
 * every bit). The step grows when the last J bits are equal and the last K bits are equal, which is: the last
 * max(J, K) are. */
#define CVSD_RUN  (CVSD_J > CVSD_K ? CVSD_J : CVSD_K)
#define CVSD_RUN_MASK ((1u << CVSD_RUN) - 1u)
_Static_assert(CVSD_RUN <= 16, "the bit history is 16 bits");

typedef struct {
    int32_t x, d;          /* xhat and delta, Q16 */
    uint32_t hist, count;
} cvsd_reg_t;

static inline __attribute__((always_inline)) cvsd_reg_t cvsd_reg_load(const cvsd_loop_t *s)
{
    return (cvsd_reg_t){ .x = s->xhat_q16, .d = s->delta_q16, .hist = s->bit_hist, .count = s->bit_count };
}

static inline __attribute__((always_inline)) void cvsd_reg_store(cvsd_loop_t *s, const cvsd_reg_t *r)
{
    s->xhat_q16 = r->x;
    s->delta_q16 = r->d;
    s->bit_hist = (uint16_t)r->hist;
    s->bit_count = (uint8_t)r->count;
}

/* Advance the CVSD loop with one bit; returns y(k) in Q16. Every value stays within 32 bits: |y| <= 32767 << 16
 * and delta <= 1280 << 16, so the saturation is tested before the sum. */
static inline __attribute__((always_inline)) int32_t cvsd_step(cvsd_reg_t *r, uint32_t bit)
{
    int32_t y;
    r->hist = ((r->hist << 1) | bit) & CVSD_RUN_MASK;
    r->count += r->count < CVSD_RUN;
    if (r->count == CVSD_RUN && (r->hist == 0u || r->hist == CVSD_RUN_MASK)) {
        r->d = r->d > CVSD_DELTA_MAX_Q - CVSD_DELTA_MIN_Q ? CVSD_DELTA_MAX_Q : r->d + CVSD_DELTA_MIN_Q;
    } else {
        const int32_t next = (int32_t)cvsd_leak((uint32_t)r->d, CVSD_BETA_DEN);
        r->d = next < CVSD_DELTA_MIN_Q ? CVSD_DELTA_MIN_Q : next;
    }
    if (bit) {
        y = r->x > CVSD_Y_MAX_Q - r->d ? CVSD_Y_MAX_Q : r->x + r->d;
    } else {
        y = r->x < CVSD_Y_MIN_Q + r->d ? CVSD_Y_MIN_Q : r->x - r->d;
    }
    r->x = y >= 0 ? (int32_t)cvsd_leak((uint32_t)y, CVSD_H_DEN) : -(int32_t)cvsd_leak((uint32_t)-y, CVSD_H_DEN);
    return y;
}

static void cvsd_loop_init(cvsd_loop_t *s)
{
    s->xhat_q16 = 0;
    s->delta_q16 = CVSD_DELTA_MIN_Q;
    s->bit_hist = 0;
    s->bit_count = 0;
}

void cvsd_enc_init(cvsd_enc_t *e)
{
    memset(e, 0, sizeof(*e));
    cvsd_loop_init(&e->loop);
}

void cvsd_dec_init(cvsd_dec_t *d)
{
    memset(d, 0, sizeof(*d));
    cvsd_loop_init(&d->loop);
}

/* The interpolator: for each 8 kHz sample the eight 64 kHz phases, in one pass over the history with eight sums in
 * registers (phase p takes taps p, p + 8, ...; phase 0 one more than the others). Q15 taps times int16 PCM: a phase's
 * taps sum to under 18 300 in magnitude, so its sum stays under 2^30 and 32 bits are exact. */
#define CVSD_PHASE_ROWS (CVSD_FILTER_TAPS / 8) /* 36 full rows of 8 taps, then tap 288 for phase 0 */
_Static_assert(CVSD_FILTER_TAPS == 8 * CVSD_PHASE_ROWS + 1 && CVSD_INTERP_HIST == CVSD_PHASE_ROWS + 1,
               "the interpolator's polyphase layout");
#define CVSD_X_MAX ((int32_t)(CVSD_Y_MAX_Q / 8)) /* acc * 8 is Q16: saturate acc first */
#define CVSD_X_MIN ((int32_t)(CVSD_Y_MIN_Q / 8))

void CVSD_HOT cvsd_encode_order(cvsd_enc_t *e, const int16_t *pcm, size_t n, uint8_t *bits, bool lsb_first)
{
    cvsd_reg_t r = cvsd_reg_load(&e->loop);
    int16_t *const h = e->interp_hist;
    for (size_t i = 0; i < n; i++) {
        memmove(&h[1], &h[0], (CVSD_INTERP_HIST - 1u) * sizeof(h[0]));
        h[0] = pcm[i];

        int32_t a0 = 0, a1 = 0, a2 = 0, a3 = 0, a4 = 0, a5 = 0, a6 = 0, a7 = 0;
        const int16_t *c = CVSD_INTERP_COEFF;
        for (size_t k = 0; k < CVSD_PHASE_ROWS; k++, c += 8) {
            const int32_t x = h[k];
            a0 += c[0] * x;
            a1 += c[1] * x;
            a2 += c[2] * x;
            a3 += c[3] * x;
            a4 += c[4] * x;
            a5 += c[5] * x;
            a6 += c[6] * x;
            a7 += c[7] * x;
        }
        a0 += c[0] * (int32_t)h[CVSD_PHASE_ROWS];
        const int32_t acc[8] = { a0, a1, a2, a3, a4, a5, a6, a7 };

        uint32_t byte = 0;
        for (unsigned p = 0; p < 8u; p++) {
            /* x 8: Q15 taps on int16 to Q16 (x 2), and the phase's gain of 1/4 to unity (x 4) */
            const int32_t a = acc[p] > CVSD_X_MAX ? CVSD_X_MAX : acc[p] < CVSD_X_MIN ? CVSD_X_MIN : acc[p];
            const uint32_t bit = a * 8 >= r.x ? 1u : 0u;
            (void)cvsd_step(&r, bit);
            byte |= bit << (lsb_first ? p : 7u - p);
        }
        bits[i] = (uint8_t)byte;
    }
    cvsd_reg_store(&e->loop, &r);
}

/* The decimator: the loop's output y(k) is kept as y / 8 rounded (13 bits; the error after the filter is near
 * -90 dBFS, far under CVSD's own noise), twice in a row so that the 289 newest are always contiguous. The taps are
 * symmetric, so samples t and 288 - t share a multiply. Q15 taps times y / 8: the taps sum to under 270 000 in
 * magnitude, times 4096, under 2^31. */
#define CVSD_DECIM_HALF (CVSD_FILTER_TAPS / 2) /* 144 pairs and the centre tap */

static inline __attribute__((always_inline)) int16_t cvsd_decim_out(const int16_t *w)
{
    int32_t acc = CVSD_DECIM_COEFF[CVSD_DECIM_HALF] * (int32_t)w[CVSD_DECIM_HALF];
#pragma GCC unroll 4
    for (size_t t = 0; t < CVSD_DECIM_HALF; t++) {
        acc += CVSD_DECIM_COEFF[t] * ((int32_t)w[t] + (int32_t)w[CVSD_FILTER_TAPS - 1u - t]);
    }
    /* Q15 taps with a DC gain of 4, on y / 8: times 8 / (2^15 * 4) = / 2^14, rounded half away from zero */
    const int32_t out = acc >= 0 ? (acc + 8192) >> 14 : -((-acc + 8192) >> 14);
    return (int16_t)(out > 32767 ? 32767 : out < -32768 ? -32768 : out);
}

void CVSD_HOT cvsd_decode_order(cvsd_dec_t *d, const uint8_t *bits, size_t n, int16_t *pcm, bool lsb_first)
{
    cvsd_reg_t r = cvsd_reg_load(&d->loop);
    size_t pos = d->decim_pos;
    int16_t *const hist = d->decim_hist;
    for (size_t i = 0; i < n; i++) {
        const uint32_t byte = bits[i];
        int16_t out_sample = 0;

        for (unsigned p = 0; p < 8u; p++) {
            const uint32_t bit = (byte >> (lsb_first ? p : 7u - p)) & 1u;
            const int32_t y = cvsd_step(&r, bit);
            const int16_t h = (int16_t)(((y >> 18) + 1) >> 1);

            pos = pos + 1u >= CVSD_FILTER_TAPS ? 0u : pos + 1u;
            hist[pos] = h;
            hist[pos + CVSD_FILTER_TAPS] = h;
            if (p == 0u) {
                /* the 289 newest: from the one after the newest's first copy to its second copy */
                out_sample = cvsd_decim_out(&hist[pos + 1u]);
            }
        }
        pcm[i] = out_sample;
    }
    d->decim_pos = pos;
    cvsd_reg_store(&d->loop, &r);
}

void cvsd_encode(cvsd_enc_t *e, const int16_t *pcm, size_t n, uint8_t *bits)
{
    cvsd_encode_order(e, pcm, n, bits, CVSD_BIT_ORDER_LSB_FIRST != 0);
}

void cvsd_decode(cvsd_dec_t *d, const uint8_t *bits, size_t n, int16_t *pcm)
{
    cvsd_decode_order(d, bits, n, pcm, CVSD_BIT_ORDER_LSB_FIRST != 0);
}

static const uint8_t MSBC_H2_SEQ[4] = {0x08u, 0x38u, 0xC8u, 0xF8u};

static bool msbc_h2_to_seq(uint8_t h2, uint8_t *seq)
{
    switch (h2) {
    case 0x08u:
        *seq = 0u;
        return true;
    case 0x38u:
        *seq = 1u;
        return true;
    case 0xC8u:
        *seq = 2u;
        return true;
    case 0xF8u:
        *seq = 3u;
        return true;
    default:
        return false;
    }
}

void msbc_wrap(const uint8_t frame[MSBC_FRAME_BYTES], unsigned seq, uint8_t out[MSBC_AIR_BYTES])
{
    out[0] = 0x01u;
    out[1] = MSBC_H2_SEQ[seq & 3u];
    memcpy(out + 2, frame, MSBC_FRAME_BYTES);
    out[MSBC_AIR_BYTES - 1] = 0x00u;
}

void msbc_rx_init(msbc_rx_t *r)
{
    memset(r, 0, sizeof(*r));
    r->have_last = true;
    r->last_seq = 3u;
}

static void msbc_store_lost(uint8_t frames[][MSBC_FRAME_BYTES], uint8_t *seq, bool *lost, size_t *count,
                            uint8_t lost_seq)
{
    memset(frames[*count], 0, MSBC_FRAME_BYTES);
    seq[*count] = lost_seq;
    lost[*count] = true;
    (*count)++;
}

/*
 * Pull complete frames out of r->buf. Garbage before a sync pattern is
 * dropped, and only the last one or two bytes are kept when no complete
 * sync is present yet, so arbitrary chunk boundaries work.
 */
static size_t msbc_rx_parse(msbc_rx_t *r, uint8_t frames[][MSBC_FRAME_BYTES], uint8_t *seq, bool *lost,
                            size_t count, size_t max)
{
    while (r->len > 0) {
        size_t i = 0;
        bool found = false;
        uint8_t s = 0;

        while (i + 2u < r->len) {
            if (r->buf[i] == 0x01u && msbc_h2_to_seq(r->buf[i + 1u], &s) && r->buf[i + 2u] == 0xADu) {
                found = true;
                break;
            }
            i++;
        }

        if (!found) {
            size_t keep = 0;
            uint8_t dummy = 0;
            if (r->len >= 2u && r->buf[r->len - 2u] == 0x01u &&
                msbc_h2_to_seq(r->buf[r->len - 1u], &dummy)) {
                keep = 2;
            } else if (r->buf[r->len - 1u] == 0x01u) {
                keep = 1;
            }
            if (keep == 0) {
                r->len = 0;
            } else if (keep < r->len) {
                size_t drop = r->len - keep;
                memmove(r->buf, r->buf + drop, keep);
                r->len = keep;
            }
            break;
        }

        if (i > 0) {
            memmove(r->buf, r->buf + i, r->len - i);
            r->len -= i;
        }
        if (r->len < (size_t)MSBC_AIR_BYTES) {
            break;
        }
        if (r->buf[MSBC_AIR_BYTES - 1] != 0x00u) {
            /* False candidate or damaged pad byte: slide one byte and rescan. */
            memmove(r->buf, r->buf + 1u, r->len - 1u);
            r->len--;
            continue;
        }

        (void)msbc_h2_to_seq(r->buf[1], &s);
        if (r->have_last) {
            uint8_t expected = (uint8_t)((r->last_seq + 1u) & 3u);
            uint8_t gap = (uint8_t)((s - expected) & 3u);
            bool blocked = false;
            while (gap > 0u) {
                if (count >= max) {
                    blocked = true;
                    break;
                }
                msbc_store_lost(frames, seq, lost, &count, expected);
                r->last_seq = expected;
                expected = (uint8_t)((expected + 1u) & 3u);
                gap--;
            }
            if (blocked) {
                break;
            }
        }
        if (count >= max) {
            break;
        }

        memcpy(frames[count], r->buf + 2, MSBC_FRAME_BYTES);
        seq[count] = s;
        lost[count] = false;
        count++;
        r->last_seq = s;
        r->have_last = true;

        memmove(r->buf, r->buf + MSBC_AIR_BYTES, r->len - (size_t)MSBC_AIR_BYTES);
        r->len -= (size_t)MSBC_AIR_BYTES;
    }
    return count;
}

size_t msbc_rx_push(msbc_rx_t *r, const uint8_t *data, size_t len, uint8_t frames[][MSBC_FRAME_BYTES],
                    uint8_t *seq, bool *lost, size_t max)
{
    size_t count = msbc_rx_parse(r, frames, seq, lost, 0, max);
    size_t off = 0;

    if (data == NULL) {
        uint8_t partial_seq = 0;
        size_t lost_count = 0;
        uint8_t lost_seq = 0;
        bool have_partial;

        if (len == 0) {
            return count;
        }
        if (count >= max) {
            return count;
        }

        have_partial = (r->len >= 3u && r->buf[0] == 0x01u &&
                        msbc_h2_to_seq(r->buf[1], &partial_seq) && r->buf[2] == 0xADu);
        if (have_partial) {
            size_t need = (size_t)MSBC_AIR_BYTES - r->len;
            lost_count = 1;
            if (len > need) {
                lost_count += (len - need + (size_t)MSBC_AIR_BYTES - 1u) / (size_t)MSBC_AIR_BYTES;
            }
            lost_seq = partial_seq;
        } else {
            r->len = 0;
            if (!r->have_last) {
                return count;
            }
            lost_count = (len + (size_t)MSBC_AIR_BYTES - 1u) / (size_t)MSBC_AIR_BYTES;
            lost_seq = (uint8_t)((r->last_seq + 1u) & 3u);
        }
        r->len = 0;
        for (size_t k = 0; k < lost_count && count < max; k++) {
            msbc_store_lost(frames, seq, lost, &count, lost_seq);
            r->last_seq = lost_seq;
            r->have_last = true;
            lost_seq = (uint8_t)((lost_seq + 1u) & 3u);
        }
        return count;
    }

    while (off < len) {
        size_t space = sizeof(r->buf) - r->len;
        size_t take;

        if (space == 0) {
            break;
        }
        take = len - off;
        if (take > space) {
            take = space;
        }
        memcpy(r->buf + r->len, data + off, take);
        r->len += take;
        off += take;
        count = msbc_rx_parse(r, frames, seq, lost, count, max);
    }
    return count;
}
