/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/* The audio of a voice link (voice_audio.c): CVSD and mSBC through 30-byte packets, losses and their concealment. */
#include "voice_audio.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL [%d]: ", __LINE__); printf(__VA_ARGS__); printf("\n"); g_fail++; } } while (0)

static uint32_t g_rng = 12345u;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* SNR of a tone of a known frequency: the best fit of a sine and a cosine (and an offset) is the signal, the rest
 * noise and distortion; amp gets the fitted amplitude. */
static double tone_snr(const int16_t *x, size_t n, double f, double fs, double *amp)
{
    double s = 0, c = 0, m = 0;
    for (size_t i = 0; i < n; i++) {
        m += x[i];
    }
    m /= (double)n;
    for (size_t i = 0; i < n; i++) {
        s += (x[i] - m) * sin(2 * PI * f * (double)i / fs);
        c += (x[i] - m) * cos(2 * PI * f * (double)i / fs);
    }
    s *= 2.0 / (double)n;
    c *= 2.0 / (double)n;
    double sig = 0, err = 0;
    for (size_t i = 0; i < n; i++) {
        const double fit = s * sin(2 * PI * f * (double)i / fs) + c * cos(2 * PI * f * (double)i / fs);
        sig += fit * fit;
        err += (x[i] - m - fit) * (x[i] - m - fit);
    }
    *amp = sqrt(s * s + c * c);
    return err > 0 ? 10.0 * log10(sig / err) : 999.0;
}

/* A tone through the codec, packet by packet, losing packets with probability loss (per mille); a lost packet goes
 * in as status 2, or 1 if bad is set. Returns the SNR of the output after the first 100 ms. */
static double run(voice_audio_codec_t codec, double f, unsigned loss_pm, bool bad, bool conceal, double *amp,
                  uint32_t *lost_out)
{
    static voice_audio_t tx, rx;
    voice_audio_init(&tx, codec);
    voice_audio_init(&rx, codec);
    rx.silence = !conceal;
    const double fs = voice_audio_rate(&tx);
    const size_t total = (size_t)fs * 4u; /* 4 s */
    int16_t *out = calloc(total + VOICE_AUDIO_RX_MAX, sizeof(int16_t));
    size_t in_pos = 0, out_pos = 0;
    uint32_t lost = 0;
    while (out_pos < total) {
        int16_t pcm[VOICE_MSBC_SAMPLES];
        const size_t need = voice_audio_tx_need(&tx);
        for (size_t i = 0; i < need; i++, in_pos++) {
            pcm[i] = (int16_t)lrint(8000.0 * sin(2 * PI * f * (double)in_pos / fs));
        }
        uint8_t pkt[VOICE_PKT_BYTES];
        voice_audio_tx(&tx, need ? pcm : NULL, pkt);
        const bool drop = (rnd() % 1000u) < loss_pm;
        lost += drop ? 1u : 0u;
        int16_t dec[VOICE_AUDIO_RX_MAX];
        const size_t got = voice_audio_rx(&rx, drop ? (bad ? pkt : NULL) : pkt, drop ? (bad ? 1u : 2u) : 0u, dec);
        memcpy(&out[out_pos], dec, got * sizeof(int16_t));
        out_pos += got;
    }
    const size_t skip = (size_t)(fs / 10.0);
    const double snr = tone_snr(&out[skip], total - skip, f, fs, amp);
    free(out);
    *lost_out = lost;
    return snr;
}

static void test_clean(void)
{
    double amp;
    uint32_t lost;
    const double cvsd = run(VOICE_AUDIO_CVSD, 1000.0, 0u, false, true, &amp, &lost);
    printf("  CVSD, 1 kHz at -12 dBFS, no loss: SNR %.1f dB, level %.0f of 8000\n", cvsd, amp);
    CHECK(cvsd > 20.0 && amp > 7000.0 && amp < 9000.0, "CVSD clean: %.1f dB, %.0f", cvsd, amp);
    const double msbc = run(VOICE_AUDIO_MSBC, 1000.0, 0u, false, true, &amp, &lost);
    printf("  mSBC, 1 kHz at -12 dBFS, no loss: SNR %.1f dB, level %.0f of 8000\n", msbc, amp);
    CHECK(msbc > 30.0 && amp > 7000.0 && amp < 9000.0, "mSBC clean: %.1f dB, %.0f", msbc, amp);
}

static void test_loss(void)
{
    static const unsigned losses[2] = { 10u, 50u };
    static const double   freqs[3]  = { 440.0, 1000.0, 1500.0 }; /* CVSD at -12 dBFS overloads its slope above 1.6 kHz */
    for (int c = 0; c < 2; c++) {
        const voice_audio_codec_t codec = c ? VOICE_AUDIO_MSBC : VOICE_AUDIO_CVSD;
        for (int l = 0; l < 2; l++) for (int fi = 0; fi < 3; fi++) {
            double amp, amp0;
            uint32_t lost, lost0;
            g_rng = 777u;
            const double plc = run(codec, freqs[fi], losses[l], false, true, &amp, &lost);
            g_rng = 777u;
            const double zero = run(codec, freqs[fi], losses[l], false, false, &amp0, &lost0);
            const double clean = run(codec, freqs[fi], 0u, false, true, &amp0, &lost0);
            printf("  %s, %.0f Hz, %u %% of packets lost (%u): SNR %.1f dB concealed, %.1f dB with silence, %.1f dB "
                   "without loss\n", c ? "mSBC" : "CVSD", freqs[fi], losses[l] / 10u, (unsigned)lost, plc, zero, clean);
            /* better than silence by 6 dB, or within 2 dB of the codec without loss */
            CHECK(plc > zero + 6.0 || plc > clean - 2.0, "%s, %u per mille: concealment %.1f dB, silence %.1f dB",
                  c ? "mSBC" : "CVSD", losses[l], plc, zero);
            CHECK(plc > (l == 0 ? 15.0 : 8.0), "%s, %u per mille: %.1f dB", c ? "mSBC" : "CVSD", losses[l], plc);
        }
    }
    /* an EV3 with a bad CRC (status 1) counts as lost, its bytes are not used */
    double amp;
    uint32_t lost;
    g_rng = 99u;
    const double bad = run(VOICE_AUDIO_MSBC, 440.0, 10u, true, true, &amp, &lost);
    g_rng = 99u;
    double amp2;
    const double none = run(VOICE_AUDIO_MSBC, 440.0, 10u, false, true, &amp2, &lost);
    CHECK(fabs(bad - none) < 0.01, "status 1 is handled as status 2 (%.2f, %.2f dB)", bad, none);
}

static void test_plc_fades_out(void)
{
    voice_plc_t p;
    voice_plc_init(&p, 8000u);
    int16_t pcm[400];
    for (int i = 0; i < 400; i++) {
        pcm[i] = (int16_t)lrint(10000.0 * sin(2 * PI * 300.0 * i / 8000.0));
    }
    voice_plc_good(&p, pcm, 400);
    int16_t fill[480];
    voice_plc_fill(&p, fill, 480); /* 60 ms */
    int peak_early = 0, peak_late = 0;
    for (int i = 0; i < 80; i++) {
        peak_early = abs(fill[i]) > peak_early ? abs(fill[i]) : peak_early;
    }
    for (int i = 400; i < 480; i++) {
        peak_late = abs(fill[i]) > peak_late ? abs(fill[i]) : peak_late;
    }
    CHECK(peak_early > 9000 && peak_late == 0, "the repetition holds its level, then is silent (%d, %d)", peak_early,
          peak_late);
    /* the repetition of a periodic signal continues it */
    double err = 0, sig = 0;
    voice_plc_init(&p, 8000u);
    voice_plc_good(&p, pcm, 400);
    voice_plc_fill(&p, fill, 80);
    for (int i = 0; i < 80; i++) {
        const double want = 10000.0 * sin(2 * PI * 300.0 * (400 + i) / 8000.0);
        err += (fill[i] - want) * (fill[i] - want);
        sig += want * want;
    }
    const double snr = 10.0 * log10(sig / (err + 1e-9));
    printf("  concealment of a 300 Hz tone, first 10 ms: %.1f dB from the tone that went on\n", snr);
    CHECK(snr > 20.0, "the repetition continues the tone (%.1f dB)", snr);
}

/* mSBC keeps time by the packets: nothing received before the stream starts, or both halves of a frame lost, give
 * no more and no less than 60 samples a packet (within a frame), and the tone stays clean. */
static void test_timing(void)
{
    static voice_audio_t tx, rx;
    static int16_t out[200u * VOICE_MSBC_SAMPLES];
    for (unsigned early = 0; early < 4u; early++) {
        voice_audio_init(&tx, VOICE_AUDIO_MSBC);
        voice_audio_init(&rx, VOICE_AUDIO_MSBC);
        size_t n = 0, pos = 0;
        unsigned pkts = 0, worst = 0;
        for (unsigned k = 0; k < early; k++, pkts++) {
            n += voice_audio_rx(&rx, NULL, 2u, &out[n]);
        }
        for (unsigned k = 0; k < 300u; k++, pkts++) {
            int16_t pcm[VOICE_MSBC_SAMPLES];
            const size_t need = voice_audio_tx_need(&tx);
            for (size_t i = 0; i < need; i++, pos++) {
                pcm[i] = (int16_t)lrint(8000.0 * sin(2 * PI * 1000.0 * (double)pos / 16000.0));
            }
            uint8_t pkt[VOICE_PKT_BYTES];
            voice_audio_tx(&tx, need ? pcm : NULL, pkt);
            const bool drop = k == 101u || k == 102u || k == 200u || k == 201u; /* both halves, either alignment */
            n += voice_audio_rx(&rx, drop ? NULL : pkt, drop ? 2u : 0u, &out[n]);
            const long diff = (long)n - (long)(pkts + 1u) * 60L;
            worst = (unsigned)labs(diff) > worst ? (unsigned)labs(diff) : worst;
        }
        double amp;
        const double snr = tone_snr(&out[960], n - 960u, 1000.0, 16000.0, &amp);
        CHECK(worst <= VOICE_MSBC_SAMPLES * 3u / 2u && snr > 30.0, "mSBC, %u packets lost before the stream: %zu samples for %u "
              "packets (off by %u at worst), SNR %.1f dB", early, n, pkts, worst, snr);
        if (early == 3u) {
            printf("  mSBC timing: 3 packets lost before the stream, both halves of 2 frames lost: %zu samples for %u "
                   "packets (off by %u at worst), SNR %.1f dB\n", n, pkts, worst, snr);
        }
    }
}

static void test_garbage(void)
{
    static voice_audio_t rx;
    voice_audio_init(&rx, VOICE_AUDIO_MSBC);
    int16_t out[VOICE_AUDIO_RX_MAX];
    size_t total = 0;
    for (int i = 0; i < 400; i++) {
        uint8_t pkt[VOICE_PKT_BYTES];
        for (unsigned k = 0; k < VOICE_PKT_BYTES; k++) {
            pkt[k] = (uint8_t)rnd();
        }
        total += voice_audio_rx(&rx, pkt, 0u, out);
    }
    CHECK(total <= 400u / 2u * VOICE_MSBC_SAMPLES + VOICE_AUDIO_RX_MAX, "garbage: no more output than time (%zu)", total);
    voice_audio_init(&rx, VOICE_AUDIO_CVSD);
    CHECK(voice_audio_rx(&rx, NULL, 2u, out) == VOICE_CVSD_SAMPLES, "CVSD: a lost packet gives its 30 samples");
}

int main(void)
{
    printf("voice audio:\n");
    test_clean();
    test_loss();
    test_plc_fades_out();
    test_timing();
    test_garbage();
    if (g_fail) {
        printf("voice audio: %d failed\n", g_fail);
        return 1;
    }
    printf("voice audio: all passed\n");
    return 0;
}
