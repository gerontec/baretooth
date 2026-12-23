/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/* Local change: the windows of Sniff mode against a list of slots made one by one (Core Spec Vol 2 Part B 8.7). */
#include "br_engine_int.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CLK(x) ((uint32_t)(x) & 0x0FFFFFFFu)
#define SLOTS  4000u
#define MORE   1300u /* four of the longest intervals and the longest timeout */

static uint32_t g_prng = 1u;
static uint32_t rnd(void)
{
	g_prng ^= g_prng << 13;
	g_prng ^= g_prng >> 17;
	g_prng ^= g_prng << 5;
	return g_prng;
}

static int one(br_engine_t *e, uint32_t t, uint32_t attempt, uint32_t timeout, uint32_t anchor)
{
	static uint8_t listens[SLOTS + MORE]; /* slot of the central k after the anchor point */
	const uint32_t per = t / 2u;
	memset(listens, 0, sizeof(listens));
	for (uint32_t k = 0; k < SLOTS + MORE; k++) {
		listens[k] = (k % per) < attempt;
	}
	memset(&e->sniff, 0, sizeof(e->sniff));
	e->sniff.t       = t * 2u;
	e->sniff.attempt = attempt * 4u;
	e->sniff.timeout = timeout * 4u;
	e->sniff.anchor  = anchor;
	e->sniff.until   = CLK(anchor + attempt * 4u);

	if (br_i_sniff_slot(e, CLK(anchor - 40u)) != anchor || br_i_sniff_anchor(e, CLK(anchor - 4u)) != anchor) {
		printf("FAIL: before the first anchor point\n");
		return 1;
	}
	uint32_t k = 0;
	while (k < SLOTS) {
		k += rnd() % (rnd() % 4u == 0u ? 3u * per : 4u); /* the next packet: soon, or after some time */
		uint32_t want = k, a = k;
		while (!listens[want]) {
			want++;
		}
		while (a % per != 0u) {
			a++;
		}
		const uint32_t clk = CLK(anchor + k * 4u);
		const uint32_t got = br_i_sniff_slot(e, clk), gota = br_i_sniff_anchor(e, clk);
		if (got != CLK(anchor + want * 4u) || gota != CLK(anchor + a * 4u)) {
			printf("FAIL: T %u attempt %u timeout %u anchor %07x slot %u: %d and %d, not %u and %u\n", (unsigned)t,
					(unsigned)attempt, (unsigned)timeout, (unsigned)anchor, (unsigned)k,
					(int)(CLK(got - anchor) / 4u), (int)(CLK(gota - anchor) / 4u), (unsigned)want, (unsigned)a);
			return 1;
		}
		k = want;
		br_i_sniff_at(e, got);
		if (rnd() % 2u == 0u) { /* data: listened for `timeout` slots more, up to the next anchor point at least */
			br_i_sniff_data(e, got);
			for (uint32_t i = 1u; i <= timeout && (k + i) % per != 0u; i++) {
				listens[k + i] = 1u;
			}
		}
	}
	return 0;
}

int main(void)
{
	br_engine_t *e = calloc(1, sizeof(br_engine_t));
	if (!e) {
		return 1;
	}
	uint32_t n = 0;
	for (uint32_t i = 0; i < 20000u; i++) {
		const uint32_t t = 2u * (1u + rnd() % 300u), per = t / 2u;
		const uint32_t attempt = 1u + rnd() % (rnd() % 2u ? per : (per < 5u ? per : 5u));
		const uint32_t anchor  = (rnd() % 3u == 0u ? 0x0FFFF000u + rnd() % 0x1000u : rnd()) & 0x0FFFFFFCu;
		if (one(e, t, attempt, rnd() % 41u, anchor) != 0) {
			free(e);
			return 1;
		}
		n++;
	}
	free(e);
	printf("PASS: the windows of Sniff mode, %u sets of parameters\n", (unsigned)n);
	return 0;
}
