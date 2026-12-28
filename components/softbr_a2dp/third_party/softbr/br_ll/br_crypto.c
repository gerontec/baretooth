/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * SAFER+ and what is made of it, the E0 stream cipher, SHA-256 and what is made of that. See br_crypto.h.
 */
#include "br_crypto.h"
#include "br_fast.h" /* BR_HOT, BR_ISR_CODE */
#include "br_proto.h"
#include "softbr_features.h"

#include <string.h>

/* ================= SAFER+ (Core Spec Vol 2 Part H 6.4) ================= */

/* 45^i mod 257 (256 is written as 0), and which i gives a value. In flash: only pairing and the start of a link use
 * them. test_crypto.c works them out again. */
static const uint8_t k_exp45[256] = {
	0x01, 0x2D, 0xE2, 0x93, 0xBE, 0x45, 0x15, 0xAE, 0x78, 0x03, 0x87, 0xA4, 0xB8, 0x38, 0xCF, 0x3F,
	0x08, 0x67, 0x09, 0x94, 0xEB, 0x26, 0xA8, 0x6B, 0xBD, 0x18, 0x34, 0x1B, 0xBB, 0xBF, 0x72, 0xF7,
	0x40, 0x35, 0x48, 0x9C, 0x51, 0x2F, 0x3B, 0x55, 0xE3, 0xC0, 0x9F, 0xD8, 0xD3, 0xF3, 0x8D, 0xB1,
	0xFF, 0xA7, 0x3E, 0xDC, 0x86, 0x77, 0xD7, 0xA6, 0x11, 0xFB, 0xF4, 0xBA, 0x92, 0x91, 0x64, 0x83,
	0xF1, 0x33, 0xEF, 0xDA, 0x2C, 0xB5, 0xB2, 0x2B, 0x88, 0xD1, 0x99, 0xCB, 0x8C, 0x84, 0x1D, 0x14,
	0x81, 0x97, 0x71, 0xCA, 0x5F, 0xA3, 0x8B, 0x57, 0x3C, 0x82, 0xC4, 0x52, 0x5C, 0x1C, 0xE8, 0xA0,
	0x04, 0xB4, 0x85, 0x4A, 0xF6, 0x13, 0x54, 0xB6, 0xDF, 0x0C, 0x1A, 0x8E, 0xDE, 0xE0, 0x39, 0xFC,
	0x20, 0x9B, 0x24, 0x4E, 0xA9, 0x98, 0x9E, 0xAB, 0xF2, 0x60, 0xD0, 0x6C, 0xEA, 0xFA, 0xC7, 0xD9,
	0x00, 0xD4, 0x1F, 0x6E, 0x43, 0xBC, 0xEC, 0x53, 0x89, 0xFE, 0x7A, 0x5D, 0x49, 0xC9, 0x32, 0xC2,
	0xF9, 0x9A, 0xF8, 0x6D, 0x16, 0xDB, 0x59, 0x96, 0x44, 0xE9, 0xCD, 0xE6, 0x46, 0x42, 0x8F, 0x0A,
	0xC1, 0xCC, 0xB9, 0x65, 0xB0, 0xD2, 0xC6, 0xAC, 0x1E, 0x41, 0x62, 0x29, 0x2E, 0x0E, 0x74, 0x50,
	0x02, 0x5A, 0xC3, 0x25, 0x7B, 0x8A, 0x2A, 0x5B, 0xF0, 0x06, 0x0D, 0x47, 0x6F, 0x70, 0x9D, 0x7E,
	0x10, 0xCE, 0x12, 0x27, 0xD5, 0x4C, 0x4F, 0xD6, 0x79, 0x30, 0x68, 0x36, 0x75, 0x7D, 0xE4, 0xED,
	0x80, 0x6A, 0x90, 0x37, 0xA2, 0x5E, 0x76, 0xAA, 0xC5, 0x7F, 0x3D, 0xAF, 0xA5, 0xE5, 0x19, 0x61,
	0xFD, 0x4D, 0x7C, 0xB7, 0x0B, 0xEE, 0xAD, 0x4B, 0x22, 0xF5, 0xE7, 0x73, 0x23, 0x21, 0xC8, 0x05,
	0xE1, 0x66, 0xDD, 0xB3, 0x58, 0x69, 0x63, 0x56, 0x0F, 0xA1, 0x31, 0x95, 0x17, 0x07, 0x3A, 0x28,
};
static const uint8_t k_log45[256] = {
	0x80, 0x00, 0xB0, 0x09, 0x60, 0xEF, 0xB9, 0xFD, 0x10, 0x12, 0x9F, 0xE4, 0x69, 0xBA, 0xAD, 0xF8,
	0xC0, 0x38, 0xC2, 0x65, 0x4F, 0x06, 0x94, 0xFC, 0x19, 0xDE, 0x6A, 0x1B, 0x5D, 0x4E, 0xA8, 0x82,
	0x70, 0xED, 0xE8, 0xEC, 0x72, 0xB3, 0x15, 0xC3, 0xFF, 0xAB, 0xB6, 0x47, 0x44, 0x01, 0xAC, 0x25,
	0xC9, 0xFA, 0x8E, 0x41, 0x1A, 0x21, 0xCB, 0xD3, 0x0D, 0x6E, 0xFE, 0x26, 0x58, 0xDA, 0x32, 0x0F,
	0x20, 0xA9, 0x9D, 0x84, 0x98, 0x05, 0x9C, 0xBB, 0x22, 0x8C, 0x63, 0xE7, 0xC5, 0xE1, 0x73, 0xC6,
	0xAF, 0x24, 0x5B, 0x87, 0x66, 0x27, 0xF7, 0x57, 0xF4, 0x96, 0xB1, 0xB7, 0x5C, 0x8B, 0xD5, 0x54,
	0x79, 0xDF, 0xAA, 0xF6, 0x3E, 0xA3, 0xF1, 0x11, 0xCA, 0xF5, 0xD1, 0x17, 0x7B, 0x93, 0x83, 0xBC,
	0xBD, 0x52, 0x1E, 0xEB, 0xAE, 0xCC, 0xD6, 0x35, 0x08, 0xC8, 0x8A, 0xB4, 0xE2, 0xCD, 0xBF, 0xD9,
	0xD0, 0x50, 0x59, 0x3F, 0x4D, 0x62, 0x34, 0x0A, 0x48, 0x88, 0xB5, 0x56, 0x4C, 0x2E, 0x6B, 0x9E,
	0xD2, 0x3D, 0x3C, 0x03, 0x13, 0xFB, 0x97, 0x51, 0x75, 0x4A, 0x91, 0x71, 0x23, 0xBE, 0x76, 0x2A,
	0x5F, 0xF9, 0xD4, 0x55, 0x0B, 0xDC, 0x37, 0x31, 0x16, 0x74, 0xD7, 0x77, 0xA7, 0xE6, 0x07, 0xDB,
	0xA4, 0x2F, 0x46, 0xF3, 0x61, 0x45, 0x67, 0xE3, 0x0C, 0xA2, 0x3B, 0x1C, 0x85, 0x18, 0x04, 0x1D,
	0x29, 0xA0, 0x8F, 0xB2, 0x5A, 0xD8, 0xA6, 0x7E, 0xEE, 0x8D, 0x53, 0x4B, 0xA1, 0x9A, 0xC1, 0x0E,
	0x7A, 0x49, 0xA5, 0x2C, 0x81, 0xC4, 0xC7, 0x36, 0x2B, 0x7F, 0x43, 0x95, 0x33, 0xF2, 0x6C, 0x68,
	0x6D, 0xF0, 0x02, 0x28, 0xCE, 0xDD, 0x9B, 0xEA, 0x5E, 0x99, 0x7C, 0x14, 0x86, 0xCF, 0xE5, 0x42,
	0xB8, 0x40, 0x78, 0x2D, 0x3A, 0xE9, 0x64, 0x1F, 0x92, 0x90, 0x7D, 0x39, 0x6F, 0xE0, 0x89, 0x30,
};

/* Octets 0, 3, 4, 7, 8, 11, 12, 15: XOR with the first round key and the exponential table; the others: addition and the
 * logarithm. With the second round key the other way round. */
#define SAFER_XOR_FIRST  0x9999u
#define SAFER_XOR_SECOND 0x6666u

static void safer_mix(uint8_t x[16], const uint8_t with[16], uint32_t xor_at)
{
	for (uint8_t i = 0; i < 16u; i++) {
		x[i] = (uint8_t)(((xor_at >> i) & 1u) ? x[i] ^ with[i] : x[i] + with[i]);
	}
}

/* Four layers of (a, b) -> (2a + b, a + b) on neighbours, the octets shuffled in between */
static void safer_spread(uint8_t x[16])
{
	static const uint8_t from[16] = { 8, 11, 12, 15, 2, 1, 6, 5, 10, 9, 14, 13, 0, 7, 4, 3 };
	for (uint8_t layer = 0; layer < 4u; layer++) {
		uint8_t y[16];
		for (uint8_t i = 0; i < 16u; i = (uint8_t)(i + 2u)) {
			const uint8_t sum = (uint8_t)(x[i] + x[i + 1u]);
			y[i]      = (uint8_t)(sum + x[i]);
			y[i + 1u] = sum;
		}
		for (uint8_t i = 0; i < 16u; i++) {
			x[i] = y[layer < 3u ? from[i] : i];
		}
	}
}

/* Round keys 1 to 17 one after the other: the key and the XOR of its octets, all turned left by 3 bits for each new round
 * key, which starts one octet later than the last and gets a constant added. */
typedef struct {
	uint8_t k[17];
	uint8_t p; /* number of the last one made */
} safer_keys_t;

static void safer_next_key(safer_keys_t *s, uint8_t out[16])
{
	const uint8_t p = ++s->p;
	for (uint8_t i = 0; i < 17u && p > 1u; i++) {
		s->k[i] = (uint8_t)((s->k[i] << 3) | (s->k[i] >> 5));
	}
	for (uint8_t i = 0; i < 16u; i++) {
		const uint8_t bias = p > 1u ? k_exp45[k_exp45[(17u * p + i + 1u) & 0xFFu]] : 0u;
		out[i] = (uint8_t)(s->k[(p - 1u + i) % 17u] + bias);
	}
}

/* Ar, or with again set Ar', which mixes its input in once more before round 3 so that nobody can calculate backwards */
static void safer_ar(const uint8_t key[16], const uint8_t in[16], bool again, uint8_t out[16])
{
	safer_keys_t s = { .p = 0u };
	memcpy(s.k, key, 16u);
	for (uint8_t i = 0; i < 16u; i++) {
		s.k[16] ^= key[i];
	}
	uint8_t x[16], rk[16];
	memcpy(x, in, 16u);
	for (uint8_t round = 1; round <= 8u; round++) {
		if (again && round == 3u) {
			safer_mix(x, in, SAFER_XOR_FIRST);
		}
		safer_next_key(&s, rk);
		safer_mix(x, rk, SAFER_XOR_FIRST);
		for (uint8_t i = 0; i < 16u; i++) {
			x[i] = ((SAFER_XOR_FIRST >> i) & 1u) ? k_exp45[x[i]] : k_log45[x[i]];
		}
		safer_next_key(&s, rk);
		safer_mix(x, rk, SAFER_XOR_SECOND);
		safer_spread(x);
	}
	safer_next_key(&s, rk);
	safer_mix(x, rk, SAFER_XOR_FIRST);
	memcpy(out, x, 16u);
}

/* in, from the start again as often as 16 octets need */
static void repeat16(const uint8_t *in, uint8_t len, uint8_t out[16])
{
	for (uint8_t i = 0; i < 16u; i++) {
		out[i] = in[i % len];
	}
}

/* E21 and E22: Ar' of what is known to both sides, under the random number with the length mixed into its last octet or
 * the other way round */
void br_crypto_e21(const uint8_t rand16[16], const uint8_t bd_addr[6], uint8_t out_key[16])
{
	uint8_t x[16], y[16];
	memcpy(x, rand16, 16u);
	x[15] ^= 6u;
	repeat16(bd_addr, 6u, y);
	safer_ar(x, y, true, out_key);
}

void br_crypto_e22(const uint8_t *pin, uint8_t pin_len, const uint8_t in_rand[16],
		const uint8_t bd_addr[6], uint8_t out_kinit[16])
{
	/* the PIN, made longer with the address as far as that goes */
	uint8_t p[16], len = pin_len > 16u ? 16u : pin_len;
	memcpy(p, pin, len);
	for (uint8_t i = 0; i < 6u && len < 16u; i++) {
		p[len++] = bd_addr[i];
	}
	uint8_t x[16], y[16];
	repeat16(p, len, x);
	memcpy(y, in_rand, 16u);
	y[15] ^= len;
	safer_ar(x, y, true, out_kinit);
}

/* "Hash" of 6.3, in E1 with the address and in E3 with the COF: Ar of the random number, and Ar' of that under a second
 * key, which is the first with a prime added to or XORed into each octet */
static void safer_hash(const uint8_t key[16], const uint8_t rand16[16], const uint8_t *more, uint8_t more_len,
		uint8_t out[16])
{
	static const uint8_t primes[8] = { 233u, 229u, 223u, 193u, 179u, 167u, 149u, 131u };
	uint8_t x[16], y[16], key2[16];
	safer_ar(key, rand16, false, x);
	repeat16(more, more_len, y);
	for (uint8_t i = 0; i < 16u; i++) {
		x[i] = (uint8_t)((x[i] ^ rand16[i]) + y[i]);
		const uint8_t prime = primes[i & 7u];
		key2[i] = (uint8_t)((((i >> 3) ^ i) & 1u) ? key[i] ^ prime : key[i] + prime);
	}
	safer_ar(key2, x, true, out);
}

void br_crypto_e1(const uint8_t link_key[16], const uint8_t au_rand[16], const uint8_t bd_addr[6],
		uint8_t out_sres[4], uint8_t out_aco[12])
{
	uint8_t h[16];
	safer_hash(link_key, au_rand, bd_addr, 6u, h);
	memcpy(out_sres, h, 4u);
	memcpy(out_aco, &h[4], 12u);
}

void br_crypto_e3(const uint8_t link_key[16], const uint8_t en_rand[16], const uint8_t cof[12],
		uint8_t out_kc[16])
{
	safer_hash(link_key, en_rand, cof, 12u, out_kc);
}

/* ================= E0: a shorter key (4.5) =================
 *
 * Kc' = g2 * (Kc mod g1), polynomials over GF(2) that depend on the length L in octets: g1 is x^(8L) plus the few low
 * terms of the first table, g2, of degree at most 128 - 8L, is in the second, the low word first. */

static const uint16_t k_g1_low[16] = {
	0x01Du, 0x03Fu, 0x0DBu, 0x0AFu, 0x039u, 0x291u, 0x095u, 0x01Bu,
	0x609u, 0x215u, 0x13Bu, 0x0DDu, 0x49Du, 0x14Fu, 0x0E7u, 0x000u,
};
static const uint32_t k_g2[16][4] = {
	{ 0xBF6CB08Fu, 0xCF928B9Bu, 0xABD218D4u, 0x00E275A0u }, { 0xCFF6EFEFu, 0x7F18C258u, 0x3D7659B3u, 0x0001E3F6u },
	{ 0x1919808Bu, 0xB1030A5Au, 0xF66C6C3Au, 0x000001BEu }, { 0xD3736AD9u, 0xDE17467Fu, 0x6AB89969u, 0x00000001u },
	{ 0x55715247u, 0x91DA50ECu, 0x01630632u, 0x00000000u }, { 0x54468311u, 0x52AA6CC0u, 0x00002C93u, 0x00000000u },
	{ 0x79F3A073u, 0xF7FFFCE2u, 0x000000B3u, 0x00000000u }, { 0xC7EC8025u, 0xA1AB815Bu, 0x00000000u, 0x00000000u },
	{ 0x11D8B04Du, 0x0002C980u, 0x00000000u, 0x00000000u }, { 0x24F9A4BBu, 0x0000058Eu, 0x00000000u, 0x00000000u },
	{ 0xA76024D7u, 0x0000000Cu, 0x00000000u, 0x00000000u }, { 0x1C9C26B9u, 0x00000000u, 0x00000000u, 0x00000000u },
	{ 0x0026D9E3u, 0x00000000u, 0x00000000u, 0x00000000u }, { 0x00004377u, 0x00000000u, 0x00000000u, 0x00000000u },
	{ 0x00000089u, 0x00000000u, 0x00000000u, 0x00000000u }, { 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u },
};

/* acc ^= p * x^up, 128 bits; what goes beyond is lost (nothing does here) */
static void gf2_add_shifted(uint32_t acc[4], const uint32_t *p, uint8_t words, uint8_t up)
{
	const uint8_t whole = up >> 5, bits = up & 31u;
	for (uint8_t i = 0; i < words && i + whole < 4u; i++) {
		acc[i + whole] ^= p[i] << bits;
		if (bits != 0u && i + whole < 3u) {
			acc[i + whole + 1u] ^= p[i] >> (32u - bits);
		}
	}
}

void br_crypto_kc_prime(const uint8_t kc[16], uint8_t key_len_bytes, uint8_t out_kc_prime[16])
{
	br_crypto_e0_init();
	const uint8_t  len  = key_len_bytes < 1u ? 1u : (key_len_bytes > 16u ? 16u : key_len_bytes);
	const uint32_t low  = k_g1_low[len - 1u];
	const uint8_t  size = (uint8_t)(8u * len - 1u); /* bits, less one: 128 does fit */
	uint32_t r[4], out[4] = { 0u, 0u, 0u, 0u };
	for (uint8_t i = 0; i < 4u; i++) {
		r[i] = (uint32_t)kc[4u * i] | ((uint32_t)kc[4u * i + 1u] << 8) | ((uint32_t)kc[4u * i + 2u] << 16) |
		       ((uint32_t)kc[4u * i + 3u] << 24);
	}
	for (uint8_t bit = 127u; bit > size; bit--) { /* x^(8L + n) is the low terms times x^n */
		if ((r[bit >> 5] >> (bit & 31u)) & 1u) {
			gf2_add_shifted(r, &low, 1u, (uint8_t)(bit - size - 1u));
		}
	}
	for (uint8_t bit = 0; bit <= size; bit++) {
		if ((r[bit >> 5] >> (bit & 31u)) & 1u) {
			gf2_add_shifted(out, k_g2[len - 1u], 4u, bit);
		}
	}
	for (uint8_t i = 0; i < 16u; i++) {
		out_kc_prime[i] = (uint8_t)(out[i >> 2] >> (8u * (i & 3u)));
	}
}

/* ================= E0: the key stream (4.3 to 4.6) =================
 *
 * Four shift registers of 25, 31, 33 and 39 bits, new bits coming in at bit 0, and two registers of 2 bits, the blend.
 * Position p of the specification is bit p - 1. Registers 3 and 4 are longer than a word: a low word (positions 1 to 32)
 * and the rest.
 *
 * Before each packet the key, the address and the clock go in, 49 or 55 bits a register, and 200 symbols are made, of
 * which the last 128 become the state that the packet's key stream starts from. A 1-slot packet has 240 bits, so most of
 * the work is that start, and everything here goes a byte at a time:
 *   clock 1 to 24:   no feedback yet: a register holds its first 24 input bits;
 *   clock 25 to 40:  the feedback starts, after 25, 31, 33 and 39 clocks (e0_shift_in);
 *   from clock 40 on symbols are made (e0_run), until clock 56 with input bits still coming in. */
#define E0_MASK1 0x01FFFFFFu
#define E0_MASK2 0x7FFFFFFFu
#define E0_HI3   0x1u
#define E0_HI4   0x7Fu

typedef br_e0_t e0_t;

/* The summation combiner (equations 6 to 9) only asks how many of the four output bits are set, 0 to 4.
 * g_e0_spread moves bit k of a byte to bit 3k, so that the four registers' next eight output bits add up to eight
 * such numbers in one word. g_e0_pair takes two of them at once: index = first << 7 | second << 4 | blend, value =
 * blend after both | z of the first << 4 | z of the second << 5. In RAM: a table in flash is read in random order
 * here, and on a C3 that plays, reads the SD card and draws at the same time each of those reads was a cache miss
 * (2026-12-26: 10 % of the CPU for the key stream with the 4 KB table that was here before, in flash). */
#define E0_SUMS 5u
static uint32_t g_e0_spread[256];
static uint8_t  g_e0_pair[(((E0_SUMS - 1u) << 3 | (E0_SUMS - 1u)) + 1u) << 4];

/* One symbol from the sum y of the output bits: the next blend value | z << 4. In line: br_crypto_e0_start may run in an
 * interrupt. */
BR_ALWAYS_INLINE uint8_t e0_combine(uint8_t blend, uint8_t y)
{
	const uint8_t c  = (uint8_t)(blend & 3u);
	const uint8_t p  = (uint8_t)(blend >> 2);
	/* T1 is the identity, T2 maps (x1, x0) to (x0, x1 xor x0). */
	const uint8_t t2 = (uint8_t)(((p & 1u) << 1) | (((p >> 1) ^ p) & 1u));
	const uint8_t z  = (uint8_t)((y ^ c) & 1u);
	return (uint8_t)(((((y + c) >> 1) ^ c ^ t2) & 3u) | (c << 2) | (z << 4));
}

void br_crypto_e0_init(void)
{
	if (g_e0_spread[1] != 0u) {
		return;
	}
	for (uint8_t y1 = 0; y1 < E0_SUMS; y1++) {
		for (uint8_t y2 = 0; y2 < E0_SUMS; y2++) {
			for (uint8_t blend = 0; blend < 16u; blend++) {
				const uint8_t first  = e0_combine(blend, y1);
				const uint8_t second = e0_combine((uint8_t)(first & 0xFu), y2);
				g_e0_pair[((uint32_t)y1 << 7) | ((uint32_t)y2 << 4) | blend] =
						(uint8_t)((second & 0xFu) | (first & 0x10u) | ((second & 0x10u) << 1));
			}
		}
	}
	for (uint32_t i = 255u; i > 0u; i--) { /* [1] last: it says that the tables are there */
		uint32_t x = i;
		x = (x | (x << 8)) & 0x0000F00Fu;
		x = (x | (x << 4)) & 0x000C30C3u;
		x = (x | (x << 2)) & 0x00249249u;
		g_e0_spread[i] = x;
	}
}

BR_ALWAYS_INLINE uint32_t rev8(uint32_t v)
{
	v = ((v & 0x0Fu) << 4) | ((v >> 4) & 0x0Fu);
	v = ((v & 0x33u) << 2) | ((v >> 2) & 0x33u);
	return ((v & 0x55u) << 1) | ((v >> 1) & 0x55u);
}

/* The next bits that the feedback makes: eight of registers 1 and 2, whose lowest taps are at 8 and 12. Registers 3 and
 * 4 have one at 4: four bits (a), and from those the next four (b). The polynomials: t^25 + t^20 + t^12 + t^8 + 1,
 * t^31 + t^24 + t^16 + t^12 + 1, t^33 + t^28 + t^24 + t^4 + 1, t^39 + t^36 + t^28 + t^4 + 1. */
BR_ALWAYS_INLINE uint32_t e0_next1(uint32_t r)
{
	return ((r >> 17) ^ (r >> 12) ^ (r >> 4) ^ r) & 0xFFu;
}
BR_ALWAYS_INLINE uint32_t e0_next2(uint32_t r)
{
	return ((r >> 23) ^ (r >> 16) ^ (r >> 8) ^ (r >> 4)) & 0xFFu;
}
BR_ALWAYS_INLINE uint32_t e0_next3a(uint32_t lo, uint32_t hi)
{
	return ((lo >> 29) ^ (hi << 3) ^ (lo >> 24) ^ (lo >> 20) ^ lo) & 0xFu;
}
BR_ALWAYS_INLINE uint32_t e0_next3b(uint32_t lo, uint32_t a)
{
	return ((lo >> 25) ^ (lo >> 20) ^ (lo >> 16) ^ a) & 0xFu;
}
BR_ALWAYS_INLINE uint32_t e0_next4a(uint32_t lo, uint32_t hi)
{
	return ((hi >> 3) ^ hi ^ (lo >> 24) ^ lo) & 0xFu;
}
BR_ALWAYS_INLINE uint32_t e0_next4b(uint32_t lo, uint32_t hi, uint32_t a)
{
	return ((lo >> 31) ^ (hi << 1) ^ (lo >> 28) ^ (lo >> 20) ^ a) & 0xFu;
}

/* A start comes with each packet, and an interrupt may have to make it. From flash an ESP32-C3 needed twice as long for it
 * as the work takes, most of that for the cache (2026-12-28). In RAM, and small rather than unrolled. */
#if !defined(ESP_PLATFORM) || defined(__clang__)
#define E0_SMALL
#elif BR_E0_START_IN_IRAM
#define E0_SMALL BR_ISR_CODE __attribute__((noinline, optimize("Os")))
#else
#define E0_SMALL BR_HOT __attribute__((noinline, optimize("Os")))
#endif

/* Eight clocks with input and without symbols. in: the input bits, on: the clocks in which the feedback counts, both the
 * first clock in bit 7. */
static E0_SMALL void e0_shift_in(e0_t *s, const uint8_t in[4], const uint8_t on[4])
{
	s->r1 = ((s->r1 << 8) | ((e0_next1(s->r1) & on[0]) ^ in[0])) & E0_MASK1;
	s->r2 = ((s->r2 << 8) | ((e0_next2(s->r2) & on[1]) ^ in[1])) & E0_MASK2;
	const uint32_t a3 = (e0_next3a(s->lo3, s->hi3) & ((uint32_t)on[2] >> 4)) ^ ((uint32_t)in[2] >> 4);
	const uint32_t b3 = (e0_next3b(s->lo3, a3) & on[2]) ^ (in[2] & 0xFu);
	const uint32_t a4 = (e0_next4a(s->lo4, s->hi4) & ((uint32_t)on[3] >> 4)) ^ ((uint32_t)in[3] >> 4);
	const uint32_t b4 = (e0_next4b(s->lo4, s->hi4, a4) & on[3]) ^ (in[3] & 0xFu);
	s->hi3 = (s->lo3 >> 24) & E0_HI3;
	s->lo3 = (s->lo3 << 8) | (a3 << 4) | b3;
	s->hi4 = (s->lo4 >> 24) & E0_HI4;
	s->lo4 = (s->lo4 << 8) | (a4 << 4) | b4;
}

/* n times eight clocks with feedback and symbols and without input; the first symbol goes to bit 0 of the first byte.
 * The output taps are at positions 24, 24, 32 and 32, and symbol j of a byte finds its bits j positions below them: the
 * sum of the four spread bytes has the first symbol's in bits 21 to 23, the last one's in bits 0 to 2. In RAM and with
 * the state in local variables: the C6 took 445 us for the 192 bytes of a 3-slot packet before, and with one data packet
 * of its own to send missed the next central slot (2026-12-16). */
static void BR_ISR_CODE e0_run(e0_t *s, uint8_t *out, size_t n)
{
	uint32_t r1 = s->r1, r2 = s->r2, lo3 = s->lo3, hi3 = s->hi3, lo4 = s->lo4, hi4 = s->hi4;
	uint32_t before = 0u, now = s->blend;
	if (n == 0u) {
		return;
	}
	for (const uint8_t *const end = out + n; out != end; out++) {
		const uint32_t sums = g_e0_spread[(r1 >> 16) & 0xFFu] + g_e0_spread[(r2 >> 16) & 0xFFu] +
		                      g_e0_spread[lo3 >> 24] + g_e0_spread[lo4 >> 24];
		const uint32_t s01 = g_e0_pair[((sums >> 14) & 0x3F0u) | (now & 0xFu)];
		const uint32_t s23 = g_e0_pair[((sums >> 8) & 0x3F0u) | (s01 & 0xFu)];
		before = g_e0_pair[((sums >> 2) & 0x3F0u) | (s23 & 0xFu)];
		now    = g_e0_pair[((sums << 4) & 0x3F0u) | (before & 0xFu)];
		*out   = (uint8_t)((s01 >> 4) | ((s23 >> 2) & 0x0Cu) | (before & 0x30u) | ((now << 2) & 0xC0u));

		r1 = ((r1 << 8) | e0_next1(r1)) & E0_MASK1;
		r2 = ((r2 << 8) | e0_next2(r2)) & E0_MASK2;
		const uint32_t a3 = e0_next3a(lo3, hi3), b3 = e0_next3b(lo3, a3);
		const uint32_t a4 = e0_next4a(lo4, hi4), b4 = e0_next4b(lo4, hi4, a4);
		hi3 = (lo3 >> 24) & E0_HI3;
		lo3 = (lo3 << 8) | (a3 << 4) | b3;
		hi4 = (lo4 >> 24) & E0_HI4;
		lo4 = (lo4 << 8) | (a4 << 4) | b4;
	}
	*s = (e0_t){ .r1 = r1, .r2 = r2, .lo3 = lo3, .hi3 = hi3, .lo4 = lo4, .hi4 = hi4, .blend = (uint8_t)(now & 0xFu),
		/* the last symbol was made with c_t, now c_(t-1), and the c_(t-1) of the pair before */
		.blend_last = (uint8_t)(((now >> 2) & 3u) | ((before & 3u) << 2)) };
}

/* The input bits of a register, the first in bit 0 of the first byte: head_bits of head, then six octets */
static E0_SMALL void e0_input(uint8_t in[7], uint32_t head, uint8_t head_bits, const uint8_t *kc, uint8_t fifth, uint8_t sixth)
{
	const uint8_t octet[6] = { kc[0], kc[4], kc[8], kc[12], fifth, sixth };
	for (uint8_t i = 0; i < 6u; i++) {
		head |= (uint32_t)octet[i] << head_bits;
		in[i] = (uint8_t)head;
		head >>= 8;
	}
	in[6] = (uint8_t)head;
}

/* 24 + 56 clocks of a start give no symbols that count (clocks 41 to 112), 128 more give the ones that do. */
#define E0_START_BYTES 25u /* clocks 41 to 240 */
#define E0_STATE_BYTES 16u

E0_SMALL void br_crypto_e0_start(const uint8_t kc_prime[16], const uint8_t master_bd_addr[6], uint32_t clk, br_e0_t *state)
{
	/* Figure 4.6 of the specification, from the right end of each row on; the clock without its lowest bit */
	const uint32_t cl = (clk >> 1) & 0x3FFFFFFu;
	const uint8_t *const adr = master_bd_addr;
	uint8_t in[4][7];
	e0_input(in[0], (cl >> 24) & 1u, 1u, &kc_prime[0], (uint8_t)(cl >> 8), adr[2]);
	e0_input(in[1], 1u | ((cl & 0xFu) << 3), 7u, &kc_prime[1], adr[0], adr[3]);
	e0_input(in[2], (cl >> 25) & 1u, 1u, &kc_prime[2], (uint8_t)(cl >> 16), adr[4]);
	e0_input(in[3], 7u | (((cl >> 4) & 0xFu) << 3), 7u, &kc_prime[3], adr[1], adr[5]);

	uint32_t first[4];
	for (uint8_t k = 0; k < 4u; k++) {
		first[k] = (rev8(in[k][0]) << 16) | (rev8(in[k][1]) << 8) | rev8(in[k][2]);
	}
	e0_t s = { .r1 = first[0], .r2 = first[1], .lo3 = first[2], .lo4 = first[3] };
	uint8_t start[E0_START_BYTES];
	for (uint8_t byte = 3; byte < 7u; byte++) { /* clocks 25 to 56 */
		/* The feedback counts from clocks 26, 32, 34 and 40 on. */
		static const BR_ISR_TABLE uint8_t on[2][4] = { { 0x7Fu, 0x01u, 0x00u, 0x00u }, { 0xFFu, 0xFFu, 0x7Fu, 0x01u } };
		uint8_t b[4];
		for (uint8_t k = 0; k < 4u; k++) {
			b[k] = (uint8_t)rev8(in[k][byte]);
		}
		if (byte < 5u) {
			e0_shift_in(&s, b, on[byte - 3u]);
			continue;
		}
		if (byte == 5u) {
			/* The blend is set for the first time by the output bits of clock 40, from zero. They are one position
			 * above the taps by now. */
			const uint32_t y = ((s.r1 >> 24) & 1u) + ((s.r2 >> 24) & 1u) + s.hi3 + (s.hi4 & 1u);
			s.blend = (uint8_t)(e0_combine(0u, (uint8_t)y) & 0xFu);
		}
		e0_run(&s, &start[byte - 5u], 1u);
		/* The input of those clocks, afterwards: in registers 3 and 4 the first four bits of it have gone through the
		 * tap at position 4 into the second four as well. */
		s.r1  ^= b[0];
		s.r2  ^= b[1];
		s.lo3 ^= b[2] ^ ((uint32_t)b[2] >> 4);
		s.lo4 ^= b[3] ^ ((uint32_t)b[3] >> 4);
	}
	e0_run(&s, &start[2], E0_START_BYTES - 2u);

	/* The last 128 symbols go into the registers at once (figure 4.7); the blend stays as the last symbol had it. */
	const uint8_t *const z = &start[E0_START_BYTES - E0_STATE_BYTES];
	s.r1    = z[0] | ((uint32_t)z[4] << 8) | ((uint32_t)z[8] << 16) | ((uint32_t)(z[12] & 1u) << 24);
	s.r2    = z[1] | ((uint32_t)z[5] << 8) | ((uint32_t)z[9] << 16) | ((uint32_t)(z[12] >> 1) << 24);
	s.lo3   = z[2] | ((uint32_t)z[6] << 8) | ((uint32_t)z[10] << 16) | ((uint32_t)z[13] << 24);
	s.hi3   = z[15] & 1u;
	s.lo4   = z[3] | ((uint32_t)z[7] << 8) | ((uint32_t)z[11] << 16) | ((uint32_t)z[14] << 24);
	s.hi4   = (uint32_t)z[15] >> 1;
	s.blend = s.blend_last;
	*state  = s;
}

void BR_ISR_CODE br_crypto_e0_next(br_e0_t *state, uint8_t *out_ks, size_t len_bytes)
{
	e0_run(state, out_ks, len_bytes);
}

void br_crypto_e0_keystream(const uint8_t kc_prime[16], const uint8_t master_bd_addr[6], uint32_t clk,
		uint8_t *out_ks, size_t len_bytes)
{
	br_e0_t s;
	br_crypto_e0_init();
	br_crypto_e0_start(kc_prime, master_bd_addr, clk, &s);
	e0_run(&s, out_ks, len_bytes);
}

BR_HOT void br_crypto_e0_xor(const uint8_t kc_prime[16], const uint8_t master_bd_addr[6], uint32_t clk,
		uint8_t *data, size_t len_bytes)
{
	uint8_t ks[256];
	if (len_bytes > sizeof(ks)) {
		len_bytes = sizeof(ks); /* more than any packet has */
	}
	br_crypto_e0_keystream(kc_prime, master_bd_addr, clk, ks, len_bytes);
	for (size_t i = 0; i < len_bytes; i++) {
		data[i] ^= ks[i];
	}
}

/* ================= SHA-256 ================= */

typedef struct {
	uint32_t h[8];
	uint8_t  block[64];
	uint32_t len; /* octets so far */
} sha_t;

static inline uint32_t ror(uint32_t v, uint8_t n)
{
	return (v >> n) | (v << (32u - n));
}

/* One block. The schedule is kept in 16 words, each replaced by the one 16 steps on. */
static void sha_block(uint32_t h[8], const uint8_t block[64])
{
	static const uint32_t k[64] = {
		0x428A2F98u, 0x71374491u, 0xB5C0FBCFu, 0xE9B5DBA5u, 0x3956C25Bu, 0x59F111F1u, 0x923F82A4u, 0xAB1C5ED5u,
		0xD807AA98u, 0x12835B01u, 0x243185BEu, 0x550C7DC3u, 0x72BE5D74u, 0x80DEB1FEu, 0x9BDC06A7u, 0xC19BF174u,
		0xE49B69C1u, 0xEFBE4786u, 0x0FC19DC6u, 0x240CA1CCu, 0x2DE92C6Fu, 0x4A7484AAu, 0x5CB0A9DCu, 0x76F988DAu,
		0x983E5152u, 0xA831C66Du, 0xB00327C8u, 0xBF597FC7u, 0xC6E00BF3u, 0xD5A79147u, 0x06CA6351u, 0x14292967u,
		0x27B70A85u, 0x2E1B2138u, 0x4D2C6DFCu, 0x53380D13u, 0x650A7354u, 0x766A0ABBu, 0x81C2C92Eu, 0x92722C85u,
		0xA2BFE8A1u, 0xA81A664Bu, 0xC24B8B70u, 0xC76C51A3u, 0xD192E819u, 0xD6990624u, 0xF40E3585u, 0x106AA070u,
		0x19A4C116u, 0x1E376C08u, 0x2748774Cu, 0x34B0BCB5u, 0x391C0CB3u, 0x4ED8AA4Au, 0x5B9CCA4Fu, 0x682E6FF3u,
		0x748F82EEu, 0x78A5636Fu, 0x84C87814u, 0x8CC70208u, 0x90BEFFFAu, 0xA4506CEBu, 0xBEF9A3F7u, 0xC67178F2u,
	};
	uint32_t w[16], v[8];
	memcpy(v, h, sizeof(v));
	for (uint8_t t = 0; t < 64u; t++) {
		uint32_t *const now = &w[t & 15u];
		if (t < 16u) {
			const uint8_t *const b = &block[4u * t];
			*now = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
		} else {
			const uint32_t x = w[(t + 1u) & 15u], y = w[(t + 14u) & 15u];
			*now += (ror(x, 7u) ^ ror(x, 18u) ^ (x >> 3)) + w[(t + 9u) & 15u] + (ror(y, 17u) ^ ror(y, 19u) ^ (y >> 10));
		}
		/* a to h are v[-t], v[1 - t] .. : instead of moving them all, the names move */
		const uint8_t  at = (uint8_t)(64u - t);
#define V(i) v[(at + (i)) & 7u]
		const uint32_t a = V(0u), e = V(4u);
		const uint32_t t1 = V(7u) + (ror(e, 6u) ^ ror(e, 11u) ^ ror(e, 25u)) + (V(6u) ^ (e & (V(5u) ^ V(6u)))) + k[t] + *now;
		V(3u) += t1;
		V(7u)  = t1 + (ror(a, 2u) ^ ror(a, 13u) ^ ror(a, 22u)) + ((a & V(1u)) | (V(2u) & (a | V(1u))));
#undef V
	}
	for (uint8_t i = 0; i < 8u; i++) {
		h[i] += v[i];
	}
}

static void sha_begin(sha_t *s)
{
	static const uint32_t h0[8] = {
		0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au, 0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u,
	};
	memcpy(s->h, h0, sizeof(h0));
	s->len = 0u;
}

static void sha_octet(sha_t *s, uint8_t v)
{
	s->block[s->len++ & 63u] = v;
	if ((s->len & 63u) == 0u) {
		sha_block(s->h, s->block);
	}
}

static void sha_add(sha_t *s, const uint8_t *data, size_t len)
{
	while (len-- > 0u) {
		sha_octet(s, *data++);
	}
}

/* A number that is stored with its least significant octet first: the functions of section 7 want the most significant
 * one first. */
static void sha_add_number(sha_t *s, const uint8_t *le, size_t len)
{
	while (len > 0u) {
		sha_octet(s, le[--len]);
	}
}

static void sha_end(sha_t *s, uint8_t out32[32])
{
	const uint32_t octets = s->len;
	sha_octet(s, 0x80u);
	while ((s->len & 63u) != 56u) {
		sha_octet(s, 0u);
	}
	for (uint8_t i = 0; i < 3u; i++) { /* the length in bits, 64 of them; the upper 24 are 0 for what comes here */
		sha_octet(s, 0u);
	}
	sha_octet(s, (uint8_t)(octets >> 29));
	for (uint8_t i = 0; i < 4u; i++) {
		sha_octet(s, (uint8_t)((octets << 3) >> (24u - 8u * i)));
	}
	for (uint8_t i = 0; i < 32u; i++) {
		out32[i] = (uint8_t)(s->h[i >> 2] >> (24u - 8u * (i & 3u)));
	}
}

void br_sha256(const uint8_t *data, size_t len, uint8_t out32[32])
{
	sha_t s;
	sha_begin(&s);
	sha_add(&s, data, len);
	sha_end(&s, out32);
}

/* ================= Secure Simple Pairing and Secure Connections (section 7) =================
 *
 * Each function is HMAC-SHA-256 with one number as the key over a row of others: hmac_begin, sha_add_number for each,
 * hmac_end. Keys have at most 32 octets. */

typedef struct {
	sha_t   sha;
	uint8_t key[BR_SSP_W_MAX]; /* most significant octet first */
	uint8_t key_len;
} hmac_t;

static void hmac_pad(const hmac_t *m, sha_t *s, uint8_t pad)
{
	sha_begin(s);
	for (uint8_t i = 0; i < 64u; i++) {
		sha_octet(s, (uint8_t)((i < m->key_len ? m->key[i] : 0u) ^ pad));
	}
}

static sha_t *hmac_begin(hmac_t *m, const uint8_t *key_le, size_t key_len)
{
	m->key_len = (uint8_t)(key_len > BR_SSP_W_MAX ? BR_SSP_W_MAX : key_len);
	for (uint8_t i = 0; i < m->key_len; i++) {
		m->key[i] = key_le[m->key_len - 1u - i];
	}
	hmac_pad(m, &m->sha, 0x36u);
	return &m->sha;
}

static void hmac_end(hmac_t *m, uint8_t mac[32])
{
	sha_end(&m->sha, mac);
	hmac_pad(m, &m->sha, 0x5Cu);
	sha_add(&m->sha, mac, 32u);
	sha_end(&m->sha, mac);
}

/* octets at to at + len - 1 of a result as a number of ours, the least significant octet first */
static void number_from(const uint8_t mac[32], uint8_t at, uint8_t len, uint8_t *out_le)
{
	for (uint8_t i = 0; i < len; i++) {
		out_le[i] = mac[at + len - 1u - i];
	}
}

void br_ssp_f1(const uint8_t *u, const uint8_t *v, size_t w, const uint8_t x[16], uint8_t z, uint8_t out_c[16])
{
	hmac_t  m;
	uint8_t mac[32];
	sha_t *const s = hmac_begin(&m, x, 16u);
	sha_add_number(s, u, w);
	sha_add_number(s, v, w);
	sha_octet(s, z);
	hmac_end(&m, mac);
	number_from(mac, 0u, 16u, out_c);
}

uint32_t br_ssp_g(const uint8_t *u, const uint8_t *v, size_t w, const uint8_t x[16], const uint8_t y[16])
{
	sha_t   s;
	uint8_t d[32];
	sha_begin(&s);
	sha_add_number(&s, u, w);
	sha_add_number(&s, v, w);
	sha_add_number(&s, x, 16u);
	sha_add_number(&s, y, 16u);
	sha_end(&s, d);
	return ((uint32_t)d[28] << 24) | ((uint32_t)d[29] << 16) | ((uint32_t)d[30] << 8) | d[31];
}

void br_ssp_f2(const uint8_t *dhkey, size_t w, const uint8_t n1[16], const uint8_t n2[16],
		const uint8_t addr1[6], const uint8_t addr2[6], uint8_t out_link_key[16])
{
	hmac_t  m;
	uint8_t mac[32];
	sha_t *const s = hmac_begin(&m, dhkey, w);
	sha_add_number(s, n1, 16u);
	sha_add_number(s, n2, 16u);
	sha_add(s, (const uint8_t *)"btlk", 4u);
	sha_add_number(s, addr1, 6u);
	sha_add_number(s, addr2, 6u);
	hmac_end(&m, mac);
	number_from(mac, 0u, 16u, out_link_key);
}

void br_ssp_f3(const uint8_t *dhkey, size_t w, const uint8_t n1[16], const uint8_t n2[16],
		const uint8_t r[16], const uint8_t iocap[3],
		const uint8_t addr1[6], const uint8_t addr2[6], uint8_t out_e[16])
{
	hmac_t  m;
	uint8_t mac[32];
	sha_t *const s = hmac_begin(&m, dhkey, w);
	sha_add_number(s, n1, 16u);
	sha_add_number(s, n2, 16u);
	sha_add_number(s, r, 16u);
	sha_add_number(s, iocap, 3u);
	sha_add_number(s, addr1, 6u);
	sha_add_number(s, addr2, 6u);
	hmac_end(&m, mac);
	number_from(mac, 0u, 16u, out_e);
}

#if SOFTBR_WITH_SECURE_CONNECTIONS
void br_sc_h4_h5(const uint8_t link_key[16], const uint8_t addr_c[6], const uint8_t addr_p[6],
		const uint8_t rand_c[16], const uint8_t rand_p[16],
		uint8_t out_sres_c[4], uint8_t out_sres_p[4], uint8_t out_aco[8])
{
	hmac_t  m;
	uint8_t mac[32], device_key[16];
	sha_t *s = hmac_begin(&m, link_key, 16u); /* h4: the device authentication key */
	sha_add(s, (const uint8_t *)"btdk", 4u);
	sha_add_number(s, addr_c, 6u);
	sha_add_number(s, addr_p, 6u);
	hmac_end(&m, mac);
	number_from(mac, 0u, 16u, device_key);

	s = hmac_begin(&m, device_key, 16u); /* h5 */
	sha_add_number(s, rand_c, 16u);
	sha_add_number(s, rand_p, 16u);
	hmac_end(&m, mac);
	number_from(mac, 0u, 4u, out_sres_c);
	number_from(mac, 4u, 4u, out_sres_p);
	number_from(mac, 8u, 8u, out_aco);
}

void br_sc_h3(const uint8_t link_key[16], const uint8_t addr_c[6], const uint8_t addr_p[6],
		const uint8_t aco[8], uint8_t key_len, uint8_t out_key_be[16])
{
	hmac_t  m;
	uint8_t mac[32];
	sha_t *const s = hmac_begin(&m, link_key, 16u);
	sha_add(s, (const uint8_t *)"btak", 4u);
	sha_add_number(s, addr_c, 6u);
	sha_add_number(s, addr_p, 6u);
	sha_add_number(s, aco, 8u);
	hmac_end(&m, mac);
	for (uint8_t i = 0; i < 16u; i++) {
		out_key_be[i] = i < key_len ? mac[i] : 0u;
	}
}
#endif
