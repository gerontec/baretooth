/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * br_crypto.c: all the specification's samples of E1, E21, E22, E3, E0 and the shortened encryption keys; SAFER+ with
 * random numbers against a version written straight from its description; SHA-256 and the functions made of it against
 * Python's (ssp_reference.py). The host's test_secure.cpp has more of the latter.
 */
#include "br_crypto.h"
#include "spec_util.h"

/* ---- Samples ---- */

static int test_key_samples(void)
{
	uint8_t rand[16], addr[6], key[16], want[16], got[16], sres[4], aco[12], want_sres[4], want_aco[12], pin[16];
	for (size_t i = 0; i < COUNT(k_e1); i++) {
		from_hex(k_e1[i].rand, rand, 0);
		from_hex(k_e1[i].address, addr, 0);
		from_hex(k_e1[i].key, key, 0);
		from_hex(k_e1[i].sres, want_sres, 0);
		from_hex(k_e1[i].aco, want_aco, 0);
		br_crypto_e1(key, rand, addr, sres, aco);
		CHECK(memcmp(sres, want_sres, 4u) == 0 && memcmp(aco, want_aco, 12u) == 0, "E1, sample %zu", i);
	}
	for (size_t i = 0; i < COUNT(k_e21); i++) {
		from_hex(k_e21[i].rand, rand, 0);
		from_hex(k_e21[i].address, addr, 0);
		from_hex(k_e21[i].key, want, 0);
		br_crypto_e21(rand, addr, got);
		CHECK(memcmp(got, want, 16u) == 0, "E21, sample %zu", i);
	}
	for (size_t i = 0; i < COUNT(k_e22); i++) {
		from_hex(k_e22[i].rand, rand, 0);
		const size_t n = from_hex(k_e22[i].pin, pin, 0);
		memset(addr, (int)i, sizeof(addr));
		from_hex(k_e22[i].address, addr, 0);
		from_hex(k_e22[i].key, want, 0);
		br_crypto_e22(pin, (uint8_t)n, rand, addr, got);
		CHECK(memcmp(got, want, 16u) == 0, "E22, sample %zu", i);
	}
	for (size_t i = 0; i < COUNT(k_e3); i++) {
		from_hex(k_e3[i].rand, rand, 0);
		from_hex(k_e3[i].aco, aco, 0);
		from_hex(k_e3[i].key, key, 0);
		from_hex(k_e3[i].kc, want, 0);
		br_crypto_e3(key, rand, aco, got);
		CHECK(memcmp(got, want, 16u) == 0, "E3, sample %zu", i);
	}
	for (size_t i = 0; i < COUNT(k_kc_prime); i++) {
		from_hex(k_kc_prime[i].kc, key, 1);
		from_hex(k_kc_prime[i].kc_prime, want, 1);
		br_crypto_kc_prime(key, k_kc_prime[i].octets, got);
		CHECK(memcmp(got, want, 16u) == 0, "an encryption key of %u octets", k_kc_prime[i].octets);
	}
	return 0;
}

static int test_e0(void)
{
	uint8_t kc[16], addr[6], ck[4], want[16], got[256], data[258], first[256];
	for (size_t i = 0; i < COUNT(k_e0); i++) {
		from_hex(k_e0[i].kc_prime, kc, 0);
		from_hex(k_e0[i].address, addr, 0);
		from_hex(k_e0[i].clock, ck, 0); /* CLK 1 to 26 */
		const size_t   n   = from_hex(k_e0[i].stream, want, 0);
		const uint32_t clk = (ck[0] | (uint32_t)ck[1] << 8 | (uint32_t)ck[2] << 16 | (uint32_t)ck[3] << 24) << 1;
		br_crypto_e0_keystream(kc, addr, clk, got, n);
		CHECK(memcmp(got, want, n) == 0, "key stream, sample %zu", i);
	}
	/* every length and place in memory: a part of the whole stream, and nothing around it changes */
	uint64_t s = 17u;
	for (uint32_t n = 0; n <= 256u; n++) {
		const uint32_t clk = rnd32(&s) & 0xFFFFFFFu;
		rnd_fill(&s, kc, sizeof(kc));
		rnd_fill(&s, addr, sizeof(addr));
		br_crypto_e0_keystream(kc, addr, clk, first, 256u);
		memset(got, 0xA5, sizeof(got));
		br_crypto_e0_keystream(kc, addr, clk, got, n);
		CHECK(memcmp(got, first, n) == 0 && (n == 256u || got[n] == 0xA5u), "%u bytes of the key stream", n);
		br_e0_t state; /* the first n bytes and then the rest */
		br_crypto_e0_start(kc, addr, clk, &state);
		br_crypto_e0_next(&state, got, n);
		br_crypto_e0_next(&state, &got[n], 256u - n);
		CHECK(memcmp(got, first, 256u) == 0, "the key stream in two pieces, %u bytes first", n);
		for (uint32_t at = 0; at < 3u; at++) {
			memset(data, 0x3C, sizeof(data));
			br_crypto_e0_xor(kc, addr, clk, &data[at], n <= 256u - at ? n : 256u - at);
			for (uint32_t i = 0; i < sizeof(data); i++) {
				const uint8_t ks = i >= at && i - at < n && i < 256u ? first[i - at] : 0u;
				CHECK(data[i] == (0x3Cu ^ ks), "%u bytes encrypted at %u", n, at);
			}
		}
	}
	return 0;
}

/* ---- SAFER+ from its description (Core Spec Vol 2 Part H 6.2 to 6.4) ---- */

static uint8_t g_exp[256], g_log[256];

static uint8_t mix(uint8_t i, uint8_t a, uint8_t b, int turned) /* XOR for octets 0, 3, 4, 7 .., else addition */
{
	const int is_xor = (i & 3u) == 0u || (i & 3u) == 3u;
	return (uint8_t)(is_xor != turned ? a ^ b : a + b);
}

/* Ar (hash 0) and A'r (1); key and block with the least significant octet at 0, as everywhere in that chapter */
static void safer(const uint8_t key[16], const uint8_t in[16], int hash, uint8_t x[16])
{
	static const uint8_t armenian[16] = { 8, 11, 12, 15, 2, 1, 6, 5, 10, 9, 14, 13, 0, 7, 4, 3 };
	uint8_t k[18][16], reg[17];
	memcpy(reg, key, 16u);
	reg[16] = 0u;
	for (int i = 0; i < 16; i++) {
		reg[16] ^= key[i];
	}
	for (uint32_t p = 1; p <= 17u; p++) {
		for (uint32_t i = 0; i < 16u; i++) {
			k[p][i] = (uint8_t)(reg[(p - 1u + i) % 17u] + (p > 1u ? g_exp[g_exp[(17u * p + i + 1u) & 255u]] : 0u));
		}
		for (int i = 0; i < 17; i++) {
			reg[i] = (uint8_t)(reg[i] << 3 | reg[i] >> 5);
		}
	}
	memcpy(x, in, 16u);
	for (int r = 1; r <= 8; r++) {
		uint8_t t[16];
		for (uint8_t i = 0; hash && r == 3 && i < 16u; i++) {
			x[i] = mix(i, x[i], in[i], 0);
		}
		for (uint8_t i = 0; i < 16u; i++) {
			const uint8_t v = mix(i, x[i], k[2 * r - 1][i], 0);
			x[i] = mix(i, ((i & 3u) == 0u || (i & 3u) == 3u) ? g_exp[v] : g_log[v], k[2 * r][i], 1);
		}
		for (int layer = 0; layer < 4; layer++) {
			for (int i = 0; i < 16; i++) {
				t[i] = layer > 0 ? x[armenian[i]] : x[i];
			}
			for (int i = 0; i < 16; i += 2) {
				x[i]     = (uint8_t)(2u * t[i] + t[i + 1]);
				x[i + 1] = (uint8_t)(t[i] + t[i + 1]);
			}
		}
	}
	for (uint8_t i = 0; i < 16u; i++) {
		x[i] = mix(i, x[i], k[17][i], 0);
	}
}

static int test_safer(void)
{
	for (uint32_t i = 0, v = 1u; i < 256u; i++, v = v * 45u % 257u) { /* 45^i mod 257, 256 as 0 */
		g_exp[i]          = (uint8_t)v;
		g_log[(uint8_t)v] = (uint8_t)i;
	}
	static const uint8_t offset[16] = { 233, 229, 223, 193, 179, 167, 149, 131, 233, 229, 223, 193, 179, 167, 149, 131 };
	uint64_t s = 1999u;
	for (int n = 0; n < 5000; n++) {
		uint8_t key[16], rand[16], addr[6], sres[4], aco[12], a[16], b[16], turned[16];
		rnd_fill(&s, key, sizeof(key));
		rnd_fill(&s, rand, sizeof(rand));
		rnd_fill(&s, addr, sizeof(addr));
		safer(key, rand, 0, a);
		for (int i = 0; i < 16; i++) {
			b[i]      = (uint8_t)((a[i] ^ rand[i]) + addr[i % 6]);
			turned[i] = (uint8_t)((i & 1) != (i > 7) ? key[i] ^ offset[i] : key[i] + offset[i]);
		}
		safer(turned, b, 1, a);
		br_crypto_e1(key, rand, addr, sres, aco);
		CHECK(memcmp(sres, a, 4u) == 0 && memcmp(aco, &a[4], 12u) == 0, "E1 with random numbers");
		memcpy(b, rand, 16u);
		b[15] ^= 6u;
		for (int i = 0; i < 16; i++) {
			key[i] = addr[i % 6];
		}
		safer(b, key, 1, a);
		uint8_t got[16];
		br_crypto_e21(rand, addr, got);
		CHECK(memcmp(got, a, 16u) == 0, "E21 with random numbers");
	}
	return 0;
}

/* ---- SHA-256 ---- */

static int same_digest(const uint8_t d[32], const char *hex)
{
	uint8_t want[32];
	return from_hex(hex, want, 0) == 32u && memcmp(d, want, 32u) == 0;
}

static int test_hashes(void)
{
	/* FIPS 180-4's examples, and all lengths up to 299 */
	uint8_t d[32], all[300][32], up[300];
	br_sha256((const uint8_t *)"abc", 3u, d);
	CHECK(same_digest(d, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "SHA-256 of abc");
	br_sha256((const uint8_t *)"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56u, d);
	CHECK(same_digest(d, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "SHA-256 of two blocks");
	for (uint32_t n = 0; n < 300u; n++) {
		up[n] = (uint8_t)n;
		br_sha256(up, n, all[n]);
	}
	br_sha256(&all[0][0], sizeof(all), d);
	CHECK(same_digest(d, "df90175783c44235cf6aefd935a2c2747f42399416d16789ece339f1fd26d835"), "SHA-256 of 0 to 299 bytes");

	uint64_t s = 0x9E3779B97F4A7C15u;
	for (int k = 0; k < 2; k++) {
		const size_t w = k ? 32u : 24u; /* P-192, P-256 */
		static uint8_t seen[200u * 84u];
		uint8_t *q = seen;
		for (int n = 0; n < 200; n++) {
			uint8_t u[32], v[32], x[16], y[16], r[16], io[3], a1[6], a2[6], z;
			rnd_fill(&s, u, w);
			rnd_fill(&s, v, w);
			rnd_fill(&s, x, 16u);
			rnd_fill(&s, y, 16u);
			rnd_fill(&s, r, 16u);
			rnd_fill(&s, io, 3u);
			rnd_fill(&s, a1, 6u);
			rnd_fill(&s, a2, 6u);
			rnd_fill(&s, &z, 1u);
			br_ssp_f1(u, v, w, x, z, q);
			const uint32_t g = br_ssp_g(u, v, w, x, y);
			q += 16;
			for (int i = 0; i < 4; i++) {
				*q++ = (uint8_t)(g >> (8 * i));
			}
			br_ssp_f2(u, w, x, y, a1, a2, q);
			q += 16;
			br_ssp_f3(u, w, x, y, r, io, a1, a2, q);
			q += 16;
			br_sc_h4_h5(r, a1, a2, x, y, q, q + 4, q + 8);
			br_sc_h3(r, a1, a2, q + 8, 16u, q + 16);
			q += 32;
		}
		br_sha256(seen, (size_t)(q - seen), d);
		CHECK(same_digest(d, k ? "e57a3e72f4834197e418de077fd871d2e3bcce4f13de98371cfba87a147726c0" : "e4d6b8fe57a0efd32d9647351a7e5e3795b2def3d5356e773805bb3f7c2c35d0"), "f1, g, f2, f3, h3, h4 and h5 with %zu octets", w);
	}
	return 0;
}

int main(void)
{
	if (test_key_samples() != 0 || test_e0() != 0 || test_safer() != 0 || test_hashes() != 0) {
		return 1;
	}
	printf("test_crypto PASS\n");
	return 0;
}
