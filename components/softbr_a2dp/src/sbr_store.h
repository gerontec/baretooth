/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "bt_classic.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t sbr_store_init(void);
bt_classic_kv_t sbr_store_kv(void);
bool sbr_store_sync(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
