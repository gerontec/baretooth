/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The CVSD codec of voice_codec.c (32-bit arithmetic) against its first form, kept here as the reference (64-bit
 * sums, the decimator on y in Q16): the encoder's bits must be equal; the decoder keeps y / 8, whose rounding (4 at
 * most) through the taps (their magnitudes sum to 2.06 times the gain) moves the PCM by 9 at most, and it must stay
 * that close, with an RMS difference under 1.5; over tones, noise and full-scale squares. Also prints the time each takes on this machine (the host's, a guide
 * only). voice_codec.c is included for its tables.
 */
#include "voice_codec.c"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define TEST_PI 3.14159265358979323846

typedef struct {
    int32_t xhat_q16, delta_q16;
    uint16_t bit_hist;
    uint8_t bit_count, run_len, last_bit;
} ref_loop_t;

typedef struct {
    ref_loop_t loop;
    int16_t interp_hist[CVSD_INTERP_HIST];
} ref_enc_t;

typedef struct {
    ref_loop_t loop;
    int32_t decim_hist[CVSD_FILTER_TAPS];
    size_t decim_pos;
} ref_dec_t;

/* Multiply by an integer ratio with symmetric round-to-nearest, all integer. */
static int32_t ref_mul_ratio(int32_t value, int32_t num, int32_t den)
{
    int64_t prod = (int64_t)value * num;
    if (prod >= 0) {
        prod += den / 2;
    } else {
        prod -= den / 2;
    }
    return (int32_t)(prod / den);
}

/* Advance the CVSD loop with one bit and store y(k) in Q16. */
static void ref_loop_step(ref_loop_t *s, uint8_t bit, int32_t *y_q16)
{
    const int32_t b = bit ? 1 : -1;
    const uint16_t mask = (uint16_t)((1u << CVSD_J) - 1u);
    int32_t y;
    int64_t yhat;
    bool all_j_equal;
    bool run_detected;

    s->bit_hist = (uint16_t)(((s->bit_hist << 1) | bit) & mask);
    if (s->bit_count < CVSD_J) {
        s->bit_count++;
    }
    if (s->run_len > 0 && bit == s->last_bit) {
        if (s->run_len < CVSD_K) {
            s->run_len++;
        }
    } else {
        s->run_len = 1;
    }
    s->last_bit = bit;

    all_j_equal = (s->bit_count == CVSD_J) && (s->bit_hist == 0u || s->bit_hist == mask);
    run_detected = (s->run_len >= CVSD_K);

    if (all_j_equal && run_detected) {
        int64_t next = (int64_t)s->delta_q16 + CVSD_DELTA_MIN_Q;
        if (next > CVSD_DELTA_MAX_Q) {
            next = CVSD_DELTA_MAX_Q;
        }
        s->delta_q16 = (int32_t)next;
    } else {
        int32_t next = ref_mul_ratio(s->delta_q16, CVSD_BETA_NUM, CVSD_BETA_DEN);
        if (next < CVSD_DELTA_MIN_Q) {
            next = CVSD_DELTA_MIN_Q;
        }
        s->delta_q16 = next;
    }

    yhat = (int64_t)s->xhat_q16 + (int64_t)b * s->delta_q16;
    if (yhat >= 0) {
        y = (yhat > CVSD_Y_MAX_Q) ? CVSD_Y_MAX_Q : (int32_t)yhat;
    } else {
        y = (yhat < CVSD_Y_MIN_Q) ? CVSD_Y_MIN_Q : (int32_t)yhat;
    }
    s->xhat_q16 = ref_mul_ratio(y, CVSD_H_NUM, CVSD_H_DEN);
    *y_q16 = y;
}

static void ref_encode(ref_enc_t *e, const int16_t *pcm, size_t n, uint8_t *bits, bool lsb_first)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t byte = 0;

        for (size_t j = CVSD_INTERP_HIST - 1; j > 0; j--) {
            e->interp_hist[j] = e->interp_hist[j - 1];
        }
        e->interp_hist[0] = pcm[i];

        for (unsigned p = 0; p < 8u; p++) {
            int64_t acc = 0;
            size_t r = 0;
            int32_t x_q16;
            int32_t y_unused;
            uint8_t bit;

            for (size_t idx = p; idx < (size_t)CVSD_FILTER_TAPS; idx += 8u, r++) {
                acc += (int64_t)CVSD_INTERP_COEFF[idx] * e->interp_hist[r];
            }
            /* Q15 coefficient times int16 PCM, to Q16 (x2) and to unity gain (x4: the phase's taps sum to 1/4). */
            acc *= 8;
            if (acc > CVSD_Y_MAX_Q) {
                x_q16 = CVSD_Y_MAX_Q;
            } else if (acc < CVSD_Y_MIN_Q) {
                x_q16 = CVSD_Y_MIN_Q;
            } else {
                x_q16 = (int32_t)acc;
            }

            bit = (x_q16 >= e->loop.xhat_q16) ? 1u : 0u;
            ref_loop_step(&e->loop, bit, &y_unused);
            if (lsb_first) {
                byte |= (uint8_t)(bit << p);
            } else {
                byte |= (uint8_t)(bit << (7u - p));
            }
        }
        bits[i] = byte;
    }
}

static void ref_decode(ref_dec_t *d, const uint8_t *bits, size_t n, int16_t *pcm, bool lsb_first)
{
    for (size_t i = 0; i < n; i++) {
        const uint8_t byte = bits[i];
        int16_t out_sample = 0;

        for (unsigned p = 0; p < 8u; p++) {
            uint8_t bit;
            int32_t y_q16;

            if (lsb_first) {
                bit = (uint8_t)((byte >> p) & 1u);
            } else {
                bit = (uint8_t)((byte >> (7u - p)) & 1u);
            }

            ref_loop_step(&d->loop, bit, &y_q16);

            d->decim_pos++;
            if (d->decim_pos >= (size_t)CVSD_FILTER_TAPS) {
                d->decim_pos = 0;
            }
            d->decim_hist[d->decim_pos] = y_q16;

            if (p == 0u) {
                int64_t acc = 0;
                size_t t = 0;
                size_t hp = d->decim_pos;
                int64_t rounded;
                int64_t sample;

                for (;;) {
                    acc += (int64_t)CVSD_DECIM_COEFF[t] * d->decim_hist[hp];
                    t++;
                    if (hp == 0) {
                        break;
                    }
                    hp--;
                }
                hp = (size_t)CVSD_FILTER_TAPS - 1u;
                while (t < (size_t)CVSD_FILTER_TAPS) {
                    acc += (int64_t)CVSD_DECIM_COEFF[t] * d->decim_hist[hp];
                    t++;
                    hp--;
                }

                /* Q15 coefficient times Q16 sample gives Q31; the taps' DC gain of 4 is taken out (2^33). Round. */
                if (acc >= 0) {
                    rounded = acc + ((int64_t)1 << 32);
                } else {
                    rounded = acc - ((int64_t)1 << 32);
                }
                sample = rounded / ((int64_t)1 << 33);
                if (sample > 32767) {
                    sample = 32767;
                } else if (sample < -32768) {
                    sample = -32768;
                }
                out_sample = (int16_t)sample;
            }
        }
        pcm[i] = out_sample;
    }
}


#define NS 32010 /* 4 s at 8 kHz, in packets of 30 */

static int g_fail;

static void signal_make(int kind, int16_t *pcm)
{
    uint32_t r = 12345u;
    for (size_t i = 0; i < NS; i++) {
        const double t = (double)i / 8000.0;
        double v;
        switch (kind) {
        case 0: v = 16384.0 * sin(2.0 * TEST_PI * 300.0 * t); break;
        case 1: v = 16384.0 * sin(2.0 * TEST_PI * 1000.0 * t); break;
        case 2: v = 3276.0 * sin(2.0 * TEST_PI * 3000.0 * t); break;
        case 3: v = ((i / 8u) & 1u) ? 32767.0 : -32768.0; break;                 /* 500 Hz full-scale square */
        case 4: r = r * 1103515245u + 12345u; v = (double)(int16_t)(r >> 16); break; /* full-scale noise */
        default: v = 20000.0 * sin(2.0 * TEST_PI * (100.0 + 450.0 * t) * t); break; /* a sweep, 100 Hz to 3.7 kHz */
        }
        pcm[i] = (int16_t)(v > 32767.0 ? 32767.0 : v < -32768.0 ? -32768.0 : v);
    }
}

int main(void)
{
    static const char *const names[] = { "300 Hz -6 dBFS", "1 kHz -6 dBFS", "3 kHz -20 dBFS", "full-scale square",
                                         "full-scale noise", "sweep" };
    static int16_t pcm[NS], out_new[NS], out_ref[NS];
    static uint8_t bits_new[NS], bits_ref[NS];
    double t_new = 0.0, t_ref = 0.0;

    for (int k = 0; k < 6; k++) {
        cvsd_enc_t e;
        cvsd_dec_t d;
        ref_enc_t re;
        ref_dec_t rd;
        signal_make(k, pcm);
        cvsd_enc_init(&e);
        cvsd_dec_init(&d);
        memset(&re, 0, sizeof(re));
        memset(&rd, 0, sizeof(rd));
        re.loop.delta_q16 = CVSD_DELTA_MIN_Q;
        rd.loop.delta_q16 = CVSD_DELTA_MIN_Q;

        clock_t c0 = clock();
        for (size_t i = 0; i < NS; i += 30u) {
            cvsd_encode_order(&e, pcm + i, 30u, bits_new + i, true);
            cvsd_decode_order(&d, bits_new + i, 30u, out_new + i, true);
        }
        clock_t c1 = clock();
        for (size_t i = 0; i < NS; i += 30u) {
            ref_encode(&re, pcm + i, 30u, bits_ref + i, true);
            ref_decode(&rd, bits_ref + i, 30u, out_ref + i, true);
        }
        clock_t c2 = clock();
        t_new += (double)(c1 - c0);
        t_ref += (double)(c2 - c1);

        size_t bit_diff = 0;
        int max_diff = 0;
        double sq = 0.0;
        for (size_t i = 0; i < NS; i++) {
            bit_diff += bits_new[i] != bits_ref[i];
            const int dd = abs((int)out_new[i] - (int)out_ref[i]);
            max_diff = dd > max_diff ? dd : max_diff;
            sq += (double)dd * (double)dd;
        }
        const double rms = sqrt(sq / NS);
        const bool ok = bit_diff == 0u && max_diff <= 9 && rms < 1.5;
        g_fail += !ok;
        printf("%s cvsd_32bit %s: bytes differing %zu, PCM within %d of the reference (RMS %.2f)\n",
               ok ? "PASS" : "FAIL", names[k], bit_diff, max_diff, rms);
    }
    printf("     time on this machine: %.2f of the reference's\n", t_ref > 0.0 ? t_new / t_ref : 0.0);
    if (g_fail) {
        printf("%d TEST(S) FAILED\n", g_fail);
        return 1;
    }
    printf("ALL TESTS PASSED\n");
    return 0;
}
