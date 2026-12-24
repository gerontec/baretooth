/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Local change (new file): the voice role of the Classic host's runtime (btc_host.cpp), for HFP and HSP.
 *
 * btc_host_voice_setup before bt_classic_init makes the host a voice host: our SDP records are the voice records
 * (btc_upper_set_voice), LMP offers SCO and eSCO (btc_lmp_set_voice), there is no PCM ring, no media queue and no
 * stream task, and no A2DP is opened on a link. Connect, scan, bonds, disconnect and status of bt_classic.h work as
 * for a source; bt_classic_connect_* returns once the link is up and encrypted (LMP setup done), not after AVDTP.
 *
 * After bt_classic_init, on the host of a source or a sink and before there is a link, it adds calls to the music:
 * the records of both, RFCOMM next to AVDTP and AVCTP. A source's stream then gives way to the audio of a call and
 * starts again after it. bt_classic_connect_* returns when the stream is configured, or 6 s after the link was set up
 * when the device has calls only.
 *
 * The voice link itself (SDP question, RFCOMM, HFP or HSP, the audio) is the caller's (softbr_voice.c); the calls
 * below give it the L2CAP channel for RFCOMM, the SDP client, the synchronous link and its packets.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "br_engine.h"
#include "btc_lmp.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *ctx;
    /* The host's event task (it also runs LMP and L2CAP): keep them short. Any may be NULL. */
    void (*on_link)(void *ctx, bool up, bool ours);   /* the link is set up and encrypted (ours: we paged), or gone */
    void (*on_rfcomm_chan)(void *ctx, bool open, bool ours, uint16_t mtu);
    void (*on_rfcomm_pdu)(void *ctx, const uint8_t *p, uint16_t len);
    void (*on_sdp_result)(void *ctx, uint16_t uuid, const uint8_t *lists, uint16_t len);
    bool (*sync_request)(void *ctx, const btc_lmp_sync_t *p); /* the peer asks for a SCO or eSCO link; false: 0x0D */
    void (*on_sync)(void *ctx, uint8_t status, const btc_lmp_sync_t *p); /* up (0) or refused, either side's */
    void (*on_sync_removed)(void *ctx, uint8_t reason);
    void (*work)(void *ctx);   /* after btc_host_voice_wake, and at least every 100 ms */
    void (*tick)(void *ctx);   /* every 500 ms while a link is up */
    /* The transport's receive thread: one packet of the synchronous link per instance, with the packet status (0
     * good, 1 an EV3 whose CRC failed, 2 nothing received). Copy and return. */
    void (*on_sco)(void *ctx, const uint8_t *p, uint8_t len, uint8_t status);
} btc_voice_ops_t;

/* records is BTC_VOICE_REC_* (btc_l2cap_avdtp.h). Before bt_classic_init, or next to music (above):
 * ESP_ERR_INVALID_STATE while a link is up, and the second time. Not from a callback. */
esp_err_t btc_host_voice_setup(const btc_voice_ops_t *ops, uint16_t records);
bool      btc_host_is_voice(void);
bool      btc_host_voice_next_to_music(void);
/* The music of this link has been set up, or there is none on this host: SDP and the link are the voice role's. */
bool      btc_host_voice_music_ready(void);
/* The voice role's service level connection is up, or gone. */
void      btc_host_voice_up(bool up);
/* Have ops.work called by the event task soon. Any task. */
void      btc_host_voice_wake(void);

/* The event task only (from the ops above). */
bool btc_host_voice_sdp_query(uint16_t uuid);
bool btc_host_voice_rfcomm_open(void);
bool btc_host_voice_rfcomm_send(const uint8_t *p, uint16_t len);
void btc_host_voice_rfcomm_close(void);
/* Ask for a synchronous link (eSCO with EV3, else SCO with HV3; air mode 2 CVSD, 3 transparent) or remove it.
 * sync_open2: types BTC_SYNC_EV3 and/or BTC_SYNC_HV3 (btc_lmp.h): with both, SCO when eSCO fails (CVSD only). */
bool btc_host_voice_sync_open(bool esco, uint8_t air_mode);
bool btc_host_voice_sync_open2(uint8_t types, uint8_t air_mode);
/* The peer's features have eSCO (EV3), or have not come yet. */
bool btc_host_voice_peer_esco(void);
bool btc_host_voice_sync_close(uint8_t reason);
bool btc_host_voice_link_up(void);

/* Any task: one packet of the synchronous link to the controller (30 bytes). */
bool btc_host_voice_sco_send(const uint8_t *p, uint8_t len);
/* Any task: our BD_ADDR (little-endian), as the controller reported it. */
void btc_host_voice_local_addr(uint8_t out[6]);
/* Any task: the controller's counters of the synchronous link (br_engine.h), as of the last second. */
void btc_host_voice_sco_diag(br_sco_diag_t *out);

/* Local change, voice2: tests (all off by default; for a bench, not for products). Any task. */
typedef struct {
    bool     acl_second;     /* as the central: ACL only in the second free central slot of an instance, from the next
                              * audio link on (BR_SCO_FLAG_ACL_SECOND: how a peripheral hears a central of another make) */
    uint8_t  echo_bytes;     /* L2CAP echo requests of this many bytes (1..120, 0 none) ... */
    uint8_t  echo_in_flight; /* ... with this many unanswered at most: a load for the ACL next to voice */
    uint16_t hop_flip_s;     /* as the central, while audio is up: a new hop map every this many seconds (every
                              * channel, 20..58 left out, the even ones, in turn); the adaptive map waits meanwhile */
} btc_voice_test_t;
typedef struct {
    uint32_t echo_tx, echo_rx, echo_bytes; /* echo requests sent, answers and their bytes */
    uint32_t hop_maps;                     /* the test's maps sent */
    uint8_t  lmp_sco_fallbacks;            /* SCO asked for after eSCO failed, this link */
    uint8_t  lmp_add_fails;                /* links the controller refused after LMP agreed, this link */
} btc_voice_test_counts_t;
void btc_host_voice_set_test(const btc_voice_test_t *t);
void btc_host_voice_test_counts(btc_voice_test_counts_t *out);

#ifdef __cplusplus
}
#endif
