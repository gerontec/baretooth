/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Bluetooth A2DP SBC (Low Complexity Subband Coding) Encoder & Reference Decoder
 * Compliant with Bluetooth A2DP Specification v1.3.2 Appendix B.
 */
#include "sbc_enc.h"

#include <math.h>
#include <string.h>

/* SBC_ENC_IN_IRAM=1 runs the encoder from internal RAM: on a chip whose code runs from a small flash cache shared
 * with the radio and the application, cache misses can cost the encoder several times its own work. */
#if defined(ESP_PLATFORM) || (defined(SBC_ENC_IN_IRAM) && SBC_ENC_IN_IRAM)
#include "esp_attr.h"
#endif

#if defined(SBC_ENC_IN_IRAM) && SBC_ENC_IN_IRAM
#define SBC_HOT IRAM_ATTR
#else
#define SBC_HOT
#endif

#if defined(ESP_PLATFORM)
#define SBC_RAM_TABLE DRAM_ATTR
#else
#define SBC_RAM_TABLE
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* A2DP Spec Appendix B Table 12.6: Loudness offset table for 8 subbands */
static const int8_t SBC_RAM_TABLE kOffset8[4][8] = {
    { -2, 0, 0, 0, 0, 0, 0, 1 }, /* 16 kHz */
    { -3, 0, 0, 0, 0, 0, 1, 2 }, /* 32 kHz */
    { -4, 0, 0, 0, 0, 0, 1, 2 }, /* 44.1 kHz */
    { -4, 0, 0, 0, 0, 0, 1, 2 }, /* 48 kHz */
};

/* A2DP Spec Appendix B 12.5.1: CRC-8 polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x1D), init 0x0F, MSB-first.
 * Nibble lookup table keeps RAM cost to 16 bytes while processing 4 bits per step. */
static const uint8_t SBC_RAM_TABLE kCrc8Nibble[16] = {
    0x00u, 0x1Du, 0x3Au, 0x27u, 0x74u, 0x69u, 0x4Eu, 0x53u,
    0xE8u, 0xF5u, 0xD2u, 0xCFu, 0x9Cu, 0x81u, 0xA6u, 0xBBu,
};

static inline uint8_t crc8_byte(uint8_t crc, uint8_t b)
{
    crc = (uint8_t)((crc << 4) ^ kCrc8Nibble[(crc >> 4) ^ (b >> 4)]);
    crc = (uint8_t)((crc << 4) ^ kCrc8Nibble[(crc >> 4) ^ (b & 0x0Fu)]);
    return crc;
}

/* Header CRC over bytes [1], [2] and [4..pos-1] (8 subbands are always whole bytes). */
static SBC_HOT uint8_t sbc_header_crc(const uint8_t *frame, size_t pos)
{
    uint8_t crc = 0x0Fu;
    crc = crc8_byte(crc, frame[1]);
    crc = crc8_byte(crc, frame[2]);
    for (size_t i = 4u; i < pos; i++) {
        crc = crc8_byte(crc, frame[i]);
    }
    return crc;
}

uint32_t sbc_sample_rate_hz(sbc_freq_t freq)
{
    switch (freq) {
    case SBC_FREQ_16000: return 16000u;
    case SBC_FREQ_32000: return 32000u;
    case SBC_FREQ_44100: return 44100u;
    case SBC_FREQ_48000: return 48000u;
    default:             return 44100u;
    }
}

uint16_t sbc_pcm_samples_per_frame(const sbc_params_t *params)
{
    if (!params) {
        return 128u;
    }
    return (uint16_t)((uint16_t)params->blocks * (uint16_t)params->subbands);
}

/* Local change: the bitpools a frame can have (A2DP Appendix B 12.5): 2 .. 16 * subbands per channel for mono and dual
 * channel, 32 * subbands for both channels together; above 250 is reserved. With more, the bit allocation below would
 * look for a place for bits that no subband can take. */
static unsigned max_bitpool(sbc_mode_t mode)
{
    return (mode == SBC_MODE_MONO || mode == SBC_MODE_DUAL_CHANNEL) ? 128u : 250u;
}

static void bitpool_into_range(sbc_params_t *p)
{
    const unsigned most = max_bitpool(p->mode);
    p->bitpool = (uint8_t)(p->bitpool < 2u ? 2u : p->bitpool > most ? most : p->bitpool);
}

SBC_HOT uint16_t sbc_frame_length(const sbc_params_t *params)
{
    if (!params) {
        return 0u;
    }
    uint32_t m = params->subbands ? params->subbands : 8u;
    uint32_t b = params->blocks ? params->blocks : 16u;
    uint32_t bp = params->bitpool;
    uint32_t c = (params->mode == SBC_MODE_MONO) ? 1u : 2u;

    uint32_t sf_bytes = (4u * m * c) / 8u;
    uint32_t payload_bits = 0u;
    if (params->mode == SBC_MODE_MONO || params->mode == SBC_MODE_DUAL_CHANNEL) {
        payload_bits = b * c * bp;
    } else if (params->mode == SBC_MODE_STEREO) {
        payload_bits = b * bp;
    } else {
        /* JOINT_STEREO: M join flags (including last subband RFA=0) + B * bitpool */
        payload_bits = m + b * bp;
    }
    return (uint16_t)(4u + sf_bytes + ((payload_bits + 7u) / 8u));
}

uint16_t sbc_parse_header(const uint8_t *in, size_t in_len, sbc_params_t *params)
{
    if (!in || in_len < 4u || in[0] != SBC_SYNCWORD || (in[1] & 0x01u) == 0u) {
        return 0u; /* not a frame, or 4 subbands */
    }
    sbc_params_t q;
    q.freq     = (sbc_freq_t)((in[1] >> 6) & 0x03u);
    q.blocks   = (uint8_t)((((in[1] >> 4) & 0x03u) + 1u) * 4u);
    q.mode     = (sbc_mode_t)((in[1] >> 2) & 0x03u);
    q.alloc    = (sbc_alloc_t)((in[1] >> 1) & 0x01u);
    q.subbands = 8u;
    q.bitpool  = in[2];
    if (q.bitpool < 2u || q.bitpool > max_bitpool(q.mode)) {
        return 0u;
    }
    const uint16_t len = sbc_frame_length(&q);
    if (in_len < len) {
        return 0u;
    }
    if (params) {
        *params = q;
    }
    return len;
}

static inline int hist_at(const uint8_t cnt[23], int v)
{
    return (unsigned)(v + 7) < 23u ? (int)cnt[v + 7] : 0;
}

/* Allocates `bitpool` bits across `n` subbands (8 for mono/dual channel, 16 interleaved ch0/ch1 for stereo/joint).
 * Uses a count per bitneed value (-7..15) so each slice step is O(1) instead of scanning all subbands. */
static inline __attribute__((always_inline)) void alloc_bits_group(const int8_t *bn, int n, int bitpool, int max_bn,
                                                                   uint8_t *out)
{
    uint8_t cnt[23];
    memset(cnt, 0, sizeof(cnt));
    for (int i = 0; i < n; i++) {
        cnt[bn[i] + 7]++;
    }

    int bitcount   = 0;
    int slicecount = 0;
    int active     = 0; /* subbands with bitslice + 1 < bn < bitslice + 16 */
    int bitslice   = max_bn + 1;
    do {
        bitslice--;
        bitcount += slicecount;
        active += hist_at(cnt, bitslice + 2) - hist_at(cnt, bitslice + 16);
        slicecount = active + 2 * hist_at(cnt, bitslice + 1);
    } while (bitcount + slicecount < bitpool && bitslice > -32);

    if (bitcount + slicecount == bitpool) {
        bitcount += slicecount;
        bitslice--;
    }

    for (int i = 0; i < n; i++) {
        if (bn[i] < bitslice + 2) {
            out[i] = 0u;
        } else {
            int b = (int)bn[i] - bitslice;
            out[i] = (uint8_t)(b > 16 ? 16 : b);
        }
    }

    for (int i = 0; bitcount < bitpool && i < n; i++) {
        if (out[i] >= 2u && out[i] < 16u) {
            out[i]++;
            bitcount++;
        } else if (bn[i] == bitslice + 1 && bitpool > bitcount + 1) {
            out[i] = 2u;
            bitcount += 2;
        }
    }
    for (int i = 0; bitcount < bitpool && i < n; i++) {
        if (out[i] < 16u) {
            out[i]++;
            bitcount++;
        }
    }
}

/* A2DP Spec Appendix B 12.7.3 bit allocation; bitneed sits in [-5, 15] for all 4-bit scale factors. */
static SBC_HOT void sbc_calculate_bits(const sbc_params_t *p, const uint8_t sf[2][8], uint8_t bits[2][8])
{
    const int f_idx   = ((int)p->freq) & 3;
    const int bitpool = (int)p->bitpool;

    memset(bits, 0, sizeof(uint8_t) * 2u * 8u);

    if (p->mode == SBC_MODE_MONO || p->mode == SBC_MODE_DUAL_CHANNEL) {
        const int channels = (p->mode == SBC_MODE_MONO) ? 1 : 2;
        for (int ch = 0; ch < channels; ch++) {
            int8_t bn[8];
            int max_bn = 0;
            if (p->alloc == SBC_ALLOC_SNR) {
                for (int sb = 0; sb < 8; sb++) {
                    const int v = (int)sf[ch][sb];
                    bn[sb] = (int8_t)v;
                    if (v > max_bn) {
                        max_bn = v;
                    }
                }
            } else {
                for (int sb = 0; sb < 8; sb++) {
                    int v;
                    if (sf[ch][sb] == 0u) {
                        v = -5;
                    } else {
                        int loudness = (int)sf[ch][sb] - (int)kOffset8[f_idx][sb];
                        v = (loudness > 0) ? (loudness / 2) : loudness;
                    }
                    bn[sb] = (int8_t)v;
                    if (v > max_bn) {
                        max_bn = v;
                    }
                }
            }
            alloc_bits_group(bn, 8, bitpool, max_bn, bits[ch]);
        }
    } else {
        /* Interleave (ch=0, sb) and (ch=1, sb) to match A2DP's tie-breaking walk order. */
        int8_t  bn[16];
        uint8_t out[16];
        int max_bn = 0;
        if (p->alloc == SBC_ALLOC_SNR) {
            for (int sb = 0; sb < 8; sb++) {
                for (int ch = 0; ch < 2; ch++) {
                    const int v = (int)sf[ch][sb];
                    bn[sb * 2 + ch] = (int8_t)v;
                    if (v > max_bn) {
                        max_bn = v;
                    }
                }
            }
        } else {
            for (int sb = 0; sb < 8; sb++) {
                for (int ch = 0; ch < 2; ch++) {
                    int v;
                    if (sf[ch][sb] == 0u) {
                        v = -5;
                    } else {
                        int loudness = (int)sf[ch][sb] - (int)kOffset8[f_idx][sb];
                        v = (loudness > 0) ? (loudness / 2) : loudness;
                    }
                    bn[sb * 2 + ch] = (int8_t)v;
                    if (v > max_bn) {
                        max_bn = v;
                    }
                }
            }
        }
        alloc_bits_group(bn, 16, bitpool, max_bn, out);
        for (int sb = 0; sb < 8; sb++) {
            bits[0][sb] = out[sb * 2];
            bits[1][sb] = out[sb * 2 + 1];
        }
    }
}

/* 32-bit accumulator bit writer: writes whole bytes instead of bit by bit. */
typedef struct {
    uint8_t *p;
    uint8_t *end;
    uint32_t acc;
    int      n; /* valid bits held in low n bits of acc (0..7 between calls) */
} bit_writer_t;

static inline void bw_put(bit_writer_t *bw, uint32_t val, int nbits)
{
    bw->acc = (bw->acc << nbits) | val;
    bw->n += nbits;
    while (bw->n >= 8) {
        bw->n -= 8;
        if (bw->p < bw->end) {
            *bw->p++ = (uint8_t)(bw->acc >> bw->n);
        }
    }
}

static inline void bw_flush(bit_writer_t *bw)
{
    if (bw->n > 0 && bw->p < bw->end) {
        *bw->p++ = (uint8_t)(bw->acc << (8 - bw->n));
        bw->n = 0;
    }
    while (bw->p < bw->end) {
        *bw->p++ = 0u;
    }
}

/* Float prototype table: kept out of the integer encoder's path so the linker drops it when the float decoder
 * and float encoder are not linked. */
static const float kProto8Half[41] = {
     0.00000000e+00f,  1.56575398e-04f,  3.43256425e-04f,  5.54620202e-04f,
     8.23919506e-04f,  1.13992507e-03f,  1.47640169e-03f,  1.78371725e-03f,
     2.01182542e-03f,  2.10371989e-03f,  1.99454554e-03f,  1.61656283e-03f,
     9.02154502e-04f, -1.78805361e-04f, -1.64973098e-03f, -3.49717454e-03f,
     5.65949473e-03f,  8.02941163e-03f,  1.04584443e-02f,  1.27472335e-02f,
     1.46525263e-02f,  1.59045603e-02f,  1.62208471e-02f,  1.53184106e-02f,
     1.29371806e-02f,  8.85757540e-03f,  2.92408442e-03f, -4.91578024e-03f,
    -1.46404076e-02f, -2.61098752e-02f, -3.90751381e-02f, -5.31873032e-02f,
     6.79989431e-02f,  8.29847578e-02f,  9.75753918e-02f,  1.11196689e-01f,
     1.23264548e-01f,  1.33264415e-01f,  1.40753505e-01f,  1.45389847e-01f,
     1.46955068e-01f,
};

static float s_proto_c80[80];
static bool  s_proto_ready = false;

static void ensure_proto_table(void)
{
    if (s_proto_ready) {
        return;
    }
    for (int n = 0; n <= 40; n++) {
        s_proto_c80[n] = kProto8Half[n];
    }
    for (int n = 41; n < 80; n++) {
        int m_src = (80 - n) / 16;
        int m_dst = n / 16;
        float sign = (((m_src ^ m_dst) & 1) != 0) ? -1.0f : 1.0f;
        s_proto_c80[n] = sign * kProto8Half[80 - n];
    }
    s_proto_ready = true;
}

void sbc_enc_init(sbc_enc_t *enc, const sbc_params_t *params)
{
    if (!enc) {
        return;
    }
    memset(enc, 0, sizeof(*enc));
    if (params) {
        enc->params = *params;
    } else {
        enc->params.freq     = SBC_FREQ_44100;
        enc->params.blocks   = 16u;
        enc->params.mode     = SBC_MODE_JOINT_STEREO;
        enc->params.alloc    = SBC_ALLOC_LOUDNESS;
        enc->params.subbands = 8u;
        enc->params.bitpool  = 35u;
    }
    if (enc->params.blocks != 4u && enc->params.blocks != 8u &&
        enc->params.blocks != 12u && enc->params.blocks != 16u) {
        enc->params.blocks = 16u;
    }
    enc->params.subbands = 8u;
    bitpool_into_range(&enc->params);

#if !SBC_ENC_FIXED
    ensure_proto_table();
    for (int sb = 0; sb < 8; sb++) {
        for (int k = 0; k < 16; k++) {
            enc->ana_cos[sb][k] = (float)cos(((double)sb + 0.5) * ((double)k - 4.0) * (M_PI / 8.0));
        }
    }
#endif
}

#if SBC_ENC_FIXED
/* ==== Integer encoder (single-chip build, RV32IMC) ====
 *
 * Precomputed 80-tap analysis prototype C[0..79] in Q33 (round(C[n] * 2^33)):
 *   C[0..40] from A2DP Spec v1.3.2 Appendix B Table 12.2;
 *   C[41..79] = (-1)^(((80 - n) / 16) ^ (n / 16)) * C[80 - n].
 * Why Q33 instead of Q17 int16_t: Q17 prototype rounding (max 19262) adds ~1 sample of error at full scale,
 * which loses up to 0.67 dB on pure sines (100 Hz) and 2.76 dB near subband edges (3 kHz, bp=28), failing the
 * 0.05 dB SNR limit. Scaling C[n] to Q33 fits int32_t (max 0.147 * 2^33 = 1,262,334,422 < 2^31) and
 * mulh32(C_q33, x << 16) produces y[i] in exact Q17 with 0.0007-sample accuracy.
 * Worst-case window sum over i = 0..15 is at i = 8: sum |C[8 + 16*j]| = 0.17686,
 * giving |y[8]| <= 0.17686 * 32768 * 2^17 = 759,607,484 (0.354 * 2^31).
 */
static const int32_t SBC_RAM_TABLE kProto8Q33[80] = {
              0,     1344972,     2948550,     4764151,     7077415,     9791882,    12682194,    15322015,
       17281449,    18070816,    17133016,    13886169,     7749448,    -1535926,   -14171081,   -30040501,
       48614690,    68972121,    89837352,   109497902,   125864243,   136619133,   139336016,   131584145,
      111129535,    76085993,    25117694,   -42226231,  -125760144,  -224282120,  -335652880,  -456875456,
      584106474,   712833642,   838166233,   955172285,  1058834405,  1144732608,  1209063402,  1248889276,
     1262334422,  1248889276,  1209063402,  1144732608,  1058834405,   955172285,   838166233,   712833642,
     -584106474,  -456875456,  -335652880,  -224282120,  -125760144,   -42226231,    25117694,    76085993,
      111129535,   131584145,   139336016,   136619133,   125864243,   109497902,    89837352,    68972121,
      -48614690,   -30040501,   -14171081,    -1535926,     7749448,    13886169,    17133016,    18070816,
       17281449,    15322015,    12682194,     9791882,     7077415,     4764151,     2948550,     1344972,
};

/* DCT-III constants: C_k = cos(k * pi / 16), rounded to Q30 (or Q31 for C4). */
enum {
    DCT_C4_Q30   =  759250125, /* C4       * 2^30 */
    DCT_C4_Q31   = 1518500250, /* C4       * 2^31 */
    DCT_C6_Q30   =  410903207, /* C6       * 2^30 */
    DCT_C2M6_Q30 =  581104888, /* (C2-C6)  * 2^30 */
    DCT_C2P6_Q30 = 1402911301, /* (C2+C6)  * 2^30 */
    DCT_C7_Q30   =  209476638, /* C7       * 2^30 */
    DCT_C1M7_Q30 =  843633538, /* (C1-C7)  * 2^30 */
    DCT_C1P7_Q30 = 1262586814, /* (C1+C7)  * 2^30 */
    DCT_C5_Q30   =  596538995, /* C5       * 2^30 */
    DCT_C3M5_Q30 =  296244703, /* (C3-C5)  * 2^30 */
    DCT_C3P5_Q30 = 1489322693, /* (C3+C5)  * 2^30 */
};

static inline int32_t mulh32(int32_t a, int32_t b)
{
    return (int32_t)(((int64_t)a * (int64_t)b) >> 32);
}

static inline uint32_t mulhu32(uint32_t a, uint32_t b)
{
    return (uint32_t)(((uint64_t)a * (uint64_t)b) >> 32);
}

static inline uint32_t abs_u32(int32_t v)
{
    return v < 0 ? (uint32_t)0 - (uint32_t)v : (uint32_t)v;
}

/* 12-mul even/odd 8-point DCT-III on windowed y[0..15] in Q17 (y[12] unused). Output S[0..7] is in Q13.
 *
 * Worst-case headroom over all int16_t inputs (L1 norm of filter taps):
 *   max |y[i]|       <= 759,607,484   (0.354 * 2^31) at i = 8
 *   max |y[0]+y[8]|  <= 1,392,340,780 (0.648 * 2^31) before >> 1 to Q16
 *   max |t3 + t5|    <= 1,379,990,260 (0.643 * 2^31) in Q16
 *   max |da +- db|   <= 610,807,600   (0.284 * 2^31) in Q14
 *   max |S[sb]|      <= 1.5992 * 32768 * 2^13 = 429,274,011 (0.800 * 2^29 < 2^29)
 * No intermediate can overflow int32_t for any int16_t input.
 */
static SBC_HOT __attribute__((noinline)) void sbc_dct3_8(const int32_t y[16], int32_t out[8])
{
    const int32_t t0 = y[4] >> 3;            /* Q14 */
    const int32_t t1 = (y[3]  + y[5])  >> 1; /* Q16 */
    const int32_t t2 = (y[2]  + y[6])  >> 1; /* Q16 */
    const int32_t t3 = (y[1]  + y[7])  >> 1; /* Q16 */
    const int32_t t4 = (y[0]  + y[8])  >> 1; /* Q16 */
    const int32_t t5 = (y[9]  - y[15]) >> 1; /* Q16 */
    const int32_t t6 = (y[10] - y[14]) >> 1; /* Q16 */
    const int32_t t7 = (y[11] - y[13]) >> 1; /* Q16 */

    /* Even part (4 mulh): Q16 * Q30 >> 32 -> Q14, then >> 1 to Q13 */
    const int32_t t4c4 = mulh32(t4, DCT_C4_Q30);
    const int32_t e0   = t0 + t4c4;
    const int32_t e1   = t0 - t4c4;
    const int32_t z26  = mulh32(t2 + t6, DCT_C6_Q30);
    const int32_t u2   = mulh32(t2, DCT_C2M6_Q30) + z26;
    const int32_t u6   = z26 - mulh32(t6, DCT_C2P6_Q30);
    const int32_t E0   = (e0 + u2) >> 1;
    const int32_t E3   = (e0 - u2) >> 1;
    const int32_t E1   = (e1 + u6) >> 1;
    const int32_t E2   = (e1 - u6) >> 1;

    /* Odd part (8 mulh): r1, r7, r3, r5 in Q14; O0..O3 in Q13 */
    const int32_t z17 = mulh32(t1 + t7, DCT_C7_Q30);
    const int32_t r1  = mulh32(t1, DCT_C1M7_Q30) + z17;
    const int32_t r7  = z17 - mulh32(t7, DCT_C1P7_Q30);
    const int32_t z35 = mulh32(t3 + t5, DCT_C5_Q30);
    const int32_t r3  = mulh32(t3, DCT_C3M5_Q30) + z35;
    const int32_t r5  = z35 - mulh32(t5, DCT_C3P5_Q30);
    const int32_t O0  = (r1 + r3) >> 1;
    const int32_t O3  = (r7 - r5) >> 1;
    const int32_t da  = r1 - r3;
    const int32_t db  = r7 + r5;
    const int32_t O1  = mulh32(da + db, DCT_C4_Q31);
    const int32_t O2  = mulh32(da - db, DCT_C4_Q31);

    out[0] = E0 + O0;
    out[1] = E1 + O1;
    out[2] = E2 + O2;
    out[3] = E3 + O3;
    out[4] = E3 - O3;
    out[5] = E2 - O2;
    out[6] = E1 - O1;
    out[7] = E0 - O0;
}

/* The five products of one window output; X(k) is history sample k scaled by 2^16. */
#define WINDOW(i, X)                                                                                               \
    (mulh32(kProto8Q33[i], X(i)) + mulh32(kProto8Q33[(i) + 16], X((i) + 16)) + mulh32(kProto8Q33[(i) + 32], X((i) + 32)) + \
     mulh32(kProto8Q33[(i) + 48], X((i) + 48)) + mulh32(kProto8Q33[(i) + 64], X((i) + 64)))
#define ONE(k) ((int32_t)((uint32_t)(int32_t)x[k] << 16))
#define MIX(k) ((int32_t)((uint32_t)((int32_t)x0[k] + (int32_t)x1[k]) << 15))

/* y[12] is left out: its cosine, cos((2 sb + 1) (12 - 4) pi / 16), is 0 for every subband. */
static SBC_HOT void sbc_analyze_8(const int16_t *x, int32_t out[8])
{
    int32_t y[16];
    for (int i = 0; i < 16; i += (i == 11) ? 2 : 1) {
        y[i] = WINDOW(i, ONE);
    }
    sbc_dct3_8(y, out);
}

/* Two channels mixed to one: with both histories kept, (L + R) << 15 keeps the half bit that (L + R) / 2 drops. */
static SBC_HOT void sbc_analyze_8_mix(const int16_t *x0, const int16_t *x1, int32_t out[8])
{
    int32_t y[16];
    for (int i = 0; i < 16; i += (i == 11) ? 2 : 1) {
        y[i] = WINDOW(i, MIX);
    }
    sbc_dct3_8(y, out);
}

/* sf = max(0, bit_length(or_abs_q13) - 14), capped at 15.
 * 4-step binary search avoids a libgcc __clzsi2 call on RV32IMC (no clz instruction). */
static inline uint8_t calc_scale_factor_q13(uint32_t or_abs_q13)
{
    uint32_t v = or_abs_q13 >> 14;
    if (v == 0u) {
        return 0u;
    }
    if (v >= (1u << 14)) {
        return 15u;
    }
    uint32_t sf = 1u;
    if (v >= (1u << 8)) { v >>= 8; sf += 8u; }
    if (v >= (1u << 4)) { v >>= 4; sf += 4u; }
    if (v >= (1u << 2)) { v >>= 2; sf += 2u; }
    if (v >= (1u << 1)) { sf += 1u; }
    return (uint8_t)sf;
}

/* Steps 2 to 5 of the encoder on subband samples in Q13 sample units (|S| < 2^29): joint stereo, scale factors,
 * bit allocation, header and quantised samples. Inlined into both callers, so that neither needs more stack than
 * the encoder did as one function. */
static inline __attribute__((always_inline)) size_t encode_subbands(const sbc_params_t *p, int32_t sb_sample[16][2][8],
                                                                    uint8_t *out_buf, uint16_t frame_len)
{
    const int n_blocks = (int)p->blocks;
    const int n_ch     = (p->mode == SBC_MODE_MONO) ? 1 : 2;

    /* 2. Joint stereo and scale factors (bitwise OR has the same highest set bit as max) */
    uint8_t join_byte = 0u;
    uint8_t sf[2][8];
    memset(sf, 0, sizeof(sf));
    if (p->mode == SBC_MODE_JOINT_STEREO) {
        for (int sb = 0; sb < 7; sb++) { /* sb = 7 is never joined */
            uint32_t or_l = 0u, or_r = 0u, or_m = 0u, or_s = 0u;
            for (int blk = 0; blk < n_blocks; blk++) {
                const int32_t l = sb_sample[blk][0][sb];
                const int32_t r = sb_sample[blk][1][sb];
                or_l |= abs_u32(l);
                or_r |= abs_u32(r);
                or_m |= abs_u32((l + r) >> 1);
                or_s |= abs_u32((l - r) >> 1);
            }
            const uint8_t sf_l = calc_scale_factor_q13(or_l);
            const uint8_t sf_r = calc_scale_factor_q13(or_r);
            const uint8_t sf_m = calc_scale_factor_q13(or_m);
            const uint8_t sf_s = calc_scale_factor_q13(or_s);
            if ((uint16_t)sf_m + (uint16_t)sf_s < (uint16_t)sf_l + (uint16_t)sf_r) {
                join_byte |= (uint8_t)(1u << (7 - sb));
                sf[0][sb] = sf_m;
                sf[1][sb] = sf_s;
                for (int blk = 0; blk < n_blocks; blk++) {
                    const int32_t l = sb_sample[blk][0][sb];
                    const int32_t r = sb_sample[blk][1][sb];
                    sb_sample[blk][0][sb] = (l + r) >> 1;
                    sb_sample[blk][1][sb] = (l - r) >> 1;
                }
            } else {
                sf[0][sb] = sf_l;
                sf[1][sb] = sf_r;
            }
        }
        uint32_t or_l = 0u, or_r = 0u;
        for (int blk = 0; blk < n_blocks; blk++) {
            or_l |= abs_u32(sb_sample[blk][0][7]);
            or_r |= abs_u32(sb_sample[blk][1][7]);
        }
        sf[0][7] = calc_scale_factor_q13(or_l);
        sf[1][7] = calc_scale_factor_q13(or_r);
    } else {
        for (int ch = 0; ch < n_ch; ch++) {
            for (int sb = 0; sb < 8; sb++) {
                uint32_t or_a = 0u;
                for (int blk = 0; blk < n_blocks; blk++) {
                    or_a |= abs_u32(sb_sample[blk][ch][sb]);
                }
                sf[ch][sb] = calc_scale_factor_q13(or_a);
            }
        }
    }

    /* 3. Bit allocation */
    uint8_t bits[2][8];
    sbc_calculate_bits(p, sf, bits);

    /* 4. Header, join flags, scale factors, CRC-8 */
    uint8_t blk_code = (uint8_t)((p->blocks / 4u) - 1u) & 0x03u;
    out_buf[0] = SBC_SYNCWORD;
    out_buf[1] = (uint8_t)((((unsigned)p->freq & 0x03u) << 6) |
                           ((unsigned)blk_code << 4) |
                           (((unsigned)p->mode & 0x03u) << 2) |
                           (((unsigned)p->alloc & 0x01u) << 1) |
                           0x01u);
    out_buf[2] = p->bitpool;
    size_t pos = 4u;
    if (p->mode == SBC_MODE_JOINT_STEREO) {
        out_buf[pos++] = join_byte;
    }
    for (int ch = 0; ch < n_ch; ch++) {
        for (int sb = 0; sb < 8; sb += 2) {
            out_buf[pos++] = (uint8_t)(((unsigned)sf[ch][sb] << 4) | ((unsigned)sf[ch][sb + 1] & 0x0Fu));
        }
    }
    out_buf[3] = sbc_header_crc(out_buf, pos);

    /* 5. Quantise and pack: precompute level and shift for active subbands (skip bits == 0).
     * For sf < 15, |S| < 2^(sf+14) so u = S + 2^(sf+14) shifted left by (17 - sf) equals
     * ((uint32_t)S << (17 - sf)) + 0x80000000u and mulhu(..., levels) is exact in 0..levels-1.
     * Only sf == 15 can have |S| >= 2^29, so clamp that rare case before the hot loop. */
    uint16_t q_levels[16];
    uint8_t  q_shift[16];
    uint8_t  q_bits[16];
    uint8_t  q_idx[16];
    int n_active = 0;
    for (int ch = 0; ch < n_ch; ch++) {
        for (int sb = 0; sb < 8; sb++) {
            const uint8_t b = bits[ch][sb];
            if (b == 0u) {
                continue;
            }
            if (sf[ch][sb] == 15u) {
                const int32_t lo = -(1 << 29);
                const int32_t hi = (1 << 29) - 1;
                for (int blk = 0; blk < n_blocks; blk++) {
                    int32_t v = sb_sample[blk][ch][sb];
                    if (v < lo) {
                        sb_sample[blk][ch][sb] = lo;
                    } else if (v > hi) {
                        sb_sample[blk][ch][sb] = hi;
                    }
                }
            }
            q_levels[n_active] = (uint16_t)((1u << b) - 1u);
            q_shift[n_active]  = (uint8_t)(17u - sf[ch][sb]);
            q_bits[n_active]   = b;
            q_idx[n_active]    = (uint8_t)((ch << 3) | sb);
            n_active++;
        }
    }

    bit_writer_t bw = {
        .p   = &out_buf[pos],
        .end = &out_buf[frame_len],
        .acc = 0u,
        .n   = 0,
    };
    for (int blk = 0; blk < n_blocks; blk++) {
        for (int i = 0; i < n_active; i++) {
            const uint8_t  idx  = q_idx[i];
            const int32_t  s    = sb_sample[blk][idx >> 3][idx & 7u];
            const uint32_t u_sh = ((uint32_t)s << q_shift[i]) + 0x80000000u;
            const uint32_t q    = mulhu32(u_sh, (uint32_t)q_levels[i]);
            bw_put(&bw, q, (int)q_bits[i]);
        }
    }
    bw_flush(&bw);
    return frame_len;
}

SBC_HOT size_t sbc_encode_frame(sbc_enc_t *enc, const int16_t *pcm, int pcm_channels,
                                uint8_t *out_buf, size_t out_cap)
{
    if (!enc || !pcm || !out_buf || pcm_channels < 1) {
        return 0u;
    }

    bitpool_into_range(&enc->params); /* local change: the caller changes it from frame to frame */
    const sbc_params_t *p = &enc->params;
    const int n_blocks = (int)p->blocks;
    if (n_blocks < 1 || n_blocks > 16) {
        return 0u;
    }
    const uint16_t frame_len = sbc_frame_length(p);
    if (out_cap < frame_len) {
        return 0u;
    }

    const int n_samples = n_blocks * 8;
    const int n_ch      = (p->mode == SBC_MODE_MONO) ? 1 : 2;
    int32_t sb_sample[16][2][8];

    /* A frame whose two channels are identical (a mono source on a stereo stream) is analysed once and its
     * subband samples copied: the second channel's filter state then equals the first's, and is copied from it
     * when the channels next differ. */
    bool same = (pcm_channels == 2 && n_ch == 2);
    for (int i = 0; same && i < n_samples; i++) {
        same = (pcm[i * 2] == pcm[i * 2 + 1]);
    }
    if (!same && enc->x1_from_x0) {
        memcpy(enc->x[1], enc->x[0], 72u * sizeof(int16_t));
        enc->x1_from_x0 = false;
    }
    /* 1. Move the 72 newest history samples once per frame, write this frame reversed below them, then analyse. */
    if (pcm_channels == 1) {
        for (int ch = 0; ch < n_ch; ch++) {
            int16_t *x = enc->x[ch];
            memmove(&x[n_samples], &x[0], 72u * sizeof(int16_t));
            for (int i = 0; i < n_samples; i++) {
                x[n_samples - 1 - i] = pcm[i];
            }
            for (int blk = 0; blk < n_blocks; blk++) {
                sbc_analyze_8(&x[(n_blocks - 1 - blk) * 8], sb_sample[blk][ch]);
            }
        }
    } else if (n_ch == 1) {
        /* Stereo-to-mono mix: keep L in x[0] and R in x[1] so (L + R) << 15 retains the exact half bit. */
        int16_t *x0 = enc->x[0];
        int16_t *x1 = enc->x[1];
        memmove(&x0[n_samples], &x0[0], 72u * sizeof(int16_t));
        memmove(&x1[n_samples], &x1[0], 72u * sizeof(int16_t));
        for (int i = 0; i < n_samples; i++) {
            x0[n_samples - 1 - i] = pcm[i * 2];
            x1[n_samples - 1 - i] = pcm[i * 2 + 1];
        }
        for (int blk = 0; blk < n_blocks; blk++) {
            const int off = (n_blocks - 1 - blk) * 8;
            sbc_analyze_8_mix(&x0[off], &x1[off], sb_sample[blk][0]);
        }
    } else if (same) {
        int16_t *x0 = enc->x[0];
        memmove(&x0[n_samples], &x0[0], 72u * sizeof(int16_t));
        for (int i = 0; i < n_samples; i++) {
            x0[n_samples - 1 - i] = pcm[i * 2];
        }
        for (int blk = 0; blk < n_blocks; blk++) {
            sbc_analyze_8(&x0[(n_blocks - 1 - blk) * 8], sb_sample[blk][0]);
            memcpy(sb_sample[blk][1], sb_sample[blk][0], sizeof(sb_sample[blk][0]));
        }
        enc->x1_from_x0 = true;
    } else {
        int16_t *x0 = enc->x[0];
        int16_t *x1 = enc->x[1];
        memmove(&x0[n_samples], &x0[0], 72u * sizeof(int16_t));
        memmove(&x1[n_samples], &x1[0], 72u * sizeof(int16_t));
        for (int i = 0; i < n_samples; i++) {
            x0[n_samples - 1 - i] = pcm[i * 2];
            x1[n_samples - 1 - i] = pcm[i * 2 + 1];
        }
        for (int blk = 0; blk < n_blocks; blk++) {
            const int off = (n_blocks - 1 - blk) * 8;
            sbc_analyze_8(&x0[off], sb_sample[blk][0]);
            sbc_analyze_8(&x1[off], sb_sample[blk][1]);
        }
    }

    return encode_subbands(p, sb_sample, out_buf, frame_len);
}

size_t sbc_encode_silence(sbc_enc_t *enc, uint8_t *out_buf, size_t out_cap)
{
    static const int16_t none[128 * 2];
    int16_t    heard[2][72];
    const bool x1_from_x0 = enc->x1_from_x0;
    for (int ch = 0; ch < 2; ch++) {
        memcpy(heard[ch], enc->x[ch], sizeof(heard[ch]));
        memset(enc->x[ch], 0, sizeof(heard[ch]));
    }
    enc->x1_from_x0  = false;
    const size_t len = sbc_encode_frame(enc, none, 2, out_buf, out_cap);
    memcpy(enc->x[0], heard[0], sizeof(heard[0]));
    memcpy(enc->x[1], heard[1], sizeof(heard[1]));
    enc->x1_from_x0 = x1_from_x0;
    return len;
}

/* Reads bits MSB first, a byte at a time: the stored frames are read once per frame sent, so this is on the stream's
 * path (the reference decoder's bit-by-bit reader is not). */
typedef struct {
    const uint8_t *p;
    const uint8_t *end;
    uint32_t       acc;
    int            n;
} bit_in_t;

static inline uint32_t bit_in_get(bit_in_t *b, int nbits) /* 1..16 bits */
{
    while (b->n < nbits) {
        b->acc = (b->acc << 8) | (b->p < b->end ? *b->p++ : 0u);
        b->n += 8;
    }
    b->n -= nbits;
    return (b->acc >> b->n) & ((1u << nbits) - 1u);
}

/* The largest subband sample the encoder takes: its scale factors stop at 15, i.e. |S| < 2^(15 + 14). */
static inline int32_t sat_q13(int64_t v)
{
    const int64_t lim = ((int64_t)1 << 29) - 1;
    return (int32_t)(v > lim ? lim : (v < -lim ? -lim : v));
}

SBC_HOT size_t sbc_transcode_frame(sbc_enc_t *enc, const uint8_t *in, size_t in_len, int32_t gain_q15,
                                   uint8_t *out_buf, size_t out_cap)
{
    if (!enc || !in || !out_buf) {
        return 0u;
    }
    bitpool_into_range(&enc->params); /* local change: the caller changes it from frame to frame */
    const sbc_params_t *p = &enc->params;
    const uint16_t frame_len = sbc_frame_length(p);
    sbc_params_t src;
    const uint16_t src_len = sbc_parse_header(in, in_len, &src);
    if (src_len == 0u || out_cap < frame_len || src.freq != p->freq || src.blocks != p->blocks || p->subbands != 8u) {
        return 0u;
    }

    const int n_blocks = (int)src.blocks;
    const int src_ch   = (src.mode == SBC_MODE_MONO) ? 1 : 2;
    const int out_ch   = (p->mode == SBC_MODE_MONO) ? 1 : 2;
    int32_t sb_sample[16][2][8];
    {
        /* Header, join flags and scale factors, checked against the frame's CRC as the reference decoder does. */
        size_t pos = 4u;
        uint8_t join_byte = 0u;
        if (src.mode == SBC_MODE_JOINT_STEREO) {
            join_byte = in[pos++];
        }
        uint8_t sf[2][8];
        memset(sf, 0, sizeof(sf));
        for (int ch = 0; ch < src_ch; ch++) {
            for (int sb = 0; sb < 8; sb += 2) {
                const uint8_t b = in[pos++];
                sf[ch][sb]     = (uint8_t)(b >> 4);
                sf[ch][sb + 1] = (uint8_t)(b & 0x0Fu);
            }
        }
        if (sbc_header_crc(in, pos) != in[3]) {
            return 0u;
        }
        uint8_t bits[2][8];
        sbc_calculate_bits(&src, sf, bits);

        /* S = 2^(sf + 1) * ((2q + 1) / levels - 1) samples (A2DP Appendix B 12.6.2), here in Q13 and with one 32-bit
         * reciprocal per subband instead of a division per sample: |n| <= levels + 1, so n * 2^31 / levels needs
         * 64 bits and |S| < 2^(sf + 15). */
        uint32_t recip[2][8];
        for (int ch = 0; ch < src_ch; ch++) {
            for (int sb = 0; sb < 8; sb++) {
                recip[ch][sb] = bits[ch][sb] > 0u ? (uint32_t)((1u << 31) / ((1u << bits[ch][sb]) - 1u)) : 0u;
            }
        }
        bit_in_t bi = { .p = &in[pos], .end = &in[src_len], .acc = 0u, .n = 0 };
        for (int blk = 0; blk < n_blocks; blk++) {
            for (int ch = 0; ch < src_ch; ch++) {
                for (int sb = 0; sb < 8; sb++) {
                    const int b = (int)bits[ch][sb];
                    if (b <= 0) {
                        sb_sample[blk][ch][sb] = 0;
                        continue;
                    }
                    const int32_t n = (int32_t)(bit_in_get(&bi, b) * 2u + 1u) - (int32_t)((1u << b) - 1u);
                    sb_sample[blk][ch][sb] = (int32_t)(((int64_t)n * (int64_t)recip[ch][sb]) >> (17 - (int)sf[ch][sb]));
                }
            }
            if (src.mode == SBC_MODE_JOINT_STEREO) {
                for (int sb = 0; sb < 7; sb++) {
                    if (join_byte & (uint8_t)(1u << (7 - sb))) {
                        const int64_t m = sb_sample[blk][0][sb];
                        const int64_t d = sb_sample[blk][1][sb];
                        sb_sample[blk][0][sb] = sat_q13(m + d);
                        sb_sample[blk][1][sb] = sat_q13(m - d);
                    }
                }
            }
        }
    }

    /* Volume (the filterbank is linear: scaling its output is scaling the sound), then the stream's channels. */
    for (int blk = 0; blk < n_blocks; blk++) {
        for (int sb = 0; sb < 8; sb++) {
            int64_t l = sb_sample[blk][0][sb];
            int64_t r = src_ch == 2 ? sb_sample[blk][1][sb] : l;
            if (gain_q15 < 32767) {
                l = (l * gain_q15) >> 15;
                r = (r * gain_q15) >> 15;
            }
            if (out_ch == 1) {
                sb_sample[blk][0][sb] = sat_q13((l + r) / 2);
            } else {
                sb_sample[blk][0][sb] = sat_q13(l);
                sb_sample[blk][1][sb] = sat_q13(r);
            }
        }
    }
    return encode_subbands(p, sb_sample, out_buf, frame_len);
}

#else /* !SBC_ENC_FIXED: upstream float encoder */

static uint8_t calc_scale_factor(float max_abs)
{
    /* Find smallest sf in 0..15 such that max_abs < 2^(sf + 1). */
    uint8_t sf = 0u;
    float thr = 2.0f;
    while (sf < 15u && max_abs >= thr) {
        thr *= 2.0f;
        sf++;
    }
    return sf;
}

size_t sbc_encode_frame(sbc_enc_t *enc, const int16_t *pcm, int pcm_channels,
                        uint8_t *out_buf, size_t out_cap)
{
    if (!enc || !pcm || !out_buf || pcm_channels < 1) {
        return 0u;
    }
    ensure_proto_table();

    bitpool_into_range(&enc->params); /* local change: the caller changes it from frame to frame */
    const sbc_params_t *p = &enc->params;
    const uint16_t frame_len = sbc_frame_length(p);
    if (out_cap < frame_len) {
        return 0u;
    }

    const int n_blocks = (int)p->blocks;
    const int n_ch     = (p->mode == SBC_MODE_MONO) ? 1 : 2;
    float sb_sample[16][2][8];

    /* 1. Polyphase Analysis Filterbank (A2DP Appendix B 12.6.1) */
    for (int blk = 0; blk < n_blocks; blk++) {
        for (int ch = 0; ch < n_ch; ch++) {
            float *x = enc->x[ch];
            memmove(&x[8], &x[0], 72u * sizeof(float));
            for (int k = 0; k < 8; k++) {
                int sample_idx = blk * 8 + k;
                float s = 0.0f;
                if (pcm_channels == 1) {
                    s = (float)pcm[sample_idx];
                } else if (n_ch == 1) {
                    s = 0.5f * ((float)pcm[sample_idx * 2] + (float)pcm[sample_idx * 2 + 1]);
                } else {
                    s = (float)pcm[sample_idx * 2 + ch];
                }
                x[7 - k] = s;
            }

            float y[16];
            for (int i = 0; i < 16; i++) {
                y[i] = s_proto_c80[i]      * x[i]      +
                       s_proto_c80[i + 16] * x[i + 16] +
                       s_proto_c80[i + 32] * x[i + 32] +
                       s_proto_c80[i + 48] * x[i + 48] +
                       s_proto_c80[i + 64] * x[i + 64];
            }

            for (int sb = 0; sb < 8; sb++) {
                const float *cm = enc->ana_cos[sb];
                float acc = 0.0f;
                for (int k = 0; k < 16; k++) {
                    acc += cm[k] * y[k];
                }
                sb_sample[blk][ch][sb] = acc;
            }
        }
    }

    /* 2. Joint Stereo Coupling & Scale Factors (A2DP Appendix B 12.7.1 & 12.7.2) */
    uint8_t join_byte = 0u;
    uint8_t sf[2][8];
    memset(sf, 0, sizeof(sf));

    if (p->mode == SBC_MODE_JOINT_STEREO) {
        for (int sb = 0; sb < 7; sb++) { /* sb=7 MUST never be joined */
            float max_l = 0.0f, max_r = 0.0f, max_m = 0.0f, max_s = 0.0f;
            for (int blk = 0; blk < n_blocks; blk++) {
                float l = sb_sample[blk][0][sb];
                float r = sb_sample[blk][1][sb];
                float al = fabsf(l);
                float ar = fabsf(r);
                float am = fabsf(0.5f * (l + r));
                float as = fabsf(0.5f * (l - r));
                if (al > max_l) max_l = al;
                if (ar > max_r) max_r = ar;
                if (am > max_m) max_m = am;
                if (as > max_s) max_s = as;
            }
            uint8_t sf_l = calc_scale_factor(max_l);
            uint8_t sf_r = calc_scale_factor(max_r);
            uint8_t sf_m = calc_scale_factor(max_m);
            uint8_t sf_s = calc_scale_factor(max_s);
            if ((uint16_t)sf_m + (uint16_t)sf_s < (uint16_t)sf_l + (uint16_t)sf_r) {
                join_byte |= (uint8_t)(1u << (7 - sb));
                sf[0][sb] = sf_m;
                sf[1][sb] = sf_s;
                for (int blk = 0; blk < n_blocks; blk++) {
                    float l = sb_sample[blk][0][sb];
                    float r = sb_sample[blk][1][sb];
                    sb_sample[blk][0][sb] = 0.5f * (l + r);
                    sb_sample[blk][1][sb] = 0.5f * (l - r);
                }
            } else {
                sf[0][sb] = sf_l;
                sf[1][sb] = sf_r;
            }
        }
        /* Top subband sb = 7 is always uncoupled */
        float max_l = 0.0f, max_r = 0.0f;
        for (int blk = 0; blk < n_blocks; blk++) {
            float al = fabsf(sb_sample[blk][0][7]);
            float ar = fabsf(sb_sample[blk][1][7]);
            if (al > max_l) max_l = al;
            if (ar > max_r) max_r = ar;
        }
        sf[0][7] = calc_scale_factor(max_l);
        sf[1][7] = calc_scale_factor(max_r);
    } else {
        for (int ch = 0; ch < n_ch; ch++) {
            for (int sb = 0; sb < 8; sb++) {
                float mx = 0.0f;
                for (int blk = 0; blk < n_blocks; blk++) {
                    float a = fabsf(sb_sample[blk][ch][sb]);
                    if (a > mx) mx = a;
                }
                sf[ch][sb] = calc_scale_factor(mx);
            }
        }
    }

    /* 3. Bit Allocation (A2DP Appendix B 12.7.3) */
    uint8_t bits[2][8];
    sbc_calculate_bits(p, sf, bits);

    /* 4. Pack Header, Join Flags, Scale Factors, and CRC-8 (A2DP Appendix B 12.5) */
    uint8_t blk_code = (uint8_t)((p->blocks / 4u) - 1u) & 0x03u;
    out_buf[0] = SBC_SYNCWORD;
    out_buf[1] = (uint8_t)((((unsigned)p->freq & 0x03u) << 6) |
                           ((unsigned)blk_code << 4) |
                           (((unsigned)p->mode & 0x03u) << 2) |
                           (((unsigned)p->alloc & 0x01u) << 1) |
                           0x01u); /* subbands = 8 */
    out_buf[2] = p->bitpool;

    size_t pos = 4u;
    if (p->mode == SBC_MODE_JOINT_STEREO) {
        out_buf[pos++] = join_byte;
    }

    for (int ch = 0; ch < n_ch; ch++) {
        for (int sb = 0; sb < 8; sb += 2) {
            out_buf[pos++] = (uint8_t)(((unsigned)sf[ch][sb] << 4) | ((unsigned)sf[ch][sb + 1] & 0x0Fu));
        }
    }
    out_buf[3] = sbc_header_crc(out_buf, pos);

    /* 5. Quantize & Bit-Pack Subband Samples (A2DP Appendix B 12.7.4) */
    bit_writer_t bw = {
        .p   = &out_buf[pos],
        .end = &out_buf[frame_len],
        .acc = 0u,
        .n   = 0,
    };

    for (int blk = 0; blk < n_blocks; blk++) {
        for (int ch = 0; ch < n_ch; ch++) {
            for (int sb = 0; sb < 8; sb++) {
                int b = (int)bits[ch][sb];
                if (b <= 0) {
                    continue;
                }
                uint32_t levels = (1u << b) - 1u;
                float inv_scale = 1.0f / (float)(1u << (sf[ch][sb] + 1u));
                float norm = (sb_sample[blk][ch][sb] * inv_scale + 1.0f) * 0.5f * (float)levels;
                int32_t q = (norm <= 0.0f) ? 0 : (int32_t)norm;
                if ((uint32_t)q >= levels) {
                    q = (int32_t)(levels - 1u);
                }
                bw_put(&bw, (uint32_t)q, b);
            }
        }
    }
    bw_flush(&bw);
    return frame_len;
}

#endif /* SBC_ENC_FIXED */

/* ==== Reference Synthesis Decoder (A2DP Appendix B 12.8) ==== */
void sbc_dec_init(sbc_dec_t *dec)
{
    if (!dec) {
        return;
    }
    ensure_proto_table();
    memset(dec, 0, sizeof(*dec));
    for (int k = 0; k < 16; k++) {
        for (int sb = 0; sb < 8; sb++) {
            dec->syn_cos[k][sb] = (float)cos(((double)sb + 0.5) * ((double)k + 4.0) * (M_PI / 8.0));
        }
    }
}

typedef struct {
    const uint8_t *buf;
    size_t         len;
    size_t         byte_pos;
    uint8_t        bit_used;
} bit_reader_t;

static uint32_t br_get(bit_reader_t *br, int nbits)
{
    uint32_t val = 0u;
    for (int i = 0; i < nbits; i++) {
        val <<= 1;
        if (br->byte_pos < br->len) {
            uint8_t bit = (uint8_t)((br->buf[br->byte_pos] >> (7u - br->bit_used)) & 1u);
            val |= bit;
            br->bit_used++;
            if (br->bit_used == 8u) {
                br->bit_used = 0u;
                br->byte_pos++;
            }
        }
    }
    return val;
}

size_t sbc_decode_frame(sbc_dec_t *dec, const uint8_t *in_buf, size_t in_len,
                        int16_t *out_pcm_stereo, size_t max_frames, sbc_params_t *out_params)
{
    if (!dec || !in_buf || in_len < 4u || in_buf[0] != SBC_SYNCWORD) {
        return 0u;
    }
    ensure_proto_table();

    /* Only 8-subband frames supported in this decoder */
    if ((in_buf[1] & 0x01u) == 0u) {
        return 0u;
    }

    sbc_params_t p;
    p.freq     = (sbc_freq_t)((in_buf[1] >> 6) & 0x03u);
    p.blocks   = (uint8_t)((((in_buf[1] >> 4) & 0x03u) + 1u) * 4u);
    p.mode     = (sbc_mode_t)((in_buf[1] >> 2) & 0x03u);
    p.alloc    = (sbc_alloc_t)((in_buf[1] >> 1) & 0x01u);
    p.subbands = 8u;
    p.bitpool  = in_buf[2];

    uint16_t flen = sbc_frame_length(&p);
    if (in_len < flen || (out_pcm_stereo && max_frames < (size_t)p.blocks * 8u)) {
        return 0u;
    }

    const int n_ch = (p.mode == SBC_MODE_MONO) ? 1 : 2;
    size_t pos = 4u;
    uint8_t join_byte = 0u;
    if (p.mode == SBC_MODE_JOINT_STEREO) {
        join_byte = in_buf[pos++];
    }

    uint8_t sf[2][8];
    memset(sf, 0, sizeof(sf));
    for (int ch = 0; ch < n_ch; ch++) {
        for (int sb = 0; sb < 8; sb += 2) {
            uint8_t b = in_buf[pos++];
            sf[ch][sb]     = (uint8_t)((b >> 4) & 0x0Fu);
            sf[ch][sb + 1] = (uint8_t)(b & 0x0Fu);
        }
    }

    if (sbc_header_crc(in_buf, pos) != in_buf[3]) {
        return 0u; /* CRC mismatch */
    }

    uint8_t bits[2][8];
    sbc_calculate_bits(&p, sf, bits);

    bit_reader_t br = {
        .buf      = in_buf,
        .len      = flen,
        .byte_pos = pos,
        .bit_used = 0u,
    };

    float sb_sample[16][2][8];
    memset(sb_sample, 0, sizeof(sb_sample));

    for (int blk = 0; blk < (int)p.blocks; blk++) {
        for (int ch = 0; ch < n_ch; ch++) {
            for (int sb = 0; sb < 8; sb++) {
                int b = (int)bits[ch][sb];
                if (b <= 0) {
                    sb_sample[blk][ch][sb] = 0.0f;
                } else {
                    uint32_t q = br_get(&br, b);
                    uint32_t levels = (1u << b) - 1u;
                    float scale = (float)(1u << (sf[ch][sb] + 1u));
                    sb_sample[blk][ch][sb] = scale * (((float)(q * 2u + 1u) / (float)levels) - 1.0f);
                }
            }
        }
        if (p.mode == SBC_MODE_JOINT_STEREO) {
            for (int sb = 0; sb < 7; sb++) {
                if (join_byte & (uint8_t)(1u << (7 - sb))) {
                    float m = sb_sample[blk][0][sb];
                    float s = sb_sample[blk][1][sb];
                    sb_sample[blk][0][sb] = m + s;
                    sb_sample[blk][1][sb] = m - s;
                }
            }
        }
    }

    if (out_pcm_stereo) {
        for (int blk = 0; blk < (int)p.blocks; blk++) {
            int16_t ch_out[2][8];
            for (int ch = 0; ch < n_ch; ch++) {
                float *v = dec->syn_v[ch];
                memmove(&v[16], &v[0], 144u * sizeof(float));
                for (int k = 0; k < 16; k++) {
                    float acc = 0.0f;
                    for (int sb = 0; sb < 8; sb++) {
                        acc += dec->syn_cos[k][sb] * sb_sample[blk][ch][sb];
                    }
                    v[k] = acc;
                }
                float u[80];
                for (int i = 0; i < 5; i++) {
                    memcpy(&u[i * 16],     &v[i * 32],      8u * sizeof(float));
                    memcpy(&u[i * 16 + 8], &v[i * 32 + 24], 8u * sizeof(float));
                }
                float w[80];
                for (int i = 0; i < 80; i++) {
                    /* Synthesis D[i] = -8 * C[i] (A2DP Appendix B Table 12.3) */
                    w[i] = (-8.0f * s_proto_c80[i]) * u[i];
                }
                for (int j = 0; j < 8; j++) {
                    float s = 0.0f;
                    for (int m = 0; m < 10; m++) {
                        s += w[j + 8 * m];
                    }
                    if (s > 32767.0f) s = 32767.0f;
                    if (s < -32768.0f) s = -32768.0f;
                    ch_out[ch][j] = (int16_t)lrintf(s);
                }
            }
            for (int j = 0; j < 8; j++) {
                size_t idx = ((size_t)blk * 8u + (size_t)j) * 2u;
                out_pcm_stereo[idx]     = ch_out[0][j];
                out_pcm_stereo[idx + 1] = (n_ch == 2) ? ch_out[1][j] : ch_out[0][j];
            }
        }
    }

    if (out_params) {
        *out_params = p;
    }
    return flen;
}
