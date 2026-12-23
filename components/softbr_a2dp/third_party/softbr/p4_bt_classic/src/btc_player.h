/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The player of a source as its application describes it, for the AVRCP target (btc_avrcp.h): any task sets it, the
 * host's event task reads it. The position runs by itself while the player plays. Its memory is taken with the first
 * call that sets something.
 */
#pragma once

#include "bt_classic.h"
#include "btc_l2cap_avdtp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Another track, from its start; texts may be NULL and are cut to fit at a character, numbers 0 when unknown. uid: its
 * own in the library that can be browsed (btc_library_t), else 0. */
esp_err_t btc_player_track(const char *title, const char *artist, const char *album, const char *genre,
                           uint32_t track, uint32_t tracks, uint32_t duration_ms, uint64_t uid);
esp_err_t btc_player_no_track(void);
/* status as in btc_player_t; position_ms 0xFFFFFFFF: as it is. */
esp_err_t btc_player_status(uint8_t status, uint32_t position_ms);
/* A mode of the player (1 to BTC_PLAYER_MODES), its value and the values it takes (bit v: value v; 0: not there). */
esp_err_t btc_player_mode(uint8_t mode, uint8_t value, uint8_t allowed);
esp_err_t btc_player_battery(uint8_t level);

/* The host's: the stream started or stopped (BTC_PLAYER_AUTO follows it). */
void btc_player_streaming(bool on);
#if SOFTBR_WITH_BROWSING
/* btc_host.cpp's: the library of a source that others may browse, copied; NULL: none. changed: it is the one there was,
 * with other contents. ESP_ERR_TIMEOUT: a callback keeps the host. */
esp_err_t btc_host_library(const btc_library_t *library, bool changed);
#endif
/* btc_upper_ops_t.player_take and player_give. */
const btc_player_t *btc_player_take(void *ctx);
void btc_player_give(void *ctx);

#ifdef __cplusplus
}
#endif
