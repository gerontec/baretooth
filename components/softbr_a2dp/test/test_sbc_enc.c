/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Stand-alone tests for the integer SBC encoder (SBC_ENC_FIXED=1): analysis filterbank accuracy,
 * decoded SNR floors, bit allocation against A2DP Appendix B 12.7.3, and frame-to-frame changes.
 */
#include "sbc_enc.c"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#ifndef M_PI /* strict C11 on glibc leaves it out */
#define M_PI 3.14159265358979323846
#endif

static int failures = 0;

static void check(int ok, const char *fmt, ...)
{
	va_list ap;
	printf("%s: ", ok ? "pass" : "FAIL");
	va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
	putchar('\n');
	if (!ok) failures++;
}

static uint32_t rng_next(uint32_t *s)
{
	uint32_t x = *s;
	x ^= x << 13; x ^= x >> 17;
	return *s = x ^ (x << 5);
}

/* Exact double-precision A2DP Appendix B 8-subband analysis filterbank. */
static double g_proto_d[80], g_cos_d[8][16];

/* Passing x0 == x1 checks sbc_analyze_8; distinct x0, x1 gives the exact half-sum for sbc_analyze_8_mix. */
static void ana_err(const int16_t x0[80], const int16_t x1[80], const int32_t got[8], double *mx)
{
	double y[16];
	for (int i = 0; i < 16; i++) {
		y[i] = 0.0;
		for (int j = 0; j < 80; j += 16) y[i] += g_proto_d[i + j] * 0.5 * ((double)x0[i + j] + (double)x1[i + j]);
	}
	for (int sb = 0; sb < 8; sb++) {
		double acc = 0.0;
		for (int k = 0; k < 16; k++) acc += g_cos_d[sb][k] * y[k];
		double d = fabs((double)got[sb] - acc * 8192.0);
		if (d > *mx) *mx = d;
	}
}

static void check_ana(const int16_t x0[80], const int16_t x1[80], double *ms, double *mm)
{
	int32_t got[8];
	sbc_analyze_8(x0, got);         ana_err(x0, x0, got, ms);
	sbc_analyze_8_mix(x0, x1, got); ana_err(x0, x1, got, mm);
}

static void test_analysis(void)
{
	static const double half[41] = {
		 0.00000000e+00,  1.56575398e-04,  3.43256425e-04,  5.54620202e-04,  8.23919506e-04,  1.13992507e-03,  1.47640169e-03,
		 1.78371725e-03,  2.01182542e-03,  2.10371989e-03,  1.99454554e-03,  1.61656283e-03,  9.02154502e-04, -1.78805361e-04,
		-1.64973098e-03, -3.49717454e-03,  5.65949473e-03,  8.02941163e-03,  1.04584443e-02,  1.27472335e-02,  1.46525263e-02,
		 1.59045603e-02,  1.62208471e-02,  1.53184106e-02,  1.29371806e-02,  8.85757540e-03,  2.92408442e-03, -4.91578024e-03,
		-1.46404076e-02, -2.61098752e-02, -3.90751381e-02, -5.31873032e-02,  6.79989431e-02,  8.29847578e-02,  9.75753918e-02,
		 1.11196689e-01,  1.23264548e-01,  1.33264415e-01,  1.40753505e-01,  1.45389847e-01,  1.46955068e-01,
	};
	for (int n = 0; n <= 40; n++) g_proto_d[n] = half[n];
	for (int n = 41; n < 80; n++) g_proto_d[n] = (((((80 - n) / 16) ^ (n / 16)) & 1) ? -1.0 : 1.0) * half[80 - n];
	for (int sb = 0; sb < 8; sb++)
		for (int k = 0; k < 16; k++) g_cos_d[sb][k] = cos(((double)sb + 0.5) * ((double)k - 4.0) * (M_PI / 8.0));

	double ms[4] = { 0 }, mm[4] = { 0 }; /* 0:noise, 1:square, 2:worst, 3:sweep */
	int16_t x0[80], x1[80];
	uint32_t seed = 0x12345678u;
	for (int iter = 0; iter < 4000; iter++) {
		for (int i = 0; i < 80; i++) { x0[i] = (int16_t)(rng_next(&seed) >> 16); x1[i] = (int16_t)(rng_next(&seed) >> 16); }
		check_ana(x0, x1, &ms[0], &mm[0]);
	}
	static const int periods[] = { 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 80 };
	for (size_t pi = 0; pi < sizeof(periods) / sizeof(periods[0]); pi++)
		for (int per = periods[pi], ph = 0; ph < per; ph++) {
			for (int i = 0; i < 80; i++) {
				x0[i] = (((i + ph) % per) < (per / 2)) ? 32767 : -32768;
				x1[i] = (((i + ph + 1) % per) < (per / 2)) ? 32767 : -32768;
			}
			check_ana(x0, x1, &ms[1], &mm[1]);
		}
	/* Sign patterns align every tap with one subband so intermediate sums reach worst-case amplitude. */
	for (int sb = 0; sb < 8; sb++)
		for (int inv = 0; inv < 2; inv++) {
			int32_t got[8];
			for (int n = 0; n < 80; n++) {
				int pos = (g_proto_d[n] * g_cos_d[sb][n & 15] >= 0.0) ^ inv;
				x0[n] = pos ? 32767 : -32768;
				x1[n] = pos ? 32766 : -32767; /* odd sum keeps the half bit active near full scale */
			}
			check_ana(x0, x1, &ms[2], &mm[2]);
			sbc_analyze_8_mix(x0, x0, got); ana_err(x0, x0, got, &mm[2]);
		}
	double ph0 = 0.0, ph1 = 0.0; memset(x0, 0, sizeof(x0)); memset(x1, 0, sizeof(x1));
	for (int n = 0; n < 8192; n++) {
		double u = (double)n / 8192.0;
		ph0 += 2.0 * M_PI * (20.0 + 21980.0 * u) / 44100.0;
		ph1 += 2.0 * M_PI * (22000.0 - 21980.0 * u) / 44100.0;
		memmove(&x0[1], &x0[0], 79u * sizeof(int16_t)); memmove(&x1[1], &x1[0], 79u * sizeof(int16_t));
		x0[0] = (int16_t)lrint(32767.0 * sin(ph0)); x1[0] = (int16_t)lrint(32767.0 * sin(ph1));
		if ((n & 7) == 7) check_ana(x0, x1, &ms[3], &mm[3]);
	}
	check(ms[0] < 16 && ms[1] < 16 && ms[2] < 16 && ms[3] < 16 && mm[0] < 16 && mm[1] < 16 && mm[2] < 16 && mm[3] < 16,
	      "analysis vs double (max |dS| Q13: single %.1f/%.1f/%.1f/%.1f, mix %.1f/%.1f/%.1f/%.1f)",
	      ms[0], ms[1], ms[2], ms[3], mm[0], mm[1], mm[2], mm[3]);
}

/* Search around the 72-73 sample SBC analysis+synthesis delay for the alignment with highest SNR. */
static double calc_snr(const int16_t *want, int ws, const int16_t *got, int gs, int n, int ch)
{
	double best = -1e9;
	for (int d = 60; d <= 90; d++) {
		double sig = 0.0, err = 0.0;
		for (int i = 256; i + d < n - 128; i++) {
			double w = (double)want[i * ws + ch], e = (double)got[(i + d) * gs + ch] - w;
			sig += w * w; err += e * e;
		}
		double s = 10.0 * log10(sig / (err > 1e-12 ? err : 1e-12));
		if (s > best) best = s;
	}
	return best;
}

static void test_snr(void)
{
	enum { N = 4096 };
	static const double freqs[4] = { 100.0, 440.0, 3000.0, 12000.0 };
	static const uint8_t bps[4] = { 20u, 28u, 35u, 53u };
	static const sbc_mode_t modes[2] = { SBC_MODE_JOINT_STEREO, SBC_MODE_MONO };
	/* Floors set 0.5 dB below the lowest measured sine SNR for each mode and bitpool. */
	static const double floor_db[2][4] = { { 20.34, 33.37, 42.02, 53.74 }, { 50.15, 56.62, 60.39, 63.95 } };
	static int16_t pcm_st[N * 2], pcm_mo[N], dec_out[N * 2];
	uint8_t buf[600];
	int ok = 1, cases = 0;
	double min_margin = 1e9;
	for (int fi = 0; fi < 4; fi++) {
		for (int i = 0; i < N; i++) {
			pcm_mo[i] = pcm_st[i * 2] = (int16_t)lrint(24000.0 * sin(2.0 * M_PI * freqs[fi] * (double)i / 44100.0));
			pcm_st[i * 2 + 1] = (int16_t)lrint(20000.0 * sin(2.0 * M_PI * (freqs[fi] * 1.13) * (double)i / 44100.0 + 0.7));
		}
		for (int mi = 0; mi < 2; mi++)
			for (int bi = 0; bi < 4; bi++) {
				sbc_params_t p = { SBC_FREQ_44100, 16u, modes[mi], SBC_ALLOC_LOUDNESS, 8u, bps[bi] };
				sbc_enc_t enc; sbc_dec_t dec; sbc_enc_init(&enc, &p); sbc_dec_init(&dec);
				int pch = (modes[mi] == SBC_MODE_MONO) ? 1 : 2;
				const int16_t *src = (pch == 1) ? pcm_mo : pcm_st;
				for (int off = 0; off + 128 <= N; off += 128) {
					size_t fl = sbc_encode_frame(&enc, &src[off * pch], pch, buf, sizeof(buf));
					if (fl != sbc_frame_length(&p) || sbc_decode_frame(&dec, buf, fl, &dec_out[off * 2], 128u, NULL) != fl) ok = 0;
				}
				double s = calc_snr(pcm_st, 2, dec_out, 2, N, 0);
				if (pch == 2) { double sr = calc_snr(pcm_st, 2, dec_out, 2, N, 1); if (sr < s) s = sr; }
				double margin = s - floor_db[mi][bi];
				if (margin < min_margin) min_margin = margin;
				if (margin < 0.0) ok = 0;
				cases++;
			}
	}
	check(ok, "decoded SNR (%d cases, min margin %+.2f dB above floors)", cases, min_margin);
}

/* Plain A2DP Appendix B 12.7.3 bit allocation without the encoder's histogram optimisation. */
static void spec_alloc_group(const int *bn, int n, int bitpool, int *out)
{
	int max_bn = 0, bitcount = 0, slicecount = 0;
	for (int i = 0; i < n; i++) if (bn[i] > max_bn) max_bn = bn[i];
	int bitslice = max_bn + 1;
	do {
		bitslice--; bitcount += slicecount; slicecount = 0;
		for (int i = 0; i < n; i++) {
			if (bn[i] > bitslice + 1 && bn[i] < bitslice + 16) slicecount++;
			else if (bn[i] == bitslice + 1) slicecount += 2;
		}
	} while (bitcount + slicecount < bitpool && bitslice > -32);
	if (bitcount + slicecount == bitpool) { bitcount += slicecount; bitslice--; }
	for (int i = 0; i < n; i++) { int b = bn[i] - bitslice; out[i] = (bn[i] < bitslice + 2) ? 0 : (b > 16 ? 16 : b); }
	for (int i = 0; bitcount < bitpool && i < n; i++) {
		if (out[i] >= 2 && out[i] < 16) { out[i]++; bitcount++; }
		else if (bn[i] == bitslice + 1 && bitpool > bitcount + 1) { out[i] = 2; bitcount += 2; }
	}
	for (int i = 0; bitcount < bitpool && i < n; i++) if (out[i] < 16) { out[i]++; bitcount++; }
}

static int compare_bits(const sbc_params_t *p, const uint8_t sf[2][8])
{
	static const int8_t off[4][8] = {
		{ -2, 0, 0, 0, 0, 0, 0, 1 }, { -3, 0, 0, 0, 0, 0, 1, 2 },
		{ -4, 0, 0, 0, 0, 0, 1, 2 }, { -4, 0, 0, 0, 0, 0, 1, 2 },
	};
	int f_idx = (int)p->freq & 3, bn[2][8], want[2][8] = { { 0 } };
	for (int ch = 0; ch < 2; ch++)
		for (int sb = 0; sb < 8; sb++) {
			int ld = (int)sf[ch][sb] - (int)off[f_idx][sb];
			bn[ch][sb] = (p->alloc == SBC_ALLOC_SNR) ? (int)sf[ch][sb] : (sf[ch][sb] == 0u ? -5 : (ld > 0 ? ld / 2 : ld));
		}
	if (p->mode == SBC_MODE_MONO || p->mode == SBC_MODE_DUAL_CHANNEL) {
		for (int ch = 0; ch < (p->mode == SBC_MODE_MONO ? 1 : 2); ch++) spec_alloc_group(bn[ch], 8, (int)p->bitpool, want[ch]);
	} else {
		int in16[16], out16[16];
		for (int sb = 0; sb < 8; sb++) { in16[sb * 2] = bn[0][sb]; in16[sb * 2 + 1] = bn[1][sb]; }
		spec_alloc_group(in16, 16, (int)p->bitpool, out16);
		for (int sb = 0; sb < 8; sb++) { want[0][sb] = out16[sb * 2]; want[1][sb] = out16[sb * 2 + 1]; }
	}
	uint8_t got[2][8]; sbc_calculate_bits(p, sf, got);
	for (int ch = 0; ch < 2; ch++) for (int sb = 0; sb < 8; sb++) if ((int)got[ch][sb] != want[ch][sb]) return 1;
	return 0;
}

static void test_calculate_bits(void)
{
	uint32_t seed = 0x9E3779B9u;
	int mismatches = 0, edge = 0;
	uint8_t sf[2][8];
	for (int pat = 0; pat < 2; pat++) {
		memset(sf, pat ? 15 : 0, sizeof(sf));
		for (int cfg = 0; cfg < 32; cfg++)
			for (unsigned bp = 2u; bp <= max_bitpool((sbc_mode_t)(cfg & 3)); bp++) {
				sbc_params_t p = { (sbc_freq_t)(cfg >> 3), 16u, (sbc_mode_t)(cfg & 3), (sbc_alloc_t)((cfg >> 2) & 1), 8u, (uint8_t)bp };
				mismatches += compare_bits(&p, sf); edge++;
			}
	}
	for (int iter = 0; iter < 200000; iter++) {
		uint32_t r0 = rng_next(&seed), r1 = rng_next(&seed), r2 = rng_next(&seed);
		sbc_mode_t mode = (sbc_mode_t)(r0 & 3u);
		sbc_params_t p = { (sbc_freq_t)((r0 >> 2) & 3u), 16u, mode, (sbc_alloc_t)((r0 >> 4) & 1u), 8u, (uint8_t)(2u + ((r0 >> 8) % (max_bitpool(mode) - 1u))) };
		for (int sb = 0; sb < 8; sb++) { sf[0][sb] = (uint8_t)((r1 >> (sb * 4)) & 15u); sf[1][sb] = (uint8_t)((r2 >> (sb * 4)) & 15u); }
		mismatches += compare_bits(&p, sf);
	}
	check(mismatches == 0, "sbc_calculate_bits (200000 random + %d all-0/all-15 sets, %d mismatches)", edge, mismatches);
}

/* Reference decoder only accepts 4/8/12/16 blocks, so decode all 15 blocks of an mSBC frame directly. */
static size_t decode_msbc_15(sbc_dec_t *dec, const uint8_t *in, size_t len, const sbc_params_t *p, int16_t *out)
{
	uint16_t flen = sbc_frame_length(p);
	if (len < flen || in[0] != SBC_SYNCWORD || in[2] != p->bitpool || sbc_header_crc(in, 8u) != in[3]) return 0u;
	uint8_t sf[2][8] = { { 0 } }, bits[2][8];
	for (int sb = 0; sb < 8; sb += 2) { sf[0][sb] = (uint8_t)(in[4 + sb / 2] >> 4); sf[0][sb + 1] = (uint8_t)(in[4 + sb / 2] & 15u); }
	sbc_calculate_bits(p, sf, bits);
	bit_reader_t br = { in, flen, 8u, 0u };
	for (int blk = 0; blk < 15; blk++) {
		float sbs[8], u[80], *v = dec->syn_v[0];
		for (int sb = 0; sb < 8; sb++) { int b = (int)bits[0][sb]; sbs[sb] = b ? (float)(1u << (sf[0][sb] + 1u)) * ((float)(br_get(&br, b) * 2u + 1u) / (float)((1u << b) - 1u) - 1.0f) : 0.0f; }
		memmove(&v[16], &v[0], 144u * sizeof(float));
		for (int k = 0; k < 16; k++) { v[k] = 0.0f; for (int sb = 0; sb < 8; sb++) v[k] += dec->syn_cos[k][sb] * sbs[sb]; }
		for (int i = 0; i < 5; i++) { memcpy(&u[i * 16], &v[i * 32], 8u * sizeof(float)); memcpy(&u[i * 16 + 8], &v[i * 32 + 24], 8u * sizeof(float)); }
		for (int j = 0; j < 8; j++) {
			float s = 0.0f;
			for (int m = 0; m < 10; m++) s += -8.0f * s_proto_c80[j + 8 * m] * u[j + 8 * m];
			out[blk * 8 + j] = (int16_t)lrintf(s > 32767.0f ? 32767.0f : s < -32768.0f ? -32768.0f : s);
		}
	}
	return flen;
}

static void test_frame_changes(void)
{
	/* Identical -> different -> identical -> different; e_ref takes pcm_channels=1 on identical frames
	 * so it updates both filter histories without ever using the x1_from_x0 shortcut. */
	static const sbc_mode_t modes[3] = { SBC_MODE_JOINT_STEREO, SBC_MODE_STEREO, SBC_MODE_DUAL_CHANNEL };
	static const uint8_t bps[4] = { 35u, 20u, 53u, 28u }, blks[4] = { 16u, 8u, 12u, 4u };
	sbc_params_t p = { SBC_FREQ_44100, 16u, SBC_MODE_JOINT_STEREO, SBC_ALLOC_LOUDNESS, 8u, 35u };
	sbc_enc_t e_fast, e_ref; sbc_dec_t dec; sbc_enc_init(&e_fast, &p); sbc_enc_init(&e_ref, &p);
	int x1_ok = 1, pos = 0;
	for (int f = 0; f < 20; f++) {
		int same = (f < 5) || (f >= 10 && f < 15);
		p.mode = modes[f % 3]; p.bitpool = bps[f & 3];
		p.blocks = (f == 9) ? 16u : blks[f & 3]; /* 16 blocks on f=9 gives room for a 72-sample identical tail */
		e_fast.params = e_ref.params = p;
		int n = (int)p.blocks * 8;
		int16_t st[128 * 2], mo[128], dec_pcm[128 * 2];
		for (int i = 0; i < n; i++) {
			double t = (double)(pos + i) / 44100.0;
			int16_t l = (int16_t)lrint(18000.0 * sin(2.0 * M_PI * 777.0 * t));
			int16_t r = (int16_t)lrint(14000.0 * sin(2.0 * M_PI * 1234.0 * t));
			/* On f=9 the last 72 samples agree so the 80-tap history matches when f=10 takes the shortcut. */
			st[i * 2] = mo[i] = l; st[i * 2 + 1] = (same || (f == 9 && i >= n - 72)) ? l : r;
		}
		pos += n;
		uint8_t bf[600], br[600];
		size_t lf = sbc_encode_frame(&e_fast, st, 2, bf, sizeof(bf));
		size_t lr = same ? sbc_encode_frame(&e_ref, mo, 1, br, sizeof(br)) : sbc_encode_frame(&e_ref, st, 2, br, sizeof(br));
		sbc_dec_init(&dec);
		if (lf == 0u || lf != lr || memcmp(bf, br, lf) != 0 || e_fast.x1_from_x0 != (bool)same ||
		    e_ref.x1_from_x0 || sbc_decode_frame(&dec, bf, lf, dec_pcm, (size_t)n, NULL) != lf) x1_ok = 0;
	}
	/* 15-block mSBC (16 kHz mono, bitpool 26, 57-byte frames). */
	enum { NF = 20, SPF = 120, MN = NF * SPF };
	int16_t mpcm[MN], mdec[MN];
	for (int i = 0; i < MN; i++) mpcm[i] = (int16_t)lrint(20000.0 * sin(2.0 * M_PI * 1000.0 * (double)i / 16000.0));
	sbc_params_t mp = { SBC_FREQ_16000, 16u, SBC_MODE_MONO, SBC_ALLOC_LOUDNESS, 8u, 26u };
	sbc_enc_init(&e_fast, &mp); sbc_dec_init(&dec);
	e_fast.params.blocks = mp.blocks = 15u; /* sbc_enc_init clamps blocks to standard A2DP values */
	int msbc_ok = 1;
	for (int f = 0; f < NF; f++) {
		uint8_t mbuf[64];
		size_t fl = sbc_encode_frame(&e_fast, &mpcm[f * SPF], 1, mbuf, sizeof(mbuf));
		if (fl != 57u || decode_msbc_15(&dec, mbuf, fl, &mp, &mdec[f * SPF]) != 57u) msbc_ok = 0;
	}
	double msbc_snr = calc_snr(mpcm, 1, mdec, 1, MN, 0);
	check(x1_ok && msbc_ok && msbc_snr >= 65.0, "frame changes (x1_from_x0 exact=%d, 15-block mSBC SNR=%.2f dB)", x1_ok, msbc_snr);
}

/* Silence that goes out before sound already encoded: made as by an encoder that never heard any, and the sound goes on as
 * if it had not been made. */
static void test_silence(void)
{
	static const sbc_params_t P[] = {
		{ SBC_FREQ_44100, 16, SBC_MODE_JOINT_STEREO, SBC_ALLOC_LOUDNESS, 8, 28 },
		{ SBC_FREQ_32000, 16, SBC_MODE_STEREO, SBC_ALLOC_SNR, 8, 53 },
		{ SBC_FREQ_48000, 8, SBC_MODE_DUAL_CHANNEL, SBC_ALLOC_LOUDNESS, 8, 20 },
		{ SBC_FREQ_44100, 4, SBC_MODE_MONO, SBC_ALLOC_LOUDNESS, 8, 31 },
	};
	int bad = 0;
	uint32_t seed = 77;
	for (size_t i = 0; i < sizeof(P) / sizeof(P[0]); i++) {
		static sbc_enc_t a, b, fresh;
		static const int16_t none[256];
		sbc_enc_init(&a, &P[i]); sbc_enc_init(&b, &P[i]); sbc_enc_init(&fresh, &P[i]);
		for (int f = 0; f < 12; f++) {
			int16_t pcm[256];
			uint8_t x[600], y[600], s[600], z[600];
			for (int n = 0; n < 256; n++) pcm[n] = (int16_t)rng_next(&seed);
			const size_t lx = sbc_encode_frame(&a, pcm, 2, x, sizeof(x));
			if (lx == 0 || sbc_encode_frame(&b, pcm, 2, y, sizeof(y)) != lx || memcmp(x, y, lx)) bad++;
			sbc_enc_init(&fresh, &P[i]);
			const size_t ls = sbc_encode_silence(&a, s, sizeof(s));
			if (ls != sbc_encode_frame(&fresh, none, 2, z, sizeof(z)) || memcmp(s, z, ls)) bad++;
		}
	}
	check(bad == 0, "silence of its own, and the sound around it unchanged (%d bad)", bad);
}

int main(void)
{
	test_analysis(); test_snr(); test_calculate_bits(); test_frame_changes(); test_silence();
	printf(failures ? "FAILURES: %d\n" : "ALL PASS\n", failures);
	return failures ? 1 : 0;
}
