/* SPDX-License-Identifier: AGPL-3.0-or-later AND Apache-2.0 */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Stand-in for esp_hosted's esp_hosted.h. The Classic host includes it for the esp_hosted_cyberdeck_* HCI calls
 * (esp_hosted_cyberdeck.h). Each radio port (softbr_port_c6.c, softbr_port_rw.c) implements them in-process; the
 * "coprocessor firmware" version is this image's version.
 */
#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "esp_hosted_cyberdeck.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Same layout as upstream esp_hosted_api_types.h (esp_hosted 1.4.0). */
typedef struct {
    uint32_t major1;
    uint32_t minor1;
    uint32_t patch1;
} esp_hosted_coprocessor_fwver_t;

esp_err_t esp_hosted_get_coprocessor_fwversion(esp_hosted_coprocessor_fwver_t *ver_info);

#ifdef __cplusplus
}
#endif
