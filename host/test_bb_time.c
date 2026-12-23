/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/* Host unit tests for 28-bit baseband half-slot clock helpers (br_bb_time.h). */
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdint.h>

#include "br_bb_time.h"

static void check_diff(uint32_t t_hs, uint32_t t_hus, uint32_t n_hs, uint32_t n_hus, int64_t want)
{
    int64_t got = br_bb_diff_us(t_hs, t_hus, n_hs, n_hus);
    if (got != want) {
        fprintf(stderr, "FAIL br_bb_diff_us(0x%08" PRIx32 ", %" PRIu32 ", 0x%08" PRIx32 ", %" PRIu32 ") = %" PRId64
                        ", want %" PRId64 "\n",
                t_hs, t_hus, n_hs, n_hus, got, want);
        assert(got == want);
    }
}

int main(void)
{
    /* Identical timestamps */
    check_diff(0u, 0u, 0u, 0u, 0);
    check_diff(0x0FFFFFFFu, 624u, 0x0FFFFFFFu, 624u, 0);
    check_diff(12345u, 312u, 12345u, 312u, 0);

    /* Same half-slot, positive and negative hus deltas */
    check_diff(100u, 500u, 100u, 100u, 200);
    check_diff(100u, 100u, 100u, 500u, -200);
    check_diff(100u, 1u, 100u, 0u, 0);
    check_diff(100u, 0u, 100u, 1u, 0);
    check_diff(100u, 2u, 100u, 0u, 1);
    check_diff(100u, 0u, 100u, 2u, -1);

    /* Across half-slot boundary */
    check_diff(101u, 0u, 100u, 624u, 0);   /* +1 hus -> 0 us */
    check_diff(101u, 1u, 100u, 624u, 1);   /* +2 hus -> +1 us */
    check_diff(100u, 624u, 101u, 1u, -1);  /* -2 hus -> -1 us */
    check_diff(102u, 0u, 100u, 0u, 625);   /* 2 half-slots = 625 us */
    check_diff(100u, 0u, 102u, 0u, -625);

    /* Forward across 28-bit wrap (where truncated 32-bit us subtraction fails) */
    check_diff(0u, 25u, 0x0FFFFFFFu, 600u, 25);     /* +1 hs - 575 hus = +50 hus -> +25 us */
    check_diff(1u, 0u, 0x0FFFFFFFu, 0u, 625);       /* +2 hs = +625 us */
    check_diff(10u, 100u, 0x0FFFFFF6u, 100u, 6250); /* +20 hs = +6250 us */

    /* Backward across 28-bit wrap */
    check_diff(0x0FFFFFFFu, 600u, 0u, 25u, -25);
    check_diff(0x0FFFFFFFu, 0u, 1u, 0u, -625);
    check_diff(0x0FFFFFF6u, 100u, 10u, 100u, -6250);

    /* Upper bits outside 28-bit mask ignored */
    check_diff(0x10000001u, 0u, 0x2FFFFFFFu, 0u, 625);

    /* Maximum positive and negative signed 28-bit deltas */
    check_diff(0x07FFFFFFu, 0u, 0u, 0u, ((int64_t)0x07FFFFFF * 625) / 2);
    check_diff(0x08000000u, 0u, 0u, 0u, ((int64_t)-0x08000000 * 625) / 2);

    /* br_bb_add_us round-trip including across 28-bit wrap */
    const uint32_t starts[] = {0u, 1u, 0x07FFFFFEu, 0x0FFFFFFDu, 0x0FFFFFFEu, 0x0FFFFFFFu};
    const uint32_t add_vals[] = {0u, 1u, 40u, 312u, 313u, 625u, 1250u, 19000u, 1000000u};
    for (size_t i = 0; i < sizeof(starts) / sizeof(starts[0]); i++) {
        for (uint32_t hus = 0u; hus <= 624u; hus += 156u) {
            for (size_t j = 0; j < sizeof(add_vals) / sizeof(add_vals[0]); j++) {
                uint32_t o_hs = 0u, o_hus = 0u;
                br_bb_add_us(starts[i], hus, add_vals[j], &o_hs, &o_hus);
                assert(o_hs <= BR_BB_HS_MASK);
                assert(o_hus < 625u);
                check_diff(o_hs, o_hus, starts[i], hus, (int64_t)add_vals[j]);
                check_diff(starts[i], hus, o_hs, o_hus, -(int64_t)add_vals[j]);
            }
        }
    }

    printf("test_bb_time: all checks passed\n");
    return 0;
}
