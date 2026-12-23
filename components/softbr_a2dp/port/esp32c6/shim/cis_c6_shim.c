/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Small trace ring backing cis_c6_trace() for br_c6_core.c when the CIS link layer is not included.
 */
#include "cis_c6.h"

#include "esp_timer.h"

#define SOFTBR_TR_KEPT 32u

typedef struct {
    uint32_t t_us;
    cis_trace_t tr;
} softbr_tr_t;

static softbr_tr_t s_ring[SOFTBR_TR_KEPT];
static uint32_t s_wr;

void cis_c6_trace(void *ctx, const cis_trace_t *t)
{
    (void)ctx;
    if (!t) {
        return;
    }
    const uint32_t idx = s_wr++;
    softbr_tr_t *slot = &s_ring[idx % SOFTBR_TR_KEPT];
    slot->t_us = (uint32_t)esp_timer_get_time();
    slot->tr = *t;
}
