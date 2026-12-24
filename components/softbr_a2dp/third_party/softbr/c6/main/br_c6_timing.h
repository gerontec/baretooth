/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * How long an RX item of the central looks for the answer, in us (item word 7). Kept apart from the radio so that the
 * host tests can go through every packet length (c6/test/test_br_c6_timing.c).
 */
#pragma once

#include <stdint.h>

/* An answer's sync word is found 43 to 72 us after its slot begins; the rest is for a peripheral that answers late. */
#define BR_RX_ANSWER_US 250u

/* The item starts to look when the packet before it has left the radio, not at its own start, and counts from there. A
 * 3-slot packet of 60 bytes is over 1.2 ms before the answer's slot, a full one 0.35 ms: a search as long as the item
 * was over before the answer to a packet of less than about 120 bytes, so that no such packet was ever acknowledged
 * (measured 2026-12-24: 0 of 3,700 of 112 to 119 bytes, full ones heard). */
static inline uint32_t br_c6_search_us(uint32_t item_us, uint32_t tx_end, uint32_t anchor)
{
	const uint32_t until = anchor + BR_RX_ANSWER_US - tx_end;
	return ((int32_t)until > 0 && until > item_us) ? until : item_us;
}

/* The same for a window that takes a 3-slot answer. The item is as long as that packet, the search must not be: what
 * it takes for a sync word late in the window is noise, and would be received for as long as a real answer. */
static inline uint32_t br_c6_search_long_us(uint32_t tx_end, uint32_t anchor)
{
	return br_c6_search_us(BR_RX_ANSWER_US, tx_end, anchor);
}
