/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The hop selection of Core Spec Vol 2 Part B 2.6, and the addresses and bit offsets of br_hop.h.
 *
 * All sequences come out of one box. It takes X (5 bits, the place in a run of 32 channels), Y1 (whether the channel is
 * for the answer) and the words A to E of the address:
 *
 *   ((X + A) mod 32) xor B  ->  a permutation of its 5 bits, controlled by D and C  ->  + E + F + 32 * Y1
 *
 * Modulo 79 that is a place in the list 0, 2, .. 78, 1, 3, .. 77. On a link bits 7 to 27 of the clock change A, C and D
 * and give F, elsewhere those are the address alone and F is 0: so the box takes "clk", 0 off a link.
 */
#include "br_hop.h"
#include "br_air.h"
#include "br_fast.h" /* BR_HOT, BR_ISR_CODE */
#include "br_proto.h"

#include <string.h>

#define CHANNELS 79u

/* Bits 0, 2, 4 .. 14 of v next to each other */
static inline uint32_t every_other_bit(uint32_t v)
{
	v &= 0x5555u;
	v = (v | (v >> 1)) & 0x3333u;
	v = (v | (v >> 2)) & 0x0F0Fu;
	return (v | (v >> 4)) & 0xFFu;
}

/* Bits i and j of z change places when bit 0 of on is set. */
static inline uint32_t butterfly(uint32_t z, uint8_t i, uint8_t j, uint32_t on)
{
	const uint32_t differ = ((z >> i) ^ (z >> j)) & on & 1u;
	return z ^ (differ << i) ^ (differ << j);
}

/* Which two for P13, P12 .. P0: i + 16 * j. In RAM, as the code that reads it. */
static const uint8_t BR_ISR_TABLE s_places[14] = {
	0x21, 0x30, 0x31, 0x42, 0x30, 0x41, 0x43, 0x20, 0x31, 0x40, 0x43, 0x21, 0x32, 0x10,
};

/* The sum at the end of the box, not yet modulo anything. In F, 16 * CLK[27:7] mod N, the modulo can wait as well. */
static BR_HOT uint32_t hop_sum(uint32_t ulap, uint32_t x, uint32_t y1, uint32_t clk)
{
	const uint32_t a = (ulap >> 23) ^ (clk >> 21);
	const uint32_t b = (ulap >> 19) & 0xFu;
	const uint32_t c = (every_other_bit(ulap) ^ (clk >> 16) ^ (0u - y1)) & 0x1Fu; /* A8, A6 .. A0; Y1 turns all of it */
	const uint32_t d = ((ulap >> 10) ^ (clk >> 7)) & 0x1FFu;
	const uint32_t e = every_other_bit(ulap >> 1) & 0x7Fu;                         /* A13, A11 .. A1 */

	const uint32_t p = d | (c << 9);
	uint32_t z = ((x + (a & 0x1Fu)) & 0x1Fu) ^ b;
	for (uint8_t k = 0; k < 14u; k++) {
		z = butterfly(z, s_places[k] & 0xFu, s_places[k] >> 4, p >> (13u - k));
	}
	return z + e + 32u * y1 + 16u * ((clk >> 7) & 0x1FFFFFu);
}

/* The list 0, 2, .. 78, 1, 3, .. 77 */
static inline uint8_t channel_at(uint32_t sum)
{
	const uint32_t k = sum % CHANNELS;
	return (uint8_t)(k < 40u ? 2u * k : 2u * k - CHANNELS);
}

/* ---- Search and page ---- */

/* Bits 12 to 16 of a clock: they move every 1.28 s */
static inline uint32_t slow_clock(uint32_t clk)
{
	return (clk >> 12) & 0x1Fu;
}

/* In a page and a search: from an ID or FHS (answer 0) or the answer to it (1) */
static uint8_t page_channel(uint32_t ulap, uint32_t x, uint32_t answer)
{
	return channel_at(hop_sum(ulap, x & 0x1Fu, answer, 0u));
}

uint8_t br_hop_train_chan_tx(uint32_t ulap, uint32_t clk_est, br_train_t train, uint8_t idx16, uint8_t *out_x)
{
	/* The 16 of a train follow each other from 8 before the estimate on (A, 24 being -8) or from 8 after it (B). */
	const uint32_t first = slow_clock(clk_est) + (train == BR_TRAIN_A ? 24u : 8u);
	const uint32_t x     = (first + (idx16 & 0xFu)) & 0x1Fu;
	if (out_x != NULL) {
		*out_x = (uint8_t)x;
	}
	return page_channel(ulap, x, 0u);
}

uint8_t br_hop_train_chan_rx(uint32_t ulap, uint8_t x)
{
	return page_channel(ulap, x, 1u);
}

uint8_t br_hop_master_page_rsp_tx(uint32_t ulap, uint32_t x_frozen, uint8_t n, uint8_t *out_x)
{
	const uint32_t x = (x_frozen + n) & 0x1Fu;
	if (out_x != NULL) {
		*out_x = (uint8_t)x;
	}
	return page_channel(ulap, x, 0u);
}

uint8_t br_hop_master_page_rsp_rx(uint32_t ulap, uint32_t x_frozen, uint8_t n)
{
	return page_channel(ulap, x_frozen + n, 1u);
}

uint8_t br_hop_page_scan(uint32_t ulap, uint32_t clkn)
{
	return page_channel(ulap, slow_clock(clkn), 0u);
}

uint8_t br_hop_inquiry_scan(uint32_t giac_ulap, uint32_t clkn, uint8_t n)
{
	return page_channel(giac_ulap, slow_clock(clkn) + n, 0u);
}

uint8_t br_hop_slave_page_rsp(uint32_t ulap, uint32_t clkn_frozen, uint8_t n)
{
	return page_channel(ulap, slow_clock(clkn_frozen) + n, (clkn_frozen >> 1) & 1u);
}

uint8_t br_hop_inquiry_rsp(uint32_t giac_ulap, uint32_t clkn_frozen, uint8_t n, uint8_t *out_x)
{
	const uint32_t x = (slow_clock(clkn_frozen) + n) & 0x1Fu;
	if (out_x != NULL) {
		*out_x = (uint8_t)x;
	}
	return page_channel(giac_ulap, x, 1u);
}

/* ---- On a link ---- */

BR_HOT uint8_t br_hop_connection_79(uint32_t ulap, uint32_t clk)
{
	return channel_at(hop_sum(ulap, (clk >> 2) & 0x1Fu, (clk >> 1) & 1u, clk & 0xFFFFFFFu));
}

bool br_afh_init(br_afh_state_t *afh, const uint8_t chan_map[10])
{
	memset(afh, 0, sizeof(*afh));
	memcpy(afh->map, chan_map, sizeof(afh->map));
	afh->map[9] &= 0x7Fu; /* 79 channels, 80 bits */
	uint8_t n = 0;
	for (uint8_t i = 0; i < CHANNELS; i++) {
		const uint8_t ch = channel_at(i);
		if ((afh->map[ch >> 3] >> (ch & 7u)) & 1u) {
			afh->bank[n++] = ch;
		}
	}
	afh->num_used = n;
	afh->enabled  = n >= 20u;
	return afh->enabled;
}

uint8_t br_hop_connection(uint32_t ulap, uint32_t clk, const br_afh_state_t *afh)
{
	if (afh == NULL || !afh->enabled) {
		return br_hop_connection_79(ulap, clk);
	}
	/* The basic channel of the central's slot; if the map does not have it, the same sum over the channels it has */
	const uint32_t sum = hop_sum(ulap, (clk >> 2) & 0x1Fu, 0u, clk & 0xFFFFFFFu);
	const uint8_t  ch  = channel_at(sum);
	if ((afh->map[ch >> 3] >> (ch & 7u)) & 1u) {
		return ch;
	}
	return afh->bank[sum % afh->num_used];
}

/* ---- Addresses and access codes the radios can receive ---- */

bool br_lap_takes_3slot(uint32_t lap)
{
	const uint8_t len = (uint8_t)(lap >> 14);
	return len >= BR_LONG_LEN_MIN && len <= BR_LONG_LEN_MAX &&
	       br_access_addr_quality_ok((uint32_t)(br_syncword_from_lap(lap) >> 8));
}

/* pass 0 takes offsets that keep the BLE access address rules, pass 1 any. */
/* `bits`: of a packet from the sync word on that have to come in. That is one byte more at the first
 * offsets, where a full DH3 lost its last two bits with a length of 196. */
static uint8_t least_len(uint8_t lo, uint16_t bits, uint8_t k)
{
	const uint16_t n = (uint16_t)((bits < 48u + k ? 0u : bits - 48u - k + 7u) / 8u);
	return n > lo ? (uint8_t)n : lo;
}

static bool pick_one(uint64_t sw, uint8_t first, uint8_t lo, uint16_t bits, uint8_t hi, bool any, uint8_t *k_out)
{
	if (br_offset_len(sw, first) >= least_len(lo, bits, first) && br_offset_len(sw, first) <= hi &&
	    (any || br_access_addr_quality_ok((uint32_t)(sw >> first)))) {
		*k_out = first;
		return true;
	}
	for (uint8_t k = 0; k <= BR_OFFSET_MAX; k++) {
		const uint8_t len = br_offset_len(sw, k);
		if (len >= least_len(lo, bits, k) && len <= hi && (any || br_access_addr_quality_ok((uint32_t)(sw >> k)))) {
			*k_out = k;
			return true;
		}
	}
	return false;
}

/* the offset with the shortest length of at least lo; false: none */
static bool pick_shortest(uint64_t sw, uint8_t lo, uint16_t bits, bool any, uint8_t *k_out)
{
	bool found = false;
	for (uint8_t k = 0; k <= BR_OFFSET_MAX; k++) {
		const uint8_t len = br_offset_len(sw, k);
		if (len >= least_len(lo, bits, k) && (any || br_access_addr_quality_ok((uint32_t)(sw >> k))) &&
		    (!found || len < br_offset_len(sw, *k_out))) {
			*k_out = k;
			found  = true;
		}
	}
	return found;
}

static void pick_offsets(uint64_t sw, br_offsets_t *o, uint16_t bits_short, uint16_t bits_long)
{
	memset(o, 0, sizeof(*o));
	uint8_t k = 0u;
	bool have = false;
	for (int pass = 0; pass < 2 && !have; pass++) {
		have = pick_one(sw, 8u, BR_LONG_LEN_MIN, bits_long, BR_LONG_LEN_MAX, pass != 0, &k) ||
		       pick_shortest(sw, BR_LONG_LEN_MIN, bits_long, pass != 0, &k);
	}
	if (have) {
		o->has_long = true;
		o->k_long   = k;
		o->len_long = br_offset_len(sw, k);
		o->cut_long = o->len_long > BR_LONG_LEN_MAX;
	}
	have = false;
	for (int pass = 0; pass < 2 && !have; pass++) {
		have = pick_one(sw, 0u, BR_SHORT_LEN_MIN, bits_short, BR_SHORT_LEN_MAX, pass != 0, &k) ||
		       pick_shortest(sw, BR_SHORT_LEN_MIN, bits_short, pass != 0, &k);
	}
	if (!have) {
		/* nothing long enough for a DH1: the longest there is, for POLL, NULL and short packets */
		k = 0u;
		for (uint8_t i = 1u; i <= BR_OFFSET_MAX; i++) {
			if (br_offset_len(sw, i) > br_offset_len(sw, k)) {
				k = i;
			}
		}
	}
	o->k_short   = k;
	o->len_short = br_offset_len(sw, k);
	o->cut_short = o->len_short > BR_SHORT_LEN_MAX;
	o->short_ok  = o->len_short >= least_len(BR_SHORT_LEN_MIN, bits_short, k);
	/* An EV3 is 2 bytes longer than a DH1; the same choice with that minimum */
	if (o->len_short >= BR_EV3_LEN_MIN) {
		k = o->k_short;
		have = true;
	} else {
		have = false;
		for (int pass = 0; pass < 2 && !have; pass++) {
			have = pick_one(sw, 0u, BR_EV3_LEN_MIN, 0u, BR_SHORT_LEN_MAX, pass != 0, &k) ||
			       pick_shortest(sw, BR_EV3_LEN_MIN, 0u, pass != 0, &k);
		}
		if (!have) {
			k = o->k_short;
		}
	}
	o->k_ev3   = k;
	o->len_ev3 = br_offset_len(sw, k);
	o->cut_ev3 = o->len_ev3 > BR_SHORT_LEN_MAX;
	o->ev3_ok  = o->len_ev3 >= BR_EV3_LEN_MIN;
}

/* Sync word, trailer, header; a DH1 of 30 bytes, a DM3 of 127 */
#define PRE_BITS 122u
void br_pick_offsets(uint64_t sw, br_offsets_t *o)
{
	pick_offsets(sw, o, PRE_BITS + 240u, PRE_BITS + 1500u);
}

#if SOFTBR_WITH_SECURE_CONNECTIONS
/* A DM1 and a DM3 with 4 bytes of MIC, up to their last payload bit (br_fast.c) */
void br_pick_offsets_mic(uint64_t sw, br_offsets_t *o)
{
	pick_offsets(sw, o, PRE_BITS + 287u, PRE_BITS + 1547u);
}
#endif

uint16_t BR_ISR_CODE br_frame_from_offset(uint64_t sw, uint8_t k, const uint8_t *q, uint16_t qlen, uint8_t *out,
		uint16_t outmax)
{
	const uint8_t qb = (uint8_t)(k >> 3), r = (uint8_t)(k & 7u);
	uint16_t n = (uint16_t)(qb + qlen);
	if (n > outmax) {
		n = outmax;
	}
	for (uint16_t j = 0; j < n; j++) {
		if (j < qb) {
			out[j] = (uint8_t)(sw >> (32u + 8u * j));
		} else if (r == 0u) {
			out[j] = q[j - qb];
		} else if (j == qb) {
			out[j] = (uint8_t)(((uint8_t)(sw >> (32u + 8u * j)) & ((1u << r) - 1u)) | (q[0] << r));
		} else {
			out[j] = (uint8_t)((q[j - qb - 1u] >> (8u - r)) | (q[j - qb] << r));
		}
	}
	return n;
}

/* A DM3 with a MIC takes a length of 202, which one in four of these addresses has. A build
 * without the feature keeps the address that the board always had. */
#define DERIVED_LONG_MIN (SOFTBR_WITH_SECURE_CONNECTIONS ? 202u : BR_LONG_LEN_MIN)

void br_derive_c6_bdaddr(const uint8_t seed_mac[6], uint8_t rxd_len_target, uint8_t out_bdaddr[6])
{
	const uint8_t rxd = (rxd_len_target >= 40u && rxd_len_target <= 60u) ? rxd_len_target : 46u;
	const uint8_t uap = (uint8_t)(seed_mac[3] ^ 0x5Au);
	/* Locally-administered non-multicast NAP */
	const uint16_t nap = (uint16_t)(((uint16_t)seed_mac[4] | ((uint16_t)seed_mac[5] << 8) | 0x0200u) & 0xFEFFu);

	uint32_t h = 2166136261u; /* FNV-1a */
	for (uint8_t i = 0; i < 6u; i++) {
		h = (h ^ seed_mac[i]) * 16777619u;
	}
	h ^= h >> 11;
	h ^= h >> 22;
	/* LAP[5:0], the low 3 bits of the long length, LAP[23:22]. Six in ten of the 2048 pass the access address rules in
	 * both windows; an odd step visits them all. The inquiry LAPs 0x9E8B00..3F have another long length. */
	uint32_t lap = 0;
	for (uint32_t n = 0; n < 2048u; n++) {
		const uint32_t f = (h + n * 0x2C5u) & 0x7FFu;
		lap = (f & 0x3Fu) | ((uint32_t)rxd << 6) | ((uint32_t)(BR_LONG_LEN_MIN + ((f >> 6) & 7u)) << 14) | ((f >> 9) << 22);
		if ((lap >> 14 & 0xFFu) >= DERIVED_LONG_MIN && br_access_addr_quality_ok((uint32_t)br_syncword_from_lap(lap)) &&
		    br_lap_takes_3slot(lap)) {
			break;
		}
	}
	br_parts_to_bdaddr(lap, uap, nap, out_bdaddr);
}
