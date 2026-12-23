/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The SBC decoder of the sink (src/sbc_dec.c): every mode against the PCM that was encoded and, for 8 subbands,
 * against the reference decoder of sbc_enc.c. Frames with 8 subbands come from the library's encoder; those with 4
 * from the small encoder below, written from A2DP Appendix B, because the library's has no such mode.
 *
 *   test_sbc_dec                         the tests
 *   test_sbc_dec decode in.sbc out.pcm   decodes a file (-msbc before it: mSBC), for the comparison with ffmpeg
 *   test_sbc_dec encode out.sbc          a joint stereo file from the library's encoder, likewise
 *   test_sbc_dec compare a.pcm b.pcm     the largest difference and the SNR of two PCM files
 */
#include "sbc_dec.h"
#include "sbc_enc.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int s_failures;

static void check(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL: %s\n", what);
        s_failures++;
    }
}

/* Two tones per channel, different in left and right, far enough below full scale. */
static void make_tones(int16_t *pcm, size_t frames, int channels, uint32_t rate)
{
    for (size_t n = 0; n < frames; n++) {
        const double t = (double)n / rate;
        const double l = 9000.0 * sin(2 * M_PI * 997.0 * t) + 4500.0 * cos(2 * M_PI * 3120.0 * t);
        const double r = 8000.0 * sin(2 * M_PI * 1480.0 * t) - 4000.0 * sin(2 * M_PI * 997.0 * t);
        pcm[n * channels] = (int16_t)lrint(l);
        if (channels == 2) {
            pcm[n * 2 + 1] = (int16_t)lrint(r);
        }
    }
}

/* SNR in dB of `out` against `in`, `delay` samples earlier; all channels together, the start left out. */
static double snr_db(const int16_t *in, const int16_t *out, size_t frames, int channels, size_t delay)
{
    double sig = 0.0, err = 1e-9;
    for (size_t n = 320; n + delay < frames; n++) {
        for (int c = 0; c < channels; c++) {
            const double s = in[n * channels + c];
            const double d = out[(n + delay) * channels + c] - s;
            sig += s * s;
            err += d * d;
        }
    }
    return 10.0 * log10(sig / err);
}

/* ---- An encoder for 4 subbands (A2DP Appendix B, 12.6 and 12.7), plain floating point ---- */

static const double k_proto4[40] = {
    0.00000000E+00,  5.36548976E-04,  1.49188357E-03,  2.73370904E-03,  3.83720193E-03,  3.89205149E-03,
    1.86581691E-03,  -3.06012286E-03, 1.09137620E-02,  2.04385087E-02,  2.88757392E-02,  3.21939290E-02,
    2.58767811E-02,  6.13245186E-03,  -2.88217274E-02, -7.76463494E-02, 1.35593274E-01,  1.94987841E-01,
    2.46636662E-01,  2.81828203E-01,  2.94315332E-01,  2.81828203E-01,  2.46636662E-01,  1.94987841E-01,
    -1.35593274E-01, -7.76463494E-02, -2.88217274E-02, 6.13245186E-03,  2.58767811E-02,  3.21939290E-02,
    2.88757392E-02,  2.04385087E-02,  -1.09137620E-02, -3.06012286E-03, 1.86581691E-03,  3.89205149E-03,
    3.83720193E-03,  2.73370904E-03,  1.49188357E-03,  5.36548976E-04,
};

typedef struct {
    sbc_params_t p;
    double       x[2][40];
} enc4_t;

typedef struct {
    uint8_t *buf;
    size_t   bit;
} bits_t;

static void put(bits_t *b, uint32_t v, int n)
{
    while (n-- > 0) {
        if ((v >> n) & 1u) {
            b->buf[b->bit >> 3] |= (uint8_t)(0x80u >> (b->bit & 7u));
        }
        b->bit++;
    }
}

static uint8_t crc8(uint8_t crc, const uint8_t *d, size_t bits)
{
    for (size_t i = 0; i < bits; i++) {
        const uint8_t in = (d[i >> 3] >> (7u - (i & 7u))) & 1u;
        crc = (uint8_t)((crc << 1) ^ ((in ^ (crc >> 7)) ? 0x1Du : 0u));
    }
    return crc;
}

static void allocate4(const sbc_params_t *p, int sf[2][4], int bits[2][4])
{
    static const int k_off[4][4] = { { -1, 0, 0, 0 }, { -2, 0, 0, 1 }, { -2, 0, 0, 1 }, { -2, 0, 0, 1 } };
    const int  n_ch   = p->mode == SBC_MODE_MONO ? 1 : 2;
    const bool shared = p->mode == SBC_MODE_STEREO || p->mode == SBC_MODE_JOINT_STEREO;
    const int  rounds = shared ? 1 : n_ch;
    for (int round = 0; round < rounds; round++) {
        const int from = shared ? 0 : round, to = shared ? n_ch : round + 1;
        int need[2][4], most = -100;
        for (int c = from; c < to; c++) {
            for (int sb = 0; sb < 4; sb++) {
                if (p->alloc == SBC_ALLOC_SNR) {
                    need[c][sb] = sf[c][sb];
                } else if (sf[c][sb] == 0) {
                    need[c][sb] = -5;
                } else {
                    const int l = sf[c][sb] - k_off[p->freq][sb];
                    need[c][sb] = l > 0 ? l / 2 : l;
                }
                most = need[c][sb] > most ? need[c][sb] : most;
            }
        }
        int count = 0, slice = 0, bitslice = most + 1;
        do {
            bitslice--;
            count += slice;
            slice = 0;
            for (int c = from; c < to; c++) {
                for (int sb = 0; sb < 4; sb++) {
                    if (need[c][sb] > bitslice + 1 && need[c][sb] < bitslice + 16) {
                        slice++;
                    } else if (need[c][sb] == bitslice + 1) {
                        slice += 2;
                    }
                }
            }
        } while (count + slice < p->bitpool);
        if (count + slice == p->bitpool) {
            count += slice;
            bitslice--;
        }
        for (int c = from; c < to; c++) {
            for (int sb = 0; sb < 4; sb++) {
                const int b = need[c][sb] - bitslice;
                bits[c][sb] = need[c][sb] < bitslice + 2 ? 0 : (b > 16 ? 16 : b);
            }
        }
        /* What is left goes round by subband, for a shared pool by channel within it. */
        for (int pass = 0; pass < 2; pass++) {
            for (int sb = 0; sb < 4; sb++) {
                for (int c = from; c < to; c++) {
                    if (pass == 0 && bits[c][sb] >= 2 && bits[c][sb] < 16 && count < p->bitpool) {
                        bits[c][sb]++;
                        count++;
                    } else if (pass == 0 && need[c][sb] == bitslice + 1 && p->bitpool > count + 1) {
                        bits[c][sb] = 2;
                        count += 2;
                    } else if (pass == 1 && bits[c][sb] < 16 && count < p->bitpool) {
                        bits[c][sb]++;
                        count++;
                    }
                }
            }
        }
    }
}

static int scale_of(double most)
{
    int sf = 0;
    while (sf < 15 && most >= (double)(2u << sf)) {
        sf++;
    }
    return sf;
}

static size_t encode4(enc4_t *e, const int16_t *pcm, uint8_t *out)
{
    const sbc_params_t *p    = &e->p;
    const int           n_ch = p->mode == SBC_MODE_MONO ? 1 : 2;
    double              s[16][2][4];
    for (int blk = 0; blk < p->blocks; blk++) {
        for (int c = 0; c < n_ch; c++) {
            double *x = e->x[c];
            memmove(&x[4], &x[0], 36 * sizeof(x[0]));
            for (int i = 0; i < 4; i++) {
                x[3 - i] = pcm[(blk * 4 + i) * n_ch + c];
            }
            for (int sb = 0; sb < 4; sb++) {
                double acc = 0.0;
                for (int i = 0; i < 40; i++) {
                    acc += cos((sb + 0.5) * ((i & 7) - 2) * M_PI / 4) * k_proto4[i] * x[i];
                }
                s[blk][c][sb] = acc;
            }
        }
    }
    int     sf[2][4] = { { 0 } };
    uint8_t join     = 0;
    for (int sb = 0; sb < 4; sb++) {
        double m[4] = { 0 }; /* left, right, mid, side */
        for (int blk = 0; blk < p->blocks; blk++) {
            const double l = s[blk][0][sb], r = n_ch == 2 ? s[blk][1][sb] : 0.0;
            m[0] = fmax(m[0], fabs(l));
            m[1] = fmax(m[1], fabs(r));
            m[2] = fmax(m[2], fabs((l + r) / 2));
            m[3] = fmax(m[3], fabs((l - r) / 2));
        }
        sf[0][sb] = scale_of(m[0]);
        sf[1][sb] = scale_of(m[1]);
        if (p->mode == SBC_MODE_JOINT_STEREO && sb < 3 && scale_of(m[2]) + scale_of(m[3]) < sf[0][sb] + sf[1][sb]) {
            join |= (uint8_t)(0x80u >> sb);
            sf[0][sb] = scale_of(m[2]);
            sf[1][sb] = scale_of(m[3]);
            for (int blk = 0; blk < p->blocks; blk++) {
                const double l = s[blk][0][sb], r = s[blk][1][sb];
                s[blk][0][sb] = (l + r) / 2;
                s[blk][1][sb] = (l - r) / 2;
            }
        }
    }
    int bits[2][4];
    allocate4(p, sf, bits);

    const size_t len = sbc_frame_length(p);
    memset(out, 0, len);
    out[0] = 0x9C;
    out[1] = (uint8_t)((p->freq << 6) | ((p->blocks / 4 - 1) << 4) | (p->mode << 2) | (p->alloc << 1));
    out[2] = p->bitpool;
    bits_t b = { out, 32 };
    if (p->mode == SBC_MODE_JOINT_STEREO) {
        put(&b, join >> 4, 4);
    }
    for (int c = 0; c < n_ch; c++) {
        for (int sb = 0; sb < 4; sb++) {
            put(&b, (uint32_t)sf[c][sb], 4);
        }
    }
    out[3] = crc8(crc8(0x0F, &out[1], 16), &out[4], b.bit - 32);
    for (int blk = 0; blk < p->blocks; blk++) {
        for (int c = 0; c < n_ch; c++) {
            for (int sb = 0; sb < 4; sb++) {
                if (bits[c][sb] > 0) {
                    const double levels = (double)((1u << bits[c][sb]) - 1u);
                    double       q      = floor((s[blk][c][sb] / (double)(2u << sf[c][sb]) + 1.0) * levels / 2.0);
                    q = q < 0.0 ? 0.0 : (q > levels - 1.0 ? levels - 1.0 : q);
                    put(&b, (uint32_t)q, bits[c][sb]);
                }
            }
        }
    }
    check((b.bit + 7) / 8 <= len, "the test's own encoder stays within the frame");
    return len;
}

/* ---- The tests ---- */

#define FRAMES 40

static const char *const k_mode[4] = { "mono", "dual", "stereo", "joint" };

/* Every mode, block count, allocation and rate at one quality. Returns the worst SNR per channel mode. */
static void run_modes(int subbands, double worst[4], int *combinations, int *most_diff)
{
    static const uint8_t k_blocks[4] = { 4, 8, 12, 16 };
    for (int mode = 0; mode < 4; mode++) {
        worst[mode] = 1e9;
        for (int cfg = 0; cfg < 32; cfg++) {
            sbc_params_t p = {
                .freq     = (sbc_freq_t)(cfg >> 3),
                .blocks   = k_blocks[(cfg >> 1) & 3],
                .mode     = (sbc_mode_t)mode,
                .alloc    = (sbc_alloc_t)(cfg & 1),
                .subbands = (uint8_t)subbands,
                .bitpool  = (uint8_t)((mode < 2 ? 5 : 10) * subbands),
            };
            const int    ch  = mode == 0 ? 1 : 2;
            const size_t spf = (size_t)p.blocks * subbands, total = FRAMES * spf;
            int16_t     *in  = calloc(total * ch, sizeof(*in));
            int16_t     *out = calloc(total * ch, sizeof(*out));
            int16_t     *ref = calloc(total * 2, sizeof(*ref));
            make_tones(in, total, ch, sbc_sample_rate_hz(p.freq));

            static sbc_enc_t     enc;
            static enc4_t        enc4;
            static sbc_dec_t     rdec;
            static sbc_decoder_t dec;
            sbc_enc_init(&enc, &p);
            memset(&enc4, 0, sizeof(enc4));
            enc4.p = p;
            sbc_dec_init(&rdec);
            sbc_decoder_init(&dec, false, false);
            int worst_diff = 0;
            for (size_t f = 0; f < FRAMES; f++) {
                /* As long as the frame is, so that the sanitizer sees a read past it. */
                const size_t len  = sbc_frame_length(&p);
                uint8_t     *buf  = malloc(len);
                const size_t made = subbands == 8 ? sbc_encode_frame(&enc, &in[f * spf * ch], ch, buf, len)
                                                  : encode4(&enc4, &in[f * spf * ch], buf);
                sbc_frame_info_t fi;
                const int err = sbc_decoder_decode(&dec, buf, len, &out[f * spf * ch], spf * ch, &fi);
                if (made != len || err != SBC_DECODER_OK || fi.bytes != len || fi.samples != spf ||
                    fi.channels != ch || fi.mode != mode || fi.alloc != (cfg & 1) || fi.blocks != p.blocks ||
                    fi.subbands != subbands || fi.bitpool != p.bitpool ||
                    fi.sample_rate != sbc_sample_rate_hz(p.freq)) {
                    printf("FAIL: %d subbands, %s, cfg %d, frame %zu: error %d\n", subbands, k_mode[mode], cfg, f, err);
                    s_failures++;
                    f = FRAMES;
                }
                if (subbands == 8 && f < FRAMES) {
                    sbc_decode_frame(&rdec, buf, len, &ref[f * spf * 2], spf, NULL);
                    for (size_t n = f * spf; n < (f + 1) * spf; n++) {
                        for (int c = 0; c < ch; c++) {
                            const int d = abs(out[n * ch + c] - ref[n * 2 + c]);
                            worst_diff = d > worst_diff ? d : worst_diff;
                        }
                    }
                }
                free(buf);
            }
            *most_diff = worst_diff > *most_diff ? worst_diff : *most_diff;
            const double snr = snr_db(in, out, total, ch, subbands == 8 ? 73 : 37);
            worst[mode]      = snr < worst[mode] ? snr : worst[mode];
            (*combinations)++;
            free(in);
            free(out);
            free(ref);
        }
    }
}

static size_t msbc_frame(sbc_enc_t *enc, const int16_t *pcm, uint8_t *out)
{
    const size_t n = sbc_encode_frame(enc, pcm, 1, out, 64);
    out[0] = 0xAD;
    out[1] = 0x00;
    out[2] = 0x00;
    out[3] = crc8(crc8(0x0F, &out[1], 16), &out[4], 32);
    return n;
}

static void test_msbc(void)
{
    static sbc_enc_t     enc;
    static sbc_decoder_t dec;
    sbc_params_t         p = { SBC_FREQ_16000, 16, SBC_MODE_MONO, SBC_ALLOC_LOUDNESS, 8, 26 };
    sbc_enc_init(&enc, &p);
    enc.params.blocks = 15; /* mSBC's block count, which the library's encoder does not offer */
    sbc_decoder_init(&dec, true, false);
    int16_t in[FRAMES * 120], out[FRAMES * 120];
    make_tones(in, FRAMES * 120, 1, 16000);
    for (int f = 0; f < FRAMES; f++) {
        uint8_t          buf[64];
        sbc_frame_info_t fi;
        check(msbc_frame(&enc, &in[f * 120], buf) == 57, "an mSBC frame has 57 bytes");
        check(sbc_decoder_decode(&dec, buf, 57, &out[f * 120], 120, &fi) == SBC_DECODER_OK && fi.bytes == 57 &&
                  fi.samples == 120 && fi.sample_rate == 16000 && fi.blocks == 15,
              "mSBC frame decoded");
    }
    const double snr = snr_db(in, out, FRAMES * 120, 1, 73);
    printf("  mSBC: SNR %.1f dB\n", snr);
    check(snr > 35.0, "mSBC SNR");
    sbc_decoder_init(&dec, false, false);
    uint8_t buf[64];
    msbc_frame(&enc, in, buf);
    check(sbc_decoder_decode(&dec, buf, 57, out, 120, NULL) == SBC_DECODER_ERR_SYNC, "an SBC decoder refuses mSBC");
}

static void test_errors(void)
{
    static sbc_enc_t     enc;
    static sbc_decoder_t dec;
    sbc_params_t         p = { SBC_FREQ_44100, 16, SBC_MODE_JOINT_STEREO, SBC_ALLOC_LOUDNESS, 8, 53 };
    int16_t              in[256], out[256];
    uint8_t              buf[119];
    sbc_frame_info_t     fi;
    make_tones(in, 128, 2, 44100);
    sbc_enc_init(&enc, &p);
    sbc_encode_frame(&enc, in, 2, buf, sizeof(buf));
    sbc_decoder_init(&dec, false, false);

    check(sbc_decoder_decode(NULL, buf, 119, out, 256, &fi) == SBC_DECODER_ERR_ARG, "no decoder");
    check(sbc_decoder_decode(&dec, NULL, 119, out, 256, &fi) == SBC_DECODER_ERR_ARG, "no input");
    check(sbc_decoder_decode(&dec, buf, 119, NULL, 256, &fi) == SBC_DECODER_ERR_ARG, "no output");
    check(sbc_decoder_decode(&dec, buf, 3, out, 256, &fi) == SBC_DECODER_ERR_SHORT && fi.bytes == 0, "half a header");
    check(sbc_decoder_decode(&dec, buf, 118, out, 256, &fi) == SBC_DECODER_ERR_SHORT && fi.bytes == 119,
          "a byte is missing, and the length is known");
    check(sbc_decoder_decode(&dec, buf, 119, out, 255, &fi) == SBC_DECODER_ERR_SPACE, "one sample too few of room");
    check(sbc_decoder_decode(&dec, buf + 1, 118, out, 256, &fi) == SBC_DECODER_ERR_SYNC, "no syncword");
    buf[5] ^= 0x10;
    check(sbc_decoder_decode(&dec, buf, 119, out, 256, &fi) == SBC_DECODER_ERR_CRC, "a damaged scale factor");
    buf[5] ^= 0x10;
    buf[2] = 1;
    check(sbc_decoder_decode(&dec, buf, 119, out, 256, &fi) == SBC_DECODER_ERR_HEADER, "bitpool 1");
    buf[2] = 251;
    check(sbc_decoder_decode(&dec, buf, 119, out, 256, &fi) == SBC_DECODER_ERR_HEADER, "bitpool 251");
    buf[2] = 129;
    buf[1] = (uint8_t)((buf[1] & ~0x0Cu) | 0x04u);
    check(sbc_decoder_decode(&dec, buf, 119, out, 256, &fi) == SBC_DECODER_ERR_HEADER, "dual channel, bitpool 129");

    /* The largest frames there are. */
    static const struct { sbc_mode_t mode; uint8_t bitpool; uint16_t bytes; } k_big[] = {
        { SBC_MODE_MONO, 128, 264 }, { SBC_MODE_DUAL_CHANNEL, 128, 524 }, { SBC_MODE_STEREO, 250, 512 },
        { SBC_MODE_JOINT_STEREO, 250, 513 },
    };
    for (size_t i = 0; i < sizeof(k_big) / sizeof(k_big[0]); i++) {
        p.mode    = k_big[i].mode;
        p.bitpool = k_big[i].bitpool;
        uint8_t *big = malloc(k_big[i].bytes);
        sbc_enc_init(&enc, &p);
        check(sbc_encode_frame(&enc, in, 2, big, k_big[i].bytes) == k_big[i].bytes, "a frame of the largest size");
        check(sbc_decoder_decode(&dec, big, k_big[i].bytes, out, 256, &fi) == SBC_DECODER_OK &&
                  fi.bytes == k_big[i].bytes, "decoded");
        free(big);
    }

    /* A damaged header that names another format must not cost the filters their history. */
    sbc_decoder_t a, b;
    int16_t       out_b[256];
    p.mode    = SBC_MODE_STEREO;
    p.bitpool = 53;
    sbc_enc_init(&enc, &p);
    sbc_decoder_init(&a, false, false);
    sbc_decoder_init(&b, false, false);
    uint8_t f1[256], f2[256], bad[256];
    const size_t n = sbc_encode_frame(&enc, in, 2, f1, sizeof(f1));
    sbc_encode_frame(&enc, in, 2, f2, sizeof(f2));
    memcpy(bad, f1, sizeof(bad));
    bad[1] ^= 0x40;
    sbc_decoder_decode(&a, f1, n, out, 256, NULL);
    sbc_decoder_decode(&b, f1, n, out_b, 256, NULL);
    check(sbc_decoder_decode(&a, bad, n, out, 256, NULL) == SBC_DECODER_ERR_CRC, "another rate with a wrong CRC");
    sbc_decoder_decode(&a, f2, n, out, 256, NULL);
    sbc_decoder_decode(&b, f2, n, out_b, 256, NULL);
    check(memcmp(out, out_b, sizeof(out)) == 0, "the frame after a damaged one sounds as if there had been none");

    /* A mono frame on a stereo output. */
    p.mode    = SBC_MODE_MONO;
    p.bitpool = 31;
    sbc_enc_init(&enc, &p);
    const size_t m = sbc_encode_frame(&enc, in, 2, f1, sizeof(f1));
    sbc_decoder_init(&a, false, true);
    sbc_decoder_init(&b, false, false);
    check(sbc_decoder_decode(&a, f1, m, out, 256, &fi) == SBC_DECODER_OK && fi.channels == 1, "mono to stereo");
    check(sbc_decoder_decode(&b, f1, m, out_b, 128, NULL) == SBC_DECODER_OK, "mono to mono needs half the room");
    int same = 1;
    for (int i = 0; i < 128; i++) {
        same = same && out[i * 2] == out_b[i] && out[i * 2 + 1] == out_b[i];
    }
    check(same, "both channels carry the mono sound");
}

/* Bytes that are no stream: any result, no access outside the buffers (the sanitizer's part). Every second frame gets
 * a valid CRC, so that the decoder behind it is reached too. */
static void test_noise(void)
{
    static sbc_decoder_t dec;
    uint32_t             seed = 1u;
    int                  ok   = 0;
    sbc_decoder_init(&dec, false, true);
    for (int i = 0; i < 20000; i++) {
        uint8_t raw[SBC_DECODER_MAX_FRAME_BYTES];
        int16_t pcm[256];
        for (size_t k = 0; k < sizeof(raw); k++) {
            seed   = seed * 1664525u + 1013904223u;
            raw[k] = (uint8_t)(seed >> 24);
        }
        raw[0] = 0x9C;
        sbc_frame_info_t fi;
        if (sbc_frame_probe(raw, sizeof(raw), false, &fi) == SBC_DECODER_OK) {
            if (i & 1) {
                size_t bits = (size_t)fi.subbands * fi.channels * 4u + (fi.mode == 3 ? fi.subbands : 0u);
                raw[3] = crc8(crc8(0x0F, &raw[1], 16), &raw[4], bits);
            }
            uint8_t *in = malloc(fi.bytes);
            memcpy(in, raw, fi.bytes);
            ok += sbc_decoder_decode(&dec, in, fi.bytes, pcm, 256, NULL) == SBC_DECODER_OK;
            free(in);
        }
    }
    check(ok > 5000, "random frames with a valid CRC are decoded");
}

/* ---- The file modes ---- */

static uint8_t *read_file(const char *name, size_t *len)
{
    FILE *f = fopen(name, "rb");
    if (f == NULL) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    rewind(f);
    uint8_t *d = malloc(*len + 1u);
    *len = fread(d, 1, *len, f);
    fclose(f);
    return d;
}

static int decode_file(const char *from, const char *to, bool msbc)
{
    static sbc_decoder_t dec;
    size_t               len = 0, at = 0, frames = 0;
    uint8_t             *d = read_file(from, &len);
    FILE                *f = fopen(to, "wb");
    if (d == NULL || f == NULL) {
        return 1;
    }
    sbc_decoder_init(&dec, msbc, false);
    sbc_frame_info_t fi = { 0 };
    while (at < len) {
        int16_t   pcm[256];
        const int err = sbc_decoder_decode(&dec, &d[at], len - at, pcm, 256, &fi);
        if (err != SBC_DECODER_OK) {
            printf("error %d at byte %zu of %zu\n", err, at, len);
            break;
        }
        fwrite(pcm, 2, (size_t)fi.samples * fi.channels, f);
        at += fi.bytes;
        frames++;
    }
    printf("%zu frames: %u Hz, mode %s, %u blocks, %u subbands, bitpool %u\n", frames, (unsigned)fi.sample_rate,
           k_mode[fi.mode], fi.blocks, fi.subbands, fi.bitpool);
    fclose(f);
    free(d);
    return at == len ? 0 : 1;
}

static int encode_file(const char *to)
{
    static sbc_enc_t   enc;
    const sbc_params_t p = { SBC_FREQ_44100, 16, SBC_MODE_JOINT_STEREO, SBC_ALLOC_LOUDNESS, 8, 53 };
    static int16_t     in[44100 / 128 * 128 * 2];
    FILE              *f = fopen(to, "wb");
    if (f == NULL) {
        return 1;
    }
    make_tones(in, 44100 / 128 * 128, 2, 44100);
    sbc_enc_init(&enc, &p);
    for (int i = 0; i < 44100 / 128; i++) {
        uint8_t buf[128];
        fwrite(buf, 1, sbc_encode_frame(&enc, &in[i * 256], 2, buf, sizeof(buf)), f);
    }
    fclose(f);
    return 0;
}

static int compare_files(const char *a, const char *b)
{
    size_t         la = 0, lb = 0;
    const int16_t *x = (const int16_t *)(const void *)read_file(a, &la);
    const int16_t *y = (const int16_t *)(const void *)read_file(b, &lb);
    if (x == NULL || y == NULL || la == 0) {
        free((void *)x);
        free((void *)y);
        return 1;
    }
    const size_t n    = (la < lb ? la : lb) / 2;
    int          most = 0;
    double       sig = 0, err = 1e-9;
    for (size_t i = 0; i < n; i++) {
        const int d = abs(x[i] - y[i]);
        most = d > most ? d : most;
        sig += (double)y[i] * y[i];
        err += (double)d * d;
    }
    printf("%zu samples: largest difference %d, %.1f dB apart\n", n, most, 10 * log10(sig / err));
    free((void *)x); /* LeakSanitizer (on by default on Linux) */
    free((void *)y);
    return most <= 8 && n > 1000 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 5 && strcmp(argv[1], "-msbc") == 0 && strcmp(argv[2], "decode") == 0) {
        return decode_file(argv[3], argv[4], true);
    }
    if (argc == 4 && strcmp(argv[1], "decode") == 0) {
        return decode_file(argv[2], argv[3], false);
    }
    if (argc == 3 && strcmp(argv[1], "encode") == 0) {
        return encode_file(argv[2]);
    }
    if (argc == 4 && strcmp(argv[1], "compare") == 0) {
        return compare_files(argv[2], argv[3]);
    }

    printf("=== SBC decoder ===\n");
    for (int subbands = 4; subbands <= 8; subbands += 4) {
        double worst[4];
        int    combinations = 0, most_diff = 0;
        run_modes(subbands, worst, &combinations, &most_diff);
        printf("  %d subbands, %d formats, worst SNR: mono %.1f, dual %.1f, stereo %.1f, joint %.1f dB\n", subbands,
               combinations, worst[0], worst[1], worst[2], worst[3]);
        for (int m = 0; m < 4; m++) {
            check(worst[m] > 45.0, "SNR of every format above 45 dB");
        }
        if (subbands == 8) {
            printf("  largest difference from the reference decoder: %d of 32768\n", most_diff);
            check(most_diff <= 8, "within 8 steps of the reference decoder");
        }
    }
    test_msbc();
    test_errors();
    test_noise();
    printf("  decoder state: %zu bytes here\n", sizeof(sbc_decoder_t));
    printf(s_failures ? "%d FAILED\n" : "ALL PASS\n", s_failures);
    return s_failures != 0;
}
