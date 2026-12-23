/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Shared by the source (softbr_a2dp.c), the sink (softbr_a2dp_sink.c) and voice (softbr_voice.c): the library is one
 * of them for a boot.
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SOFTBR_ROLE_NONE = 0,
    SOFTBR_ROLE_SOURCE,
    SOFTBR_ROLE_SINK,
    SOFTBR_ROLE_VOICE, /* softbr_voice.c */
} softbr_role_t;

/* Defined in softbr_a2dp.c. The role is taken by the first init that reaches the host, also when it then fails:
 * the host's role cannot change afterwards. */
extern softbr_role_t softbr_role;
/* softbr_a2dp_sink_init or softbr_voice_init finished: the bonds and the diagnostics of softbr_a2dp.h work in those
 * roles too. */
extern bool softbr_role_up;

/* What both roles start first, each step once per boot: NVS (for bonds, or for the PHY's calibration data), the radio
 * port and the bond store. *bonds: whether bonds can be kept (false: NVS not usable, or store_bonds false). */
esp_err_t softbr_lower_start(bool store_bonds, bool *bonds);

#ifdef __cplusplus
}
#endif
