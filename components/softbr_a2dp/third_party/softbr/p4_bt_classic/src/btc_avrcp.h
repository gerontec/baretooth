/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AVRCP of an A2DP sink: btc_l2cap_avdtp.cpp hands it the AVCTP channel when the role is BTC_UPPER_SINK.
 *
 * Controller of the source's player: keys (PASS THROUGH, pressed and released), the events the target notifies
 * (GetCapabilities), registration for the playback status, the track and the playing position (once a second),
 * registered again after each change, and the title and the rest of the track (GetElementAttributes) whenever the
 * track changes. Target for the absolute volume (category 2): SetAbsoluteVolume, EVENT_VOLUME_CHANGED (interim, then
 * changed when the sink's own volume changes), volume up and down keys. AVRCP 1.5 over AVCTP 1.4, single packets: a
 * response the target splits (AVRCP fragmentation) is read as far as its first part and the rest declined.
 *
 * State in btc_upper_t (avctp_tx_label, avrcp_events, avrcp_regs, vol_notify_*, current_vol_7bit); answers through
 * btc_upper_ops_t.on_avrcp_event, on_peer_volume and on_media_cmd.
 */
#pragma once

#include "btc_l2cap_avdtp.h"

void btc_avrcp_sink_opened(btc_upper_t *u);
void btc_avrcp_sink_on_pdu(btc_upper_t *u, const uint8_t *p, uint16_t len);
/* The sink's volume (current_vol_7bit) changed here: a controller that registered for it is told. */
void btc_avrcp_sink_volume_changed(btc_upper_t *u);

/* In btc_l2cap_avdtp.cpp: an AVCTP frame on the open AVCTP channel. */
bool btc_upper_avctp_send(btc_upper_t *u, const uint8_t *p, uint16_t len);
