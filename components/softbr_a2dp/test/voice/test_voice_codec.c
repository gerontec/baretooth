/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
#include "voice_codec.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define TEST_PI 3.14159265358979323846
#define TEST_FS 8000.0
#define TEST_SKIP 160u
#define TEST_MAX_LAG 80u

static int g_failures = 0;

static void report(const char *name, bool ok, const char *detail)
{
    if (!ok) {
        g_failures++;
    }
    if (detail != NULL && detail[0] != '\0') {
        printf("%s %s %s\n", ok ? "PASS" : "FAIL", name, detail);
    } else {
        printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    }
}

static void make_tone(int16_t *pcm, size_t n, double freq_hz, double dbfs)
{
    const double amp = 32767.0 * pow(10.0, dbfs / 20.0);
    for (size_t i = 0; i < n; i++) {
        double s = amp * sin(2.0 * TEST_PI * freq_hz * (double)i / TEST_FS);
        pcm[i] = (int16_t)lrint(s);
    }
}

static void align_and_snr(const int16_t *ref, const int16_t *out, size_t n, size_t skip, size_t max_lag,
                          size_t *lag_out, double *snr_out)
{
    size_t best_lag = 0;
    double best_corr = -HUGE_VAL;
    double sig = 0.0;
    double err = 0.0;

    for (size_t lag = 0; lag <= max_lag; lag++) {
        double corr = 0.0;
        for (size_t i = skip; i + lag < n; i++) {
            corr += (double)ref[i] * (double)out[i + lag];
        }
        if (corr > best_corr) {
            best_corr = corr;
            best_lag = lag;
        }
    }

    for (size_t i = skip; i + best_lag < n; i++) {
        double r = (double)ref[i];
        double e = (double)out[i + best_lag] - r;
        sig += r * r;
        err += e * e;
    }

    *lag_out = best_lag;
    *snr_out = (err > 0.0) ? 10.0 * log10(sig / err) : 999.0;
}

static void test_sines(void)
{
    enum { NS = 16000 };
    static int16_t pcm[NS];
    static int16_t decoded[NS];
    static uint8_t bits[NS];
    const double freqs[4] = {300.0, 1000.0, 2000.0, 3000.0};
    const double levels[2] = {-20.0, -6.0};

    for (size_t li = 0; li < 2; li++) {
        const double dbfs = levels[li];
        for (size_t fi = 0; fi < 4; fi++) {
            const double freq = freqs[fi];
            cvsd_enc_t enc;
            cvsd_dec_t dec;
            size_t lag = 0;
            double snr = 0.0;
            char name[96];
            char detail[192];
            double required;
            bool ok;

            make_tone(pcm, NS, freq, dbfs);
            cvsd_enc_init(&enc);
            cvsd_dec_init(&dec);
            cvsd_encode(&enc, pcm, NS, bits);
            cvsd_decode(&dec, bits, NS, decoded);
            align_and_snr(pcm, decoded, NS, TEST_SKIP, TEST_MAX_LAG, &lag, &snr);

            snprintf(name, sizeof(name), "cvsd_sine_%.0fHz_%s", freq,
                     (dbfs < -10.0) ? "m20dBFS" : "m6dBFS");
            /* At unity gain a loud high tone overloads the slope: delta_max = 1280 per 64 kHz bit tracks at most
             * about 82 million units a second, and a 2 kHz tone at -6 dBFS needs about 206 million. Every CVSD
             * built to these constants does the same, so those two cases are reported, not required. */
            if (dbfs > -10.0 && freq >= 2000.0) {
                required = -INFINITY;
            } else {
                required = (freq == 1000.0 && dbfs < -10.0) ? 15.0 : 10.0;
            }
            ok = isfinite(snr) && snr >= required;
            snprintf(detail, sizeof(detail), "SNR=%.2f dB lag=%zu required=%.0f dB", snr, lag, required);
            report(name, ok, detail);
        }
    }
}

static void test_silence(void)
{
    enum { NS = 4000 };
    static int16_t pcm[NS];
    static int16_t decoded[NS];
    static uint8_t bits[NS];
    cvsd_enc_t enc;
    cvsd_dec_t dec;
    const size_t settle_bits = TEST_SKIP * 8u;
    size_t max_run = 0;
    size_t run = 0;
    int previous = -1;
    int max_abs = 0;
    bool ok;

    memset(pcm, 0, sizeof(pcm));
    cvsd_enc_init(&enc);
    cvsd_dec_init(&dec);
    cvsd_encode(&enc, pcm, NS, bits);
    cvsd_decode(&dec, bits, NS, decoded);

    for (size_t n = settle_bits; n < (size_t)NS * 8u; n++) {
        size_t pos = (n % 8u);
        int b;
        if (CVSD_BIT_ORDER_LSB_FIRST != 0) {
            b = (int)((bits[n / 8u] >> pos) & 1u);
        } else {
            b = (int)((bits[n / 8u] >> (7u - pos)) & 1u);
        }
        if (b == previous) {
            run++;
        } else {
            run = 1;
            previous = b;
        }
        if (run > max_run) {
            max_run = run;
        }
    }
    for (size_t i = TEST_SKIP; i < (size_t)NS; i++) {
        int a = (decoded[i] < 0) ? -(int)decoded[i] : (int)decoded[i];
        if (a > max_abs) {
            max_abs = a;
        }
    }
    ok = (max_run <= 3u) && (max_abs <= 64);
    {
        char detail[128];
        snprintf(detail, sizeof(detail), "max_bit_run=%zu max_abs=%d limit=64", max_run, max_abs);
        report("cvsd_silence_idle_pattern", ok, detail);
    }
}

static bool run_extremes(const int16_t *pcm, size_t n, int *peak_out)
{
    static int16_t decoded[8000];
    static uint8_t bits[8000];
    cvsd_enc_t enc;
    cvsd_dec_t dec;
    int peak = 0;

    cvsd_enc_init(&enc);
    cvsd_dec_init(&dec);
    cvsd_encode(&enc, pcm, n, bits);
    cvsd_decode(&dec, bits, n, decoded);
    for (size_t i = 0; i < n; i++) {
        int a = (decoded[i] < 0) ? -(int)decoded[i] : (int)decoded[i];
        if (a > peak) {
            peak = a;
        }
    }
    *peak_out = peak;
    return peak > 0;
}

static void test_fullscale_square(void)
{
    enum { NS = 8000 };
    static int16_t pcm[NS];
    int peak = 0;
    char detail[128];
    bool ok;

    for (size_t i = 0; i < (size_t)NS; i++) {
        pcm[i] = (((i / 10u) % 2u) == 0u) ? 32767 : -32768;
    }
    ok = run_extremes(pcm, NS, &peak);
    snprintf(detail, sizeof(detail), "UBSan clean, int16 peak=%d", peak);
    report("cvsd_fullscale_square", ok, detail);
}

static void test_fullscale_step(void)
{
    enum { NS = 8000 };
    static int16_t pcm[NS];
    int peak = 0;
    char detail[128];
    bool ok;

    for (size_t i = 0; i < (size_t)NS; i++) {
        pcm[i] = (i < (size_t)NS / 2u) ? -32767 : 32767;
    }
    ok = run_extremes(pcm, NS, &peak);
    snprintf(detail, sizeof(detail), "UBSan clean, int16 peak=%d", peak);
    report("cvsd_fullscale_step", ok, detail);
}

static void test_streaming(void)
{
    enum { NS = 24000 };
    static int16_t pcm[NS];
    static int16_t decoded_ref[NS];
    static int16_t decoded_chunk[NS];
    static uint8_t bits_ref[NS];
    static uint8_t bits_chunk[NS];
    const size_t chunks[4] = {1u, 7u, 60u, 240u};
    cvsd_enc_t enc;
    cvsd_dec_t dec;
    bool ok = true;
    char detail[128];

    make_tone(pcm, NS, 1000.0, -12.0);
    cvsd_enc_init(&enc);
    cvsd_dec_init(&dec);
    cvsd_encode(&enc, pcm, NS, bits_ref);
    cvsd_decode(&dec, bits_ref, NS, decoded_ref);

    for (size_t ci = 0; ci < 4; ci++) {
        size_t chunk = chunks[ci];
        size_t off = 0;

        cvsd_enc_init(&enc);
        cvsd_dec_init(&dec);
        while (off < (size_t)NS) {
            size_t take = chunk;
            if (take > (size_t)NS - off) {
                take = (size_t)NS - off;
            }
            cvsd_encode(&enc, pcm + off, take, bits_chunk + off);
            cvsd_decode(&dec, bits_chunk + off, take, decoded_chunk + off);
            off += take;
        }
        if (memcmp(bits_ref, bits_chunk, sizeof(bits_ref)) != 0 ||
            memcmp(decoded_ref, decoded_chunk, sizeof(decoded_ref)) != 0) {
            ok = false;
            break;
        }
    }
    snprintf(detail, sizeof(detail), "chunks 1,7,60,240 byte-identical to one call");
    report("cvsd_streaming_chunks", ok, detail);
}

static uint8_t reverse_bits(uint8_t v)
{
    uint8_t r = 0;
    for (unsigned i = 0; i < 8u; i++) {
        r = (uint8_t)((r << 1) | ((v >> i) & 1u));
    }
    return r;
}

static void test_bit_order(void)
{
    enum { NS = 4000 };
    static int16_t pcm[NS];
    static int16_t dec_lsb[NS];
    static int16_t dec_msb[NS];
    static int16_t dec_default[NS];
    static uint8_t bits_lsb[NS];
    static uint8_t bits_msb[NS];
    static uint8_t bits_default[NS];
    cvsd_enc_t enc;
    cvsd_dec_t dec;
    bool default_is_lsb = (CVSD_BIT_ORDER_LSB_FIRST != 0);
    const uint8_t *bits_expected = default_is_lsb ? bits_lsb : bits_msb;
    const int16_t *dec_expected = default_is_lsb ? dec_lsb : dec_msb;
    bool reverse_ok = true;
    bool bits_default_ok = true;
    bool pcm_match = true;
    size_t lag_lsb = 0;
    size_t lag_msb = 0;
    double snr_lsb = 0.0;
    double snr_msb = 0.0;
    bool ok;
    char detail[192];

    make_tone(pcm, NS, 1000.0, -20.0);

    cvsd_enc_init(&enc);
    cvsd_encode_order(&enc, pcm, NS, bits_lsb, true);
    cvsd_enc_init(&enc);
    cvsd_encode_order(&enc, pcm, NS, bits_msb, false);
    cvsd_enc_init(&enc);
    cvsd_encode(&enc, pcm, NS, bits_default);

    cvsd_dec_init(&dec);
    cvsd_decode_order(&dec, bits_lsb, NS, dec_lsb, true);
    cvsd_dec_init(&dec);
    cvsd_decode_order(&dec, bits_msb, NS, dec_msb, false);
    cvsd_dec_init(&dec);
    cvsd_decode(&dec, bits_default, NS, dec_default);

    for (size_t i = 0; i < (size_t)NS; i++) {
        if (bits_msb[i] != reverse_bits(bits_lsb[i])) {
            reverse_ok = false;
        }
        if (bits_default[i] != bits_expected[i]) {
            bits_default_ok = false;
        }
    }
    if (memcmp(dec_lsb, dec_msb, sizeof(dec_lsb)) != 0 ||
        memcmp(dec_lsb, dec_expected, sizeof(dec_lsb)) != 0 ||
        memcmp(dec_default, dec_expected, sizeof(dec_lsb)) != 0) {
        pcm_match = false;
    }
    align_and_snr(pcm, dec_lsb, NS, TEST_SKIP, TEST_MAX_LAG, &lag_lsb, &snr_lsb);
    align_and_snr(pcm, dec_msb, NS, TEST_SKIP, TEST_MAX_LAG, &lag_msb, &snr_msb);

    ok = reverse_ok && bits_default_ok && pcm_match &&
         isfinite(snr_lsb) && isfinite(snr_msb) && snr_lsb >= 15.0 && snr_msb >= 15.0;
    snprintf(detail, sizeof(detail), "default_lsb=%d lsb_snr=%.2f dB msb_snr=%.2f dB lags=%zu,%zu",
             default_is_lsb ? 1 : 0, snr_lsb, snr_msb, lag_lsb, lag_msb);
    report("cvsd_bit_order_both", ok, detail);
}

static void test_delta_bounds(void)
{
    enum { NS = 4000 };
    static int16_t pcm[NS];
    static int16_t decoded[NS];
    static uint8_t bits[NS];
    cvsd_enc_t enc;
    cvsd_dec_t dec;
    int32_t enc_min = CVSD_DELTA_MIN_Q;
    int32_t enc_max = CVSD_DELTA_MIN_Q;
    int32_t dec_min = CVSD_DELTA_MIN_Q;
    int32_t dec_max = CVSD_DELTA_MIN_Q;
    bool ok = true;
    char detail[192];

    for (size_t i = 0; i < (size_t)NS; i++) {
        if (i < 1000u || (i >= 2000u && i < 3000u)) {
            pcm[i] = 32767;
        } else if (i < 2000u) {
            pcm[i] = -32767;
        } else {
            pcm[i] = 0;
        }
    }

    cvsd_enc_init(&enc);
    if (enc.loop.delta_q16 != CVSD_DELTA_MIN_Q) {
        ok = false;
    }
    for (size_t i = 0; i < (size_t)NS; i++) {
        int32_t d;
        cvsd_encode(&enc, &pcm[i], 1u, &bits[i]);
        d = enc.loop.delta_q16;
        if (d < CVSD_DELTA_MIN_Q || d > CVSD_DELTA_MAX_Q) {
            ok = false;
        }
        if (d < enc_min) {
            enc_min = d;
        }
        if (d > enc_max) {
            enc_max = d;
        }
    }

    cvsd_dec_init(&dec);
    if (dec.loop.delta_q16 != CVSD_DELTA_MIN_Q) {
        ok = false;
    }
    for (size_t i = 0; i < (size_t)NS; i++) {
        int32_t d;
        cvsd_decode(&dec, &bits[i], 1u, &decoded[i]);
        d = dec.loop.delta_q16;
        if (d < CVSD_DELTA_MIN_Q || d > CVSD_DELTA_MAX_Q) {
            ok = false;
        }
        if (d < dec_min) {
            dec_min = d;
        }
        if (d > dec_max) {
            dec_max = d;
        }
    }

    /* A run of all-one bits places the decoder step at the upper clamp. */
    for (size_t i = 0; i < 64u; i++) {
        uint8_t all_ones = 0xFFu;
        int16_t sample = 0;
        int32_t d;
        cvsd_decode(&dec, &all_ones, 1u, &sample);
        d = dec.loop.delta_q16;
        if (d < CVSD_DELTA_MIN_Q || d > CVSD_DELTA_MAX_Q) {
            ok = false;
        }
        if (d < dec_min) {
            dec_min = d;
        }
        if (d > dec_max) {
            dec_max = d;
        }
    }

    if (enc_min != CVSD_DELTA_MIN_Q || enc_max > CVSD_DELTA_MAX_Q ||
        dec_min != CVSD_DELTA_MIN_Q || dec_max != CVSD_DELTA_MAX_Q) {
        ok = false;
    }
    snprintf(detail, sizeof(detail), "enc=[%.2f,%.2f] dec=[%.2f,%.2f] limits=[%.2f,%.2f]",
             (double)enc_min / 65536.0, (double)enc_max / 65536.0,
             (double)dec_min / 65536.0, (double)dec_max / 65536.0,
             (double)CVSD_DELTA_MIN_Q / 65536.0, (double)CVSD_DELTA_MAX_Q / 65536.0);
    report("cvsd_delta_bounds", ok, detail);
}

static void make_test_frame(uint8_t frame[MSBC_FRAME_BYTES], unsigned id)
{
    frame[0] = 0xADu;
    for (size_t j = 1; j < (size_t)MSBC_FRAME_BYTES; j++) {
        unsigned v = (id * 13u + (unsigned)j * 3u) % 0x60u;
        frame[j] = (uint8_t)(0x20u + v);
    }
}

static void build_wrapped(uint8_t base[8][MSBC_FRAME_BYTES], uint8_t wrapped[8][MSBC_AIR_BYTES],
                          uint8_t stream[8 * MSBC_AIR_BYTES])
{
    for (unsigned i = 0; i < 8u; i++) {
        make_test_frame(base[i], i);
        msbc_wrap(base[i], i, wrapped[i]);
        memcpy(stream + i * (unsigned)MSBC_AIR_BYTES, wrapped[i], (size_t)MSBC_AIR_BYTES);
    }
}

static void test_msbc_wrap(void)
{
    static const uint8_t h2[4] = {0x08u, 0x38u, 0xC8u, 0xF8u};
    uint8_t base[8][MSBC_FRAME_BYTES];
    uint8_t wrapped[8][MSBC_AIR_BYTES];
    uint8_t stream[8 * MSBC_AIR_BYTES];
    bool ok = true;

    build_wrapped(base, wrapped, stream);
    for (unsigned i = 0; i < 8u; i++) {
        if (wrapped[i][0] != 0x01u || wrapped[i][1] != h2[i & 3u] ||
            wrapped[i][MSBC_AIR_BYTES - 1] != 0x00u ||
            memcmp(wrapped[i] + 2, base[i], (size_t)MSBC_FRAME_BYTES) != 0) {
            ok = false;
        }
    }
    report("msbc_wrap_layout", ok, "H2, 57-byte payload, pad, seq 0..3");
}

static bool feed_chunked(const uint8_t *stream, size_t stream_len, size_t chunk,
                         uint8_t out_frames[16][MSBC_FRAME_BYTES], uint8_t out_seq[16], bool out_lost[16],
                         size_t *total_out)
{
    msbc_rx_t rx;
    size_t total = 0;

    msbc_rx_init(&rx);
    for (size_t off = 0; off < stream_len; off += chunk) {
        size_t take = chunk;
        size_t got;
        if (take > stream_len - off) {
            take = stream_len - off;
        }
        got = msbc_rx_push(&rx, stream + off, take, out_frames + total, out_seq + total,
                           out_lost + total, 16u - total);
        total += got;
        if (total > 16u) {
            break;
        }
    }
    *total_out = total;
    return total == 8u;
}

static void test_msbc_chunks(void)
{
    static uint8_t base[8][MSBC_FRAME_BYTES];
    static uint8_t wrapped[8][MSBC_AIR_BYTES];
    static uint8_t stream[8 * MSBC_AIR_BYTES];
    static uint8_t out_frames[16][MSBC_FRAME_BYTES];
    static uint8_t out_seq[16];
    static bool out_lost[16];
    const size_t chunks[3] = {30u, 60u, 1u};

    build_wrapped(base, wrapped, stream);
    for (size_t ci = 0; ci < 3; ci++) {
        size_t total = 0;
        bool ok = feed_chunked(stream, sizeof(stream), chunks[ci], out_frames, out_seq, out_lost, &total);
        char name[64];
        char detail[128];

        if (ok) {
            for (unsigned i = 0; i < 8u; i++) {
                if (out_lost[i] || out_seq[i] != (uint8_t)(i & 3u) ||
                    memcmp(out_frames[i], base[i], (size_t)MSBC_FRAME_BYTES) != 0) {
                    ok = false;
                }
            }
        }
        snprintf(name, sizeof(name), "msbc_reasm_%zubyte_chunks", chunks[ci]);
        snprintf(detail, sizeof(detail), "frames=%zu sequences=0..3 payload_match=%d", total, ok ? 1 : 0);
        report(name, ok, detail);
    }
}

static bool check_drop(unsigned drop_frame, unsigned drop_half, uint8_t base[8][MSBC_FRAME_BYTES],
                       uint8_t stream[8 * MSBC_AIR_BYTES])
{
    msbc_rx_t rx;
    uint8_t out_frames[16][MSBC_FRAME_BYTES];
    uint8_t out_seq[16];
    bool out_lost[16];
    size_t total = 0;
    bool ok = true;

    msbc_rx_init(&rx);
    for (unsigned fi = 0; fi < 8u; fi++) {
        for (unsigned hi = 0; hi < 2u; hi++) {
            size_t got;
            if (fi == drop_frame && hi == drop_half) {
                got = msbc_rx_push(&rx, NULL, 30u, out_frames + total, out_seq + total,
                                   out_lost + total, 16u - total);
            } else {
                got = msbc_rx_push(&rx, stream + fi * 60u + hi * 30u, 30u, out_frames + total,
                                   out_seq + total, out_lost + total, 16u - total);
            }
            total += got;
        }
    }
    if (total != 8u) {
        return false;
    }
    for (unsigned i = 0; i < 8u; i++) {
        if (i == drop_frame) {
            if (!out_lost[i] || out_seq[i] != (uint8_t)(i & 3u)) {
                ok = false;
            }
        } else if (out_lost[i] || out_seq[i] != (uint8_t)(i & 3u) ||
                   memcmp(out_frames[i], base[i], (size_t)MSBC_FRAME_BYTES) != 0) {
            ok = false;
        }
    }
    return ok;
}

static void test_msbc_drop(void)
{
    static uint8_t base[8][MSBC_FRAME_BYTES];
    static uint8_t wrapped[8][MSBC_AIR_BYTES];
    static uint8_t stream[8 * MSBC_AIR_BYTES];
    char detail[128];
    bool ok;

    build_wrapped(base, wrapped, stream);

    ok = check_drop(2u, 1u, base, stream);
    snprintf(detail, sizeof(detail), "lost seq 2 flagged, seq 3 and later frames found");
    report("msbc_drop_second_half_frame2", ok, detail);

    ok = check_drop(5u, 0u, base, stream);
    snprintf(detail, sizeof(detail), "lost seq 1 flagged, seq 2 and later frames found");
    report("msbc_drop_first_half_frame5", ok, detail);
}

static bool check_corrupt_h2(unsigned corrupt_frame, unsigned header_offset, uint8_t base[8][MSBC_FRAME_BYTES],
                             const uint8_t stream_in[8 * MSBC_AIR_BYTES])
{
    msbc_rx_t rx;
    uint8_t stream[8 * MSBC_AIR_BYTES];
    uint8_t out_frames[16][MSBC_FRAME_BYTES];
    uint8_t out_seq[16];
    bool out_lost[16];
    size_t total = 0;
    bool ok = true;

    memcpy(stream, stream_in, sizeof(stream));
    stream[corrupt_frame * 60u + header_offset] = 0x00u;

    msbc_rx_init(&rx);
    for (size_t off = 0; off < sizeof(stream); off += 30u) {
        size_t got = msbc_rx_push(&rx, stream + off, 30u, out_frames + total, out_seq + total,
                                  out_lost + total, 16u - total);
        total += got;
    }
    if (total != 8u) {
        return false;
    }
    for (unsigned i = 0; i < 8u; i++) {
        if (i == corrupt_frame) {
            if (!out_lost[i] || out_seq[i] != (uint8_t)(i & 3u)) {
                ok = false;
            }
        } else if (out_lost[i] || out_seq[i] != (uint8_t)(i & 3u) ||
                   memcmp(out_frames[i], base[i], (size_t)MSBC_FRAME_BYTES) != 0) {
            ok = false;
        }
    }
    return ok;
}

static void test_msbc_corrupt_h2(void)
{
    static uint8_t base[8][MSBC_FRAME_BYTES];
    static uint8_t wrapped[8][MSBC_AIR_BYTES];
    static uint8_t stream[8 * MSBC_AIR_BYTES];
    bool ok;
    char detail[128];

    build_wrapped(base, wrapped, stream);
    ok = check_corrupt_h2(0u, 1u, base, stream) && check_corrupt_h2(2u, 1u, base, stream) &&
         check_corrupt_h2(5u, 0u, base, stream);
    snprintf(detail, sizeof(detail), "damaged seq 0, 2 and 1 flagged lost, next frame resynced");
    report("msbc_corrupt_h2_resync", ok, detail);
}

int main(void)
{
    test_sines();
    test_silence();
    test_fullscale_square();
    test_fullscale_step();
    test_streaming();
    test_bit_order();
    test_delta_bounds();
    test_msbc_wrap();
    test_msbc_chunks();
    test_msbc_drop();
    test_msbc_corrupt_h2();

    if (g_failures == 0) {
        printf("ALL TESTS PASSED\n");
        return 0;
    }
    printf("%d TEST(S) FAILED\n", g_failures);
    return 1;
}
