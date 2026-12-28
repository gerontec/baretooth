/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * What happens to the bits of a packet on their way to the air and back (Core Spec Vol 2 Part B 7): header check (HEC),
 * payload check (CRC), whitening and the two error correcting codes. In line, because the packets are made by tasks
 * (br_air.c) and by the radio interrupt (br_fast.c), and the interrupt may call nothing in flash.
 *
 * Bit 0 of a value is the first on the air, and check registers are mirrored to fit that. The checks take many bits in
 * one go: with p(x) the taps of the polynomial without its 1, the quotient of what comes in is
 * in / (1 + p) = in * (1 + p) * (1 + p^2) * (1 + p^4) * .., where each factor is a few shifts because squaring p doubles
 * its exponents, and the series ends when the lowest exponent is past the word.
 */
#pragma once

#include "br_proto.h"

#include <stddef.h>

/* ---- HEC: x^8 + x^7 + x^5 + x^2 + x + 1 over the 10 header bits, starting from the UAP ---- */

/* Bit order of a byte turned round */
BR_ALWAYS_INLINE uint32_t br_rev8(uint32_t v)
{
	v = ((v & 0x0Fu) << 4) | ((v >> 4) & 0x0Fu);
	v = ((v & 0x33u) << 2) | ((v >> 2) & 0x33u);
	return ((v & 0x55u) << 1) | ((v >> 1) & 0x55u);
}

/* The HEC as it goes out after the header; init: br_rev8(UAP). In one place in RAM (br_air.c), for all who need it. */
uint32_t br_hec10(uint32_t hdr10, uint32_t init);
BR_ALWAYS_INLINE uint32_t br_hec10_inline(uint32_t hdr10, uint32_t init)
{
	uint32_t q = hdr10 ^ init; /* p = x + x^3 + x^6 + x^7 + x^8 */
	q ^= (q << 1) ^ (q << 3) ^ (q << 6) ^ (q << 7) ^ (q << 8);
	q ^= (q << 2) ^ (q << 6);
	q ^= q << 4;
	q = (q ^ (q << 8)) & 0x3FFu;
	return ((q >> 9) ^ (q >> 7) ^ (q >> 4) ^ (q >> 3) ^ (q >> 2)) & 0xFFu;
}

/* ---- CRC: x^16 + x^12 + x^5 + 1 over the payload, starting from br_rev8(UAP) << 8 ---- */

BR_ALWAYS_INLINE uint32_t br_crc16_8(uint32_t crc, uint32_t octet)
{
	uint32_t q = (crc ^ octet) & 0xFFu;
	q = (q ^ (q << 4)) & 0xFFu;
	return (crc >> 8) ^ (q >> 4) ^ (q << 3) ^ (q << 8);
}

BR_ALWAYS_INLINE uint32_t br_crc16_32(uint32_t crc, uint32_t word)
{
	uint32_t q = crc ^ word; /* p = x^4 + x^11 + x^16 */
	q ^= (q << 4) ^ (q << 11) ^ (q << 16);
	q ^= (q << 8) ^ (q << 22);
	q ^= q << 16;
	return (q >> 16) ^ (q >> 21) ^ (q >> 28);
}

/* Over n bytes in words (the first byte lowest, as these processors have it) */
BR_ALWAYS_INLINE uint32_t br_crc16_words(uint32_t crc, const uint32_t *w, uint32_t n)
{
	for (; n >= 4u; n -= 4u) {
		crc = br_crc16_32(crc, *w++);
	}
	for (uint32_t i = 0; i < n; i++) {
		crc = br_crc16_8(crc, (*w >> (8u * i)) & 0xFFu);
	}
	return crc;
}

/* ---- Whitening: x^7 + x^4 + 1 ----
 *
 * Each bit is the sum of those 7 and 3 before it, and because x^57 + x^18 + 1 is a multiple of the polynomial, also of
 * those 57 and 39 before it: a whole word at a time from the 64 bits before. */

/* The first 64 bits for a register with only bit 0, 1 .. 6 set: the sum of the rows of its bits is what it gives. In RAM;
 * test_bits.c works them out again. */
extern const uint32_t br_white_rows[7][2];

typedef struct {
	uint32_t now, next;
} br_white_t;

/* The seed is the register at the packet header's first bit: 1 above the six clock bits, or 1 1 above X. */
static inline uint8_t br_whiten_seed_clk(uint32_t clk)
{
	return (uint8_t)(0x40u | ((clk >> 1) & 0x3Fu));
}
static inline uint8_t br_whiten_seed_x(uint8_t x5)
{
	return (uint8_t)(0x60u | (x5 & 0x1Fu));
}

BR_ALWAYS_INLINE void br_white_begin(br_white_t *w, uint8_t seed7)
{
	uint32_t now = 0u, next = 0u;
	for (uint8_t i = 0; i < 7u; i++) {
		if ((seed7 >> i) & 1u) {
			now  ^= br_white_rows[i][0];
			next ^= br_white_rows[i][1];
		}
	}
	w->now  = now;
	w->next = next;
}

BR_ALWAYS_INLINE uint32_t br_white_after(const br_white_t *w)
{
	return ((w->now >> 7) | (w->next << 25)) ^ ((w->now >> 25) | (w->next << 7));
}

/* The next 32 bits */
BR_ALWAYS_INLINE uint32_t br_white_32(br_white_t *w)
{
	const uint32_t out = w->now, after = br_white_after(w);
	w->now  = w->next;
	w->next = after;
	return out;
}

/* The first 18 are for the header and its HEC; the payload goes on from there. */
BR_ALWAYS_INLINE uint32_t br_white_header(br_white_t *w)
{
	const uint32_t out = w->now & 0x3FFFFu, after = br_white_after(w);
	w->now  = (w->now >> 18) | (w->next << 14);
	w->next = (w->next >> 18) | (after << 14);
	return out;
}

/* ---- Rate 1/3 code: each header bit three times ---- */

/* Six bits, each followed by two empty places, and back */
BR_ALWAYS_INLINE uint32_t br_every_third(uint32_t v)
{
	v = (v | (v << 8)) & 0x0300Fu;
	v = (v | (v << 4)) & 0x030C3u;
	return (v | (v << 2)) & 0x09249u;
}
BR_ALWAYS_INLINE uint32_t br_from_every_third(uint32_t v)
{
	v &= 0x09249u;
	v = (v | (v >> 2)) & 0x030C3u;
	v = (v | (v >> 4)) & 0x0300Fu;
	return (v | (v >> 8)) & 0x3Fu;
}

/* Six bits to 18 */
BR_ALWAYS_INLINE uint32_t br_fec13_encode6(uint32_t v)
{
	return br_every_third(v & 0x3Fu) * 7u;
}
/* 18 to six by majority; *differ has a bit set for each three that were not all the same */
BR_ALWAYS_INLINE uint32_t br_fec13_decode18(uint32_t v, uint32_t *differ)
{
	const uint32_t a = v, b = v >> 1, c = v >> 2;
	*differ = ((a ^ b) | (a ^ c)) & 0x09249u;
	return br_from_every_third((a & b) | (c & (a | b)));
}

/* ---- Rate 2/3 code: 5 parity bits after 10 of information, x^5 + x^4 + x^2 + 1 ---- */

/* The parity of information bits 0..4 and 5..9, and which information bit is wrong by the difference of the parities
 * (0: none, or one of the parity bits, or too many). In RAM, for the interrupt; test_bits.c works them out again. */
extern const uint8_t  br_fec23_low[32], br_fec23_high[32];
extern const uint16_t br_fec23_wrong[32];

BR_ALWAYS_INLINE uint32_t br_fec23_parity(uint32_t info10)
{
	return (uint32_t)br_fec23_low[info10 & 0x1Fu] ^ br_fec23_high[(info10 >> 5) & 0x1Fu];
}
BR_ALWAYS_INLINE uint32_t br_fec23_encode(uint32_t info10)
{
	return (info10 & 0x3FFu) | (br_fec23_parity(info10) << 10);
}
/* The information of 15 bits; *fixed is set if one of them was wrong. */
BR_ALWAYS_INLINE uint32_t br_fec23_decode(uint32_t code15, bool *fixed)
{
	const uint32_t differ = ((code15 >> 10) & 0x1Fu) ^ br_fec23_parity(code15);
	const uint32_t wrong  = br_fec23_wrong[differ];
	*fixed = wrong != 0u || (differ != 0u && (differ & (differ - 1u)) == 0u);
	return (code15 & 0x3FFu) ^ wrong;
}
