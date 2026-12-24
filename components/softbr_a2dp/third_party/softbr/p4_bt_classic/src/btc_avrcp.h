/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AVRCP 1.5 over AVCTP 1.4 of both A2DP roles: btc_l2cap_avdtp.cpp hands it the AVCTP channel.
 *
 * Target. A source is the player's (category 1): keys (PASS THROUGH; fast forward and rewind also while held), the
 * play status, track and position (GetPlayStatus, GetElementAttributes), the player's modes (repeat, shuffle,
 * equalizer, scan) read and set, the controller's battery, and notifications of all of them. What the player does
 * comes from btc_upper_ops_t.player_take; without it the play status follows the stream and there is no track. A
 * sink is the volume's (category 2). Both take SetAbsoluteVolume and notify the volume.
 *
 * Controller. A sink follows the source's player: it registers for what the target notifies, again after each change,
 * asks for the track's title and the rest whenever the track changes, put together when the target sends them in
 * parts, sends keys, sets the player's modes and tells its battery. A source follows the volume of a sink that
 * notifies it (its own buttons), and sets it.
 *
 * AVCTP single packets: a frame here has 512 bytes at most, fewer than the MTU we ask for; a peer with a smaller one
 * gets ours in AVCTP fragments. Folders and tracks are btc_browse.h's, on a channel of their own; the commands and
 * events of browsing that go over this one are here. Not in it: several players, attributes of a player's own.
 *
 * State in btc_upper_t; answers through btc_upper_ops_t.on_avrcp_event, on_peer_volume and on_media_cmd.
 */
#pragma once

#include "btc_l2cap_avdtp.h"

/* The AVCTP channel opened: the controller asks what the target notifies. */
void btc_avrcp_opened(btc_upper_t *u);
void btc_avrcp_closed(btc_upper_t *u); /* nothing is held any more */
void btc_avrcp_on_pdu(btc_upper_t *u, const uint8_t *p, uint16_t len);
/* About twice a second: changes of the player for a controller that registered, and keys that are held. */
void btc_avrcp_tick(btc_upper_t *u);
void btc_avrcp_player_changed(btc_upper_t *u); /* the first of the two, at once */
/* Our volume (current_vol_7bit) changed: a controller that registered for it is told. */
bool btc_avrcp_volume_changed(btc_upper_t *u);
/* A source's volume for a speaker that sets it itself: SetAbsoluteVolume. */
bool btc_avrcp_set_absolute_volume(btc_upper_t *u);

/* In btc_l2cap_avdtp.cpp: an AVCTP frame, at most 512 bytes, on the open AVCTP channel. */
bool btc_upper_avctp_send(btc_upper_t *u, const uint8_t *p, uint16_t len);
