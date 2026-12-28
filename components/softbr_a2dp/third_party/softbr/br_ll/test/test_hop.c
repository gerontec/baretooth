/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The hop sequences of br_hop.c against the specification's samples, and with hop maps, for which version 1.0 B has no
 * samples, against the selection box built part by part from its description.
 */
#include "br_hop.h"
#include "spec_util.h"

static int test_samples(void)
{
	for (size_t a = 0; a < COUNT(k_hop_ulap); a++) {
		const uint32_t ulap = k_hop_ulap[a] & 0x0FFFFFFFu;
		for (uint32_t i = 0; i < COUNT(k_hop_scan[a]); i++) {
			CHECK(br_hop_page_scan(ulap, 0x1000u * i) == k_hop_scan[a][i], "page scan %zu, %u", a, i);
			CHECK(br_hop_inquiry_scan(ulap, 0x1000u * i, 0u) == k_hop_scan[a][i], "inquiry scan %zu, %u", a, i);
			CHECK(br_hop_inquiry_scan(ulap, 0u, (uint8_t)i) == k_hop_scan[a][i & 31u], "inquiry scan after answers %zu, %u", a, i);
		}
		uint8_t x = 0u;
		for (uint32_t i = 0; i < COUNT(k_hop_page[a]); i++) {
			const uint32_t clke = 0x1000u * (i / 64u) + i % 64u;
			if ((clke & 2u) == 0u) { /* two IDs, then the answers to them */
				const uint32_t   tick  = ((clke >> 1) & 0xEu) | (clke & 1u);
				const br_train_t train = ((clke >> 12) & 1u) ? BR_TRAIN_B : BR_TRAIN_A;
				CHECK(br_hop_train_chan_tx(ulap, clke, train, (uint8_t)((tick - (clke >> 12)) & 0xFu), &x) == k_hop_page[a][i],
				      "page %zu, CLKE %05x", a, clke);
				CHECK(br_hop_train_chan_rx(ulap, x) == k_hop_page[a][i + 2u], "page %zu, answer at CLKE %05x", a, clke + 2u);
			}
		}
		for (uint32_t i = 0; i < COUNT(k_hop_srsp[a]); i++) {
			const uint32_t clkn = 0x12u + 2u * i;
			CHECK(br_hop_slave_page_rsp(ulap, 0x10u | (clkn & 2u), (uint8_t)((clkn - 0x10u) >> 2)) == k_hop_srsp[a][i],
			      "page response, paged side %zu, %u", a, i);
		}
		for (uint32_t i = 0; i < COUNT(k_hop_mrsp[a]); i++) {
			const uint8_t n = (uint8_t)(1u + i / 2u); /* X was 0: CLKE* 0x12 is tick 8 of the A train */
			uint8_t xn = 99u;
			if ((i & 1u) == 0u) {
				CHECK(br_hop_master_page_rsp_tx(ulap, 0u, n, &xn) == k_hop_mrsp[a][i] && xn == (n & 31u),
				      "page response, FHS %zu, %u", a, i);
			} else {
				CHECK(br_hop_master_page_rsp_rx(ulap, 0u, n) == k_hop_mrsp[a][i], "page response, answer %zu, %u", a, i);
			}
		}
		for (uint32_t i = 0; i < COUNT(k_hop_conn[a]); i++) {
			CHECK(br_hop_connection_79(ulap, 0x10u + 2u * i) == k_hop_conn[a][i], "connection %zu, %u", a, i);
			CHECK(br_hop_connection(ulap, 0x10u + 2u * i, NULL) == k_hop_conn[a][i], "connection without a map %zu, %u", a, i);
		}
	}
	return 0;
}

/* The trains: A and B together are all 32 places, each once, A the 16 around the clock's own. And the answer to an ID of
 * a search, one place on for each answer. */
static int test_trains(void)
{
	uint64_t s = 5u;
	for (int n = 0; n < 2000; n++) {
		const uint32_t ulap = rnd32(&s) & 0x0FFFFFFFu, clk = rnd32(&s) & 0x0FFFFFFFu;
		uint32_t seen[2] = { 0u, 0u };
		for (uint8_t i = 0; i < 32u; i++) {
			uint8_t x = 99u;
			const uint8_t ch = br_hop_train_chan_tx(ulap, clk, i < 16u ? BR_TRAIN_A : BR_TRAIN_B, i & 15u, &x);
			CHECK(x < 32u && ch == br_hop_page_scan(ulap, (uint32_t)x << 12), "an ID goes where someone at that place listens");
			CHECK(ch == br_hop_train_chan_tx(ulap, clk, i < 16u ? BR_TRAIN_A : BR_TRAIN_B, i & 15u, NULL), "X is optional");
			seen[i >> 4] |= 1u << x;
			uint8_t xr = 99u;
			CHECK(br_hop_inquiry_rsp(ulap, clk, i, &xr) == br_hop_train_chan_rx(ulap, xr) && xr == (((clk >> 12) + i) & 31u),
			      "the answer to a search");
		}
		CHECK((seen[0] ^ seen[1]) == 0xFFFFFFFFu && ((seen[0] >> ((clk >> 12) & 31u)) & 1u) != 0u, "both trains together");
	}
	return 0;
}

/* Figure 2.16 and 2.22 of the baseband part, box by box, in the names used there */
static uint32_t perm5(uint32_t z, uint32_t p)
{
	static const uint8_t swap[14][2] = { { 0, 1 }, { 2, 3 }, { 1, 2 }, { 3, 4 }, { 0, 4 }, { 1, 3 }, { 0, 2 }, { 3, 4 }, { 1, 4 },
	                                     { 0, 3 }, { 2, 4 }, { 1, 3 }, { 0, 3 }, { 1, 2 } };
	for (int i = 13; i >= 0; i--) {
		if ((p >> i) & 1u) {
			const uint32_t a = (z >> swap[i][0]) & 1u, b = (z >> swap[i][1]) & 1u;
			z = (z & ~((1u << swap[i][0]) | (1u << swap[i][1]))) | (b << swap[i][0]) | (a << swap[i][1]);
		}
	}
	return z;
}

static uint32_t bits_at(uint32_t v, const uint8_t *from, uint8_t n)
{
	uint32_t r = 0u;
	for (uint8_t i = 0; i < n; i++) {
		r |= ((v >> from[i]) & 1u) << i;
	}
	return r;
}

static uint8_t box(uint32_t ulap, uint32_t clk, const uint8_t *map)
{
	static const uint8_t c_from[5] = { 0, 2, 4, 6, 8 }, e_from[7] = { 1, 3, 5, 7, 9, 11, 13 };
	const uint32_t y1 = map != NULL ? 0u : (clk >> 1) & 1u; /* with a map both sides have the central's channel */
	const uint32_t a = ((ulap >> 23) & 0x1Fu) ^ ((clk >> 21) & 0x1Fu), b = (ulap >> 19) & 0xFu;
	const uint32_t c = bits_at(ulap, c_from, 5u) ^ ((clk >> 16) & 0x1Fu), d = ((ulap >> 10) & 0x1FFu) ^ ((clk >> 7) & 0x1FFu);
	const uint32_t e = bits_at(ulap, e_from, 7u);
	const uint64_t f = 16ull * ((clk >> 7) & 0x1FFFFFu);
	const uint32_t x = (clk >> 2) & 0x1Fu;
	const uint32_t out = perm5(((x + a) % 32u) ^ b, d | ((c ^ (y1 ? 0x1Fu : 0u)) << 9));
	uint8_t bank[79], n = 0;
	for (uint8_t k = 0; k < 79u; k++) {
		bank[k] = (uint8_t)((2u * k) % 79u);
	}
	const uint8_t ch = bank[(out + e + (uint32_t)(f % 79u) + 32u * y1) % 79u];
	if (map == NULL || bit_of(map, ch) != 0u) {
		return ch;
	}
	for (uint8_t k = 0; k < 79u; k++) {
		if (bit_of(map, bank[k]) != 0u) {
			bank[n++] = bank[k];
		}
	}
	return bank[(out + e + (uint32_t)(f % n)) % n];
}

static int test_maps(void)
{
	uint64_t s = 77u;
	br_afh_state_t afh;
	for (int m = 0; m < 3000; m++) {
		uint8_t map[10];
		rnd_fill(&s, map, sizeof(map));
		for (uint32_t i = rnd32(&s) % 3u; i > 0u; i--) { /* maps with few channels and with many */
			for (size_t k = 0; k < sizeof(map); k++) {
				const uint8_t more = (uint8_t)rnd32(&s);
				map[k] = (m & 1) ? map[k] | more : map[k] & more;
			}
		}
		uint8_t used = 0;
		for (uint8_t k = 0; k < 79u; k++) {
			used = (uint8_t)(used + bit_of(map, k));
		}
		const bool ok = br_afh_init(&afh, map);
		CHECK(ok == (used >= 20u) && afh.enabled == ok, "a map of %u channels", used);
		for (int i = 0; i < 100; i++) {
			const uint32_t ulap = rnd32(&s) & 0x0FFFFFFFu, clk = rnd32(&s) & 0x0FFFFFFFu;
			CHECK(br_hop_connection_79(ulap, clk) == box(ulap, clk, NULL), "the basic sequence");
			CHECK(br_hop_connection(ulap, clk, &afh) == box(ulap, clk, ok ? map : NULL), "%u channels, clock %07x", used, clk);
		}
	}
	return 0;
}

int main(void)
{
	if (test_samples() != 0 || test_trains() != 0 || test_maps() != 0) {
		return 1;
	}
	printf("test_hop PASS\n");
	return 0;
}
