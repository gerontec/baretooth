/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Minimal shim for br_c6_core.c's trace calls (cis_trace_t / cis_c6_trace) when building without the CIS link layer.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t kind;
    uint8_t code;
    uint16_t cis;
    uint16_t acl;
    uint16_t rsv;
    uint32_t v[4];
} cis_trace_t;

void cis_c6_trace(void *ctx, const cis_trace_t *t);

#ifdef __cplusplus
}
#endif
