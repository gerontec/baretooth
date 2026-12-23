/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Prints random E0 inputs with this library's key stream, one case a line: Kc' address clock length key-stream.
 * host/Makefile (e0) feeds the inputs to e0_ref.py, an implementation made from the specification alone, and compares
 * the two. The four official sample sets do not show a wrong bit order for other addresses (docs/related-work.md).
 * usage: e0_cases [cases]
 */
#include "br_crypto.h"
#include <stdio.h>
#include <stdlib.h>

static uint64_t s_rnd = 0x9E3779B97F4A7C15ull;

static uint32_t rnd(void)
{
	s_rnd ^= s_rnd << 13;
	s_rnd ^= s_rnd >> 7;
	s_rnd ^= s_rnd << 17;
	return (uint32_t)(s_rnd >> 16);
}

static void hex(const uint8_t *p, int n)
{
	for (int i = 0; i < n; i++) {
		printf("%02x", p[i]);
	}
}

int main(int argc, char **argv)
{
	const int cases = argc > 1 ? atoi(argv[1]) : 500;
	for (int i = 0; i < cases; i++) {
		uint8_t key[16], addr[6], ks[187];
		for (int j = 0; j < 16; j++) {
			key[j] = (uint8_t)rnd();
		}
		for (int j = 0; j < 6; j++) {
			addr[j] = (uint8_t)rnd();
		}
		const uint32_t clk = rnd() & 0x07FFFFFEu;
		const uint16_t len = (uint16_t)(1u + rnd() % sizeof(ks));
		br_crypto_e0_keystream(key, addr, clk, ks, len);
		hex(key, 16);
		printf(" ");
		hex(addr, 6);
		printf(" %07x %u ", (unsigned)clk, (unsigned)len);
		hex(ks, len);
		printf("\n");
	}
	return 0;
}
