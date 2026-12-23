/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Pure 28-bit baseband half-slot (312.5 us, 625 half-us) clock arithmetic.
 * Shared between br_c3_radio.c (IRAM) and host unit tests.
 */
#pragma once

#include <stdint.h>

#define BR_BB_HS_MASK 0x0FFFFFFFu

#ifndef BR_BB_IRAM_ATTR
#ifdef IRAM_ATTR
#define BR_BB_IRAM_ATTR IRAM_ATTR
#else
#define BR_BB_IRAM_ATTR
#endif
#endif

/* Signed difference (target - now) in microseconds across the 28-bit half-slot wrap. */
BR_BB_IRAM_ATTR static inline int64_t br_bb_diff_us(uint32_t target_hs, uint32_t target_hus,
                                                    uint32_t now_hs, uint32_t now_hus)
{
    uint32_t d_u = (target_hs - now_hs) & BR_BB_HS_MASK;
    int64_t d_hs = (d_u & 0x08000000u) ? ((int64_t)d_u - 0x10000000LL) : (int64_t)d_u;
    int64_t diff_hus = d_hs * 625 + ((int64_t)target_hus - (int64_t)now_hus);
    return diff_hus / 2;
}

/* Advance a 28-bit (hs, hus) timestamp by add_us microseconds. */
BR_BB_IRAM_ATTR static inline void br_bb_add_us(uint32_t hs, uint32_t hus, uint32_t add_us,
                                                uint32_t *out_hs, uint32_t *out_hus)
{
    uint64_t total_hus = (uint64_t)hus + (uint64_t)add_us * 2u;
    *out_hs = (hs + (uint32_t)(total_hus / 625u)) & BR_BB_HS_MASK;
    *out_hus = (uint32_t)(total_hus % 625u);
}
