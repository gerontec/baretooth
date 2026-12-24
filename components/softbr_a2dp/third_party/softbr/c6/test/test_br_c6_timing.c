/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/* The search for the answer lasts until the answer's slot after a packet of any length (br_c6_timing.h). */
#include "../main/br_c6_timing.h"
#include <stdio.h>

int main(void)
{
	const uint32_t item = 500u + 100u + 91u + 32u; /* what insert_rx_item gives a data window */
	unsigned longer = 0u, bad = 0u;
	for (uint32_t base = 0u; base < 2u; base++) {
		const uint32_t t0 = base ? 0xFFFFFF00u : 1000u; /* also over the wrap of the clock */
		for (uint32_t slots = 1u; slots <= 3u; slots += 2u) {
			for (uint32_t body = 0u; body <= (slots == 1u ? 30u : 187u); body++) {
				const uint32_t end    = t0 + 126u + body * 8u + 24u; /* access code, header, body, the LE CRC */
				const uint32_t anchor = t0 + slots * 625u;
				const uint32_t s      = br_c6_search_us(item, end, anchor);
				const int32_t  shut   = (int32_t)(end + s - anchor);
				bad += (shut < (int32_t)BR_RX_ANSWER_US || s < item);
				longer += (s > item);
				/* a window for a 3-slot answer: as long for its sync word, and no longer than it takes */
				const int32_t shut3 = (int32_t)(end + br_c6_search_long_us(end, anchor) - anchor);
				bad += (shut3 < (int32_t)BR_RX_ANSWER_US || shut3 > 2 * (int32_t)BR_RX_ANSWER_US);
			}
		}
	}
	printf("%s: %u of the lengths need a longer search\n", bad ? "FAIL" : "ALL PASS", longer);
	return bad || longer == 0u;
}
