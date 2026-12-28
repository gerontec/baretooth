/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The codes of br_bits.h, which work on many bits at once, against the specification's samples and against shift
 * registers and polynomials written out bit by bit here.
 */
#include "br_air.h"
#include "br_bits.h"
#include "spec_util.h"

/* A check register as the specification draws it: taps without the highest power, bit 0 the lowest */
static uint32_t shift_register(uint32_t reg, uint8_t bits, uint32_t taps, uint32_t in)
{
	const uint32_t back = ((reg >> (bits - 1u)) ^ in) & 1u;
	return ((reg << 1) & ((1u << bits) - 1u)) ^ (back ? taps : 0u);
}

static uint32_t mirrored(uint32_t v, uint8_t bits)
{
	uint32_t r = 0u;
	for (uint8_t i = 0; i < bits; i++) {
		r |= ((v >> i) & 1u) << (bits - 1u - i);
	}
	return r;
}

static int test_checks(void)
{
	for (size_t i = 0; i < COUNT(k_hec); i++) {
		CHECK(br_hec_compute(k_hec[i].header, k_hec[i].uap) == k_hec[i].hec, "HEC sample %zu", i);
	}
	const uint16_t crc = br_crc16_compute(k_crc_data, sizeof(k_crc_data), k_crc_uap);
	CHECK((crc & 0xFFu) == k_crc[0] && (crc >> 8) == k_crc[1], "the CRC sample: %04x", crc);

	/* HEC: every header with every UAP */
	for (uint32_t uap = 0; uap < 256u; uap++) {
		for (uint32_t h = 0; h < 1024u; h++) {
			uint32_t reg = uap;
			for (uint8_t i = 0; i < 10u; i++) {
				reg = shift_register(reg, 8u, 0xA7u, h >> i);
			}
			CHECK(br_hec_compute((uint16_t)h, (uint8_t)uap) == mirrored(reg, 8u), "HEC of %03x with UAP %02x", h, uap);
		}
	}
	/* CRC: every length, in octets and in words */
	uint64_t s = 1u;
	for (uint32_t n = 0; n <= 200u; n++) {
		for (int again = 0; again < 20; again++) {
			uint32_t w[51];
			rnd_fill(&s, w, sizeof(w));
			const uint8_t *const b = (const uint8_t *)w, uap = (uint8_t)rnd32(&s);
			uint32_t reg = uap;
			for (uint32_t i = 0; i < 8u * n; i++) {
				reg = shift_register(reg, 16u, 0x1021u, bit_of(b, i));
			}
			CHECK(br_crc16_compute(b, n, uap) == mirrored(reg, 16u), "CRC of %u octets", n);
			CHECK(br_crc16_words(br_rev8(uap) << 8, w, n) == mirrored(reg, 16u), "CRC of %u octets in words", n);
		}
	}
	return 0;
}

static int test_whitening(void)
{
	br_white_t w;
	br_white_begin(&w, 0x7Fu);
	uint32_t now = 0u;
	for (size_t i = 0; i < strlen(k_white); i++) {
		now = (i & 31u) == 0u ? br_white_32(&w) : now >> 1;
		CHECK((now & 1u) == (uint32_t)(k_white[i] - '0'), "whitening sample, bit %zu", i);
	}
	for (uint32_t seed = 0; seed < 128u; seed++) {
		/* x^7 + x^4 + 1, the output from the highest place */
		uint32_t reg = seed, bits[12] = { 0 };
		for (uint32_t i = 0; i < 32u * COUNT(bits); i++) {
			bits[i >> 5] |= ((reg >> 6) & 1u) << (i & 31u);
			reg = shift_register(reg, 7u, 0x11u, 0u);
		}
		br_white_begin(&w, (uint8_t)seed);
		for (size_t i = 0; i < COUNT(bits); i++) {
			CHECK(br_white_32(&w) == bits[i], "whitening from %02x, word %zu", seed, i);
		}
		br_white_begin(&w, (uint8_t)seed);
		CHECK(br_white_header(&w) == (bits[0] & 0x3FFFFu), "whitening of a header from %02x", seed);
		for (size_t i = 0; i + 1u < COUNT(bits); i++) {
			CHECK(br_white_32(&w) == ((bits[i] >> 18) | (bits[i + 1u] << 14)), "whitening after a header from %02x", seed);
		}
	}
	return 0;
}

/* 5 parity bits by dividing: x^5 + x^4 + x^2 + 1, the first information bit the highest power */
static uint32_t parity_by_division(uint32_t info10)
{
	uint32_t reg = 0u;
	for (uint8_t i = 0; i < 10u; i++) {
		reg = shift_register(reg, 5u, 0x15u, info10 >> i);
	}
	return mirrored(reg, 5u);
}

static int test_codes(void)
{
	for (size_t i = 0; i < COUNT(k_fec23); i++) {
		const uint32_t code = br_fec23_encode(k_fec23[i].data);
		for (uint8_t k = 0; k < 15u; k++) {
			CHECK(((code >> k) & 1u) == (uint32_t)(k_fec23[i].air[k] - '0'), "2/3 code of %03x, bit %u", k_fec23[i].data, k);
		}
	}
	for (uint32_t v = 0; v < 1024u; v++) {
		const uint32_t code = v | (parity_by_division(v) << 10);
		bool fixed;
		CHECK(br_fec23_encode(v) == code && br_fec23_encode_block10((uint16_t)v) == code, "2/3 code of %03x", v);
		CHECK(br_fec23_decode(code, &fixed) == v && !fixed, "2/3 code of %03x back", v);
		for (uint8_t k = 0; k < 15u; k++) {
			CHECK(br_fec23_decode(code ^ (1u << k), &fixed) == v && fixed, "2/3 code of %03x with bit %u wrong", v, k);
			for (uint8_t j = 0; j < k; j++) { /* two wrong bits are never taken for one */
				CHECK(br_fec23_decode(code ^ (1u << k) ^ (1u << j), &fixed) == ((code ^ (1u << k) ^ (1u << j)) & 0x3FFu) && !fixed,
				      "2/3 code of %03x with bits %u and %u wrong", v, k, j);
			}
		}
	}
	for (uint32_t v = 0; v < 64u; v++) {
		uint32_t want = 0u, differ;
		for (uint8_t i = 0; i < 6u; i++) {
			want |= ((v >> i) & 1u) * (7u << (3u * i));
		}
		CHECK(br_fec13_encode6(v) == want, "1/3 code of %02x", v);
		for (uint32_t wrong = 0; wrong < 4096u; wrong++) { /* at most one of each three */
			uint32_t air = want, any = 0u;
			for (uint8_t i = 0; i < 6u; i++) {
				const uint32_t which = (wrong >> (2u * i)) & 3u;
				air ^= which < 3u ? 1u << (3u * i + which) : 0u;
				any |= which < 3u ? 1u << (3u * i) : 0u;
			}
			CHECK(br_fec13_decode18(air, &differ) == v && differ == any, "1/3 code of %02x, errors %03x", v, wrong);
		}
	}
	return 0;
}

int main(void)
{
	if (test_checks() != 0 || test_whitening() != 0 || test_codes() != 0) {
		return 1;
	}
	printf("test_bits PASS\n");
	return 0;
}
