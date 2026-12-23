/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Local change 2026-12-19: over all 2^24 LAPs, how many centrals the peripheral can take 3-slot packets from
 * (br_pick_offsets: an offset 0..20 of the sync word whose length byte holds a 3-slot packet), how many of those need
 * the cut (a length past BR_LONG_LEN_MAX), and the same for 1-slot windows. `make lap-share`.
 */
#include <stdio.h>
#include "br_air.h"
#include "br_hop.h"

int main(void)
{
	unsigned long n = 0, has_long = 0, cut_long = 0, at8 = 0, short_ok = 0, cut_short = 0, at0 = 0, rules_long = 0;
	unsigned long k_hist[BR_OFFSET_MAX + 1u] = { 0 };
	for (uint32_t lap = 0; lap < (1u << 24); lap++) {
		const uint64_t sw = br_syncword_from_lap(lap);
		br_offsets_t o;
		br_pick_offsets(sw, &o);
		n++;
		if (o.has_long) {
			has_long++;
			cut_long += o.cut_long;
			at8 += (o.k_long == 8u);
			k_hist[o.k_long]++;
			rules_long += br_access_addr_quality_ok((uint32_t)(sw >> o.k_long));
		}
		short_ok += o.short_ok;
		cut_short += o.cut_short;
		at0 += (o.k_short == 0u);
	}
	printf("%lu LAPs\n", n);
	printf("3-slot packets: %lu (%.2f %%), of them cut %lu (%.2f %% of all), at offset 8 %lu, offset keeps the access "
	       "address rules %lu\n", has_long, 100.0 * has_long / n, cut_long, 100.0 * cut_long / n, at8, rules_long);
	printf("1-slot windows: a whole DH1 %lu (%.2f %%), early look needed %lu (%.2f %%), at offset 0 %lu\n", short_ok,
	       100.0 * short_ok / n, cut_short, 100.0 * cut_short / n, at0);
	printf("long offset chosen:");
	for (unsigned k = 0; k <= BR_OFFSET_MAX; k++) {
		printf(" %u:%.1f%%", k, 100.0 * k_hist[k] / n);
	}
	printf("\n");
	return 0;
}
