/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Raw 16-bit stereo PCM at 44.1 kHz (stdin) to SBC frames (stdout) with the library's own encoder: joint stereo,
 * 16 blocks, 8 subbands, loudness allocation, bitpool 53 unless given. softbr_a2dp_write_sbc re-encodes these frames
 * at whatever bitpool the link carries, so they are stored at the highest a sink must accept. Built and fed by
 * to_sbc.sh.
 */
#include "sbc_enc.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
	const int bitpool = argc > 1 ? atoi(argv[1]) : 53;
	if (bitpool < 2 || bitpool > 250) {
		fprintf(stderr, "usage: sbc_encode [bitpool 2..250] < pcm > sbc\n");
		return 2;
	}
	const sbc_params_t p = {
		.freq = SBC_FREQ_44100, .blocks = 16u, .mode = SBC_MODE_JOINT_STEREO, .alloc = SBC_ALLOC_LOUDNESS,
		.subbands = 8u, .bitpool = (uint8_t)bitpool,
	};
	sbc_enc_t enc;
	sbc_enc_init(&enc, &p);
	const size_t spf = sbc_pcm_samples_per_frame(&p);
	int16_t pcm[128 * 2];
	uint8_t out[600];
	unsigned long frames = 0;
	for (;;) {
		const size_t got = fread(pcm, 2 * sizeof(int16_t), spf, stdin);
		if (got == 0) {
			break;
		}
		for (size_t i = got; i < spf; i++) { /* the last frame ends in silence */
			pcm[i * 2] = pcm[i * 2 + 1] = 0;
		}
		const size_t len = sbc_encode_frame(&enc, pcm, 2, out, sizeof(out));
		if (len == 0 || fwrite(out, 1, len, stdout) != len) {
			fprintf(stderr, "sbc_encode: frame %lu failed\n", frames);
			return 1;
		}
		frames++;
	}
	fprintf(stderr, "sbc_encode: %lu frames of %u bytes (%.1f s)\n", frames, (unsigned)sbc_frame_length(&p),
	        (double)frames * (double)spf / 44100.0);
	return 0;
}
