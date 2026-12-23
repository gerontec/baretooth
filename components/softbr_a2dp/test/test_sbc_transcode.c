/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * sbc_transcode_frame against the fixed-point encoder, both heard through the reference decoder (host only:
 * test/run.sh). Stored frames at bitpool 53 re-encoded at a lower bitpool must sound within a small margin of encoding
 * the PCM at that bitpool directly; a gain must scale the sound; channels must follow the stream's mode; a frame that
 * fails its CRC, or has another sample rate or block count, must be refused.
 */
#include "sbc_enc.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI /* strict C11 on glibc leaves it out */
#define M_PI 3.14159265358979323846
#endif

#define RATE    44100
#define SECONDS 2
#define N       (RATE * SECONDS)
#define SPF     128

static int failures = 0;

static void check(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "pass" : "FAIL", what);
	if (!ok) {
		failures++;
	}
}

/* Two different chords with a little noise, well below full scale, as interleaved stereo. */
static void make_music(int16_t *pcm, int same_channels)
{
	uint32_t seed = 12345u;
	for (int i = 0; i < N; i++) {
		const double t = (double)i / RATE;
		seed = seed * 1664525u + 1013904223u;
		const double noise = ((double)(seed >> 16) / 65536.0 - 0.5) * 200.0;
		const double l = 6000.0 * sin(2 * M_PI * 220.0 * t) + 4000.0 * sin(2 * M_PI * 554.37 * t) +
		                 2500.0 * sin(2 * M_PI * 3300.0 * t) + noise;
		const double r = same_channels ? l
		                               : 5000.0 * sin(2 * M_PI * 329.63 * t) + 3500.0 * sin(2 * M_PI * 1318.5 * t) +
		                                     2000.0 * sin(2 * M_PI * 7040.0 * t) - noise;
		pcm[i * 2]     = (int16_t)lrint(l);
		pcm[i * 2 + 1] = (int16_t)lrint(r);
	}
}

static sbc_params_t params(sbc_mode_t mode, uint8_t bitpool)
{
	sbc_params_t p = {
		.freq = SBC_FREQ_44100, .blocks = 16u, .mode = mode, .alloc = SBC_ALLOC_LOUDNESS, .subbands = 8u,
		.bitpool = bitpool,
	};
	return p;
}

/* Encodes the PCM; returns the bytes written to `out`. */
static size_t encode_all(const sbc_params_t *p, const int16_t *pcm, uint8_t *out, size_t cap)
{
	sbc_enc_t enc;
	sbc_enc_init(&enc, p);
	size_t len = 0u;
	for (int f = 0; f + SPF <= N; f += SPF) {
		const size_t b = sbc_encode_frame(&enc, &pcm[f * 2], 2, &out[len], cap - len);
		if (b == 0u) {
			return 0u;
		}
		len += b;
	}
	return len;
}

/* Re-encodes stored frames at `p` with `gain_q15`; returns the bytes written, 0 if any frame is refused. */
static size_t transcode_all(const sbc_params_t *p, const uint8_t *in, size_t in_len, int32_t gain_q15, uint8_t *out,
                            size_t cap)
{
	sbc_enc_t enc;
	sbc_enc_init(&enc, p);
	size_t pos = 0u, len = 0u;
	while (pos < in_len) {
		const uint16_t fl = sbc_parse_header(&in[pos], in_len - pos, NULL);
		if (fl == 0u) {
			return 0u;
		}
		const size_t b = sbc_transcode_frame(&enc, &in[pos], fl, gain_q15, &out[len], cap - len);
		if (b == 0u) {
			return 0u;
		}
		pos += fl;
		len += b;
	}
	return len;
}

/* Decodes to interleaved stereo; returns the sample frames written. */
static size_t decode_all(const uint8_t *in, size_t in_len, int16_t *pcm, size_t max_frames)
{
	sbc_dec_t dec;
	sbc_dec_init(&dec);
	size_t pos = 0u, frames = 0u;
	while (pos < in_len && frames + SPF <= max_frames) {
		const uint16_t fl = sbc_parse_header(&in[pos], in_len - pos, NULL);
		if (fl == 0u || sbc_decode_frame(&dec, &in[pos], fl, &pcm[frames * 2], SPF, NULL) == 0u) {
			break;
		}
		pos += fl;
		frames += SPF;
	}
	return frames;
}

/* SNR in dB of `got` against `want` scaled by `scale`, on one channel, at the codec delay that fits best. */
static double snr_db(const int16_t *want, double scale, const int16_t *got, size_t frames, int ch)
{
	double best = -1e9;
	for (int d = 0; d < 400; d++) {
		double sig = 0.0, err = 0.0;
		for (size_t i = 2000u; i + (size_t)d < frames && i < frames - 2000u; i++) {
			const double w = want[i * 2 + (size_t)ch] * scale;
			const double e = got[(i + (size_t)d) * 2 + (size_t)ch] - w;
			sig += w * w;
			err += e * e;
		}
		const double s = 10.0 * log10(sig / (err > 1e-9 ? err : 1e-9));
		if (s > best) {
			best = s;
		}
	}
	return best;
}

int main(void)
{
	static int16_t pcm[N * 2], mono_pcm[N * 2], dec[N * 2];
	static uint8_t stored[N * 2], direct[N * 2], trans[N * 2];
	make_music(pcm, 0);
	make_music(mono_pcm, 1);

	const sbc_params_t p53 = params(SBC_MODE_JOINT_STEREO, 53u);
	const sbc_params_t p16 = params(SBC_MODE_JOINT_STEREO, 16u);
	const size_t stored_len = encode_all(&p53, pcm, stored, sizeof(stored));
	check(stored_len == (size_t)(N / SPF) * sbc_frame_length(&p53), "stored frames at bitpool 53");

	/* the same bitpool: a second quantisation at the same step costs little */
	size_t n = decode_all(stored, stored_len, dec, N);
	const double snr53 = snr_db(pcm, 1.0, dec, n, 0);
	size_t tl = transcode_all(&p53, stored, stored_len, 32767, trans, sizeof(trans));
	n = decode_all(trans, tl, dec, N);
	const double snr53t = snr_db(pcm, 1.0, dec, n, 0);
	printf("  bitpool 53: stored %.1f dB, re-encoded at 53 %.1f dB\n", snr53, snr53t);
	check(tl == stored_len && snr53t > snr53 - 3.0, "re-encoded at the same bitpool");

	/* bitpool 16 from stored frames against bitpool 16 from the PCM */
	const size_t direct_len = encode_all(&p16, pcm, direct, sizeof(direct));
	n = decode_all(direct, direct_len, dec, N);
	const double snr16l = snr_db(pcm, 1.0, dec, n, 0), snr16r = snr_db(pcm, 1.0, dec, n, 1);
	tl = transcode_all(&p16, stored, stored_len, 32767, trans, sizeof(trans));
	n = decode_all(trans, tl, dec, N);
	const double snr16tl = snr_db(pcm, 1.0, dec, n, 0), snr16tr = snr_db(pcm, 1.0, dec, n, 1);
	printf("  bitpool 16: from PCM %.1f / %.1f dB, from stored frames %.1f / %.1f dB\n", snr16l, snr16r, snr16tl,
	       snr16tr);
	check(tl == direct_len && snr16tl > snr16l - 1.0 && snr16tr > snr16r - 1.0, "re-encoded at bitpool 16");

	/* half volume */
	tl = transcode_all(&p16, stored, stored_len, 16384, trans, sizeof(trans));
	n = decode_all(trans, tl, dec, N);
	const double snr_half = snr_db(pcm, 16384.0 / 32768.0, dec, n, 0);
	const double snr_full_vs_half = snr_db(pcm, 1.0, dec, n, 0);
	printf("  gain 0.5: against half the PCM %.1f dB, against all of it %.1f dB\n", snr_half, snr_full_vs_half);
	check(snr_half > snr16l - 2.0 && snr_full_vs_half < 7.0, "gain 0.5 halves the sound");

	/* silence */
	tl = transcode_all(&p16, stored, stored_len, 0, trans, sizeof(trans));
	n = decode_all(trans, tl, dec, N);
	int peak = 0;
	for (size_t i = 0; i < n * 2; i++) {
		peak = abs(dec[i]) > peak ? abs(dec[i]) : peak;
	}
	printf("  gain 0: peak %d\n", peak);
	check(tl == direct_len && peak <= 2, "gain 0 is silence");

	/* joint stereo stored, plain stereo stream */
	const sbc_params_t s16 = params(SBC_MODE_STEREO, 16u);
	tl = transcode_all(&s16, stored, stored_len, 32767, trans, sizeof(trans));
	n = decode_all(trans, tl, dec, N);
	const double snr_st = snr_db(pcm, 1.0, dec, n, 1);
	printf("  stereo stream: %.1f dB\n", snr_st);
	check(tl == (size_t)(N / SPF) * sbc_frame_length(&s16) && snr_st > 10.0, "joint stereo to stereo");

	/* mono stored, joint stereo stream: both channels carry it */
	const sbc_params_t m53 = params(SBC_MODE_MONO, 53u);
	static uint8_t mono_stored[N * 2];
	const size_t mono_len = encode_all(&m53, mono_pcm, mono_stored, sizeof(mono_stored));
	tl = transcode_all(&p16, mono_stored, mono_len, 32767, trans, sizeof(trans));
	n = decode_all(trans, tl, dec, N);
	const double snr_ml = snr_db(mono_pcm, 1.0, dec, n, 0), snr_mr = snr_db(mono_pcm, 1.0, dec, n, 1);
	printf("  mono to joint stereo: %.1f / %.1f dB\n", snr_ml, snr_mr);
	check(tl == direct_len && snr_ml > 10.0 && snr_mr > 10.0, "mono to stereo");

	/* stereo stored, mono stream: the mix */
	const sbc_params_t m16 = params(SBC_MODE_MONO, 16u);
	static int16_t mix[N * 2];
	for (int i = 0; i < N; i++) {
		mix[i * 2] = mix[i * 2 + 1] = (int16_t)(((int32_t)pcm[i * 2] + pcm[i * 2 + 1]) / 2);
	}
	tl = transcode_all(&m16, stored, stored_len, 32767, trans, sizeof(trans));
	n = decode_all(trans, tl, dec, N);
	const double snr_mix = snr_db(mix, 1.0, dec, n, 0);
	printf("  stereo to mono: %.1f dB\n", snr_mix);
	check(tl == (size_t)(N / SPF) * sbc_frame_length(&m16) && snr_mix > 10.0, "stereo to mono");

	/* refusals */
	sbc_enc_t enc;
	sbc_enc_init(&enc, &p16);
	uint8_t frame[600], out[600];
	const uint16_t fl = sbc_frame_length(&p53);
	memcpy(frame, stored, fl);
	check(sbc_transcode_frame(&enc, frame, fl, 32767, out, sizeof(out)) == sbc_frame_length(&p16), "a good frame");
	frame[5] ^= 0x10u; /* a scale factor */
	check(sbc_transcode_frame(&enc, frame, fl, 32767, out, sizeof(out)) == 0u, "a bad CRC is refused");
	check(sbc_transcode_frame(&enc, stored, fl - 1u, 32767, out, sizeof(out)) == 0u, "a short frame is refused");
	sbc_params_t p48 = p16;
	p48.freq = SBC_FREQ_48000;
	sbc_enc_init(&enc, &p48);
	check(sbc_transcode_frame(&enc, stored, fl, 32767, out, sizeof(out)) == 0u, "another sample rate is refused");
	sbc_params_t p8 = p16;
	p8.blocks = 8u;
	sbc_enc_init(&enc, &p8);
	check(sbc_transcode_frame(&enc, stored, fl, 32767, out, sizeof(out)) == 0u, "another block count is refused");
	sbc_params_t got;
	check(sbc_parse_header(stored, stored_len, &got) == fl && got.bitpool == 53u && got.mode == SBC_MODE_JOINT_STEREO,
	      "header parsed");
	const uint8_t bad_bp[4] = { SBC_SYNCWORD, stored[1], 1u, 0u };
	check(sbc_parse_header(bad_bp, sizeof(bad_bp), NULL) == 0u, "bitpool 1 is refused");

	printf(failures ? "FAILURES: %d\n" : "ALL PASS\n", failures);
	return failures ? 1 : 0;
}
