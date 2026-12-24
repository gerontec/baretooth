/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * One voice link: the service level of HFP or HSP over RFCOMM on the ACL link, with the SDP question that finds the
 * peer's RFCOMM channel. The L2CAP, SDP and audio connection parts are the caller's (ops), so this runs on a host
 * as it does on the chip. One task calls everything.
 *
 * The AG side serves HFP Audio Gateway (RFCOMM channel 1) and HSP Audio Gateway (channel 2); the HF side HFP
 * Hands-Free (3) and HSP Headset (4). voice_link_connect starts the connection from this side: an SDP question for
 * the peer's HFP record, then its HSP record when it has none, then RFCOMM on the channel found. A peer that connects
 * to one of our channels gets the profile of that channel.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "hfp.h"
#include "rfcomm.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VOICE_SIDE_AG = 0,
    VOICE_SIDE_HF,
} voice_side_t;

/* The RFCOMM server channels of our records (the same numbers as btc_l2cap_avdtp.h). */
#define VOICE_CH_HFP_AG 1u
#define VOICE_CH_HSP_AG 2u
#define VOICE_CH_HFP_HF 3u
#define VOICE_CH_HSP_HS 4u

/* The UUIDs of the service classes. */
#define VOICE_UUID_HSP_HS    0x1108u
#define VOICE_UUID_HSP_AG    0x1112u
#define VOICE_UUID_HFP_HF    0x111Eu
#define VOICE_UUID_HFP_AG    0x111Fu
#define VOICE_UUID_HSP_HS12  0x1131u
#define VOICE_UUID_RFCOMM    0x0003u

/* Attempts again after the peer refused our DLC (both sides connecting at once). */
#define VOICE_LINK_RETRIES 2u

typedef enum {
    VOICE_LINK_IDLE = 0,
    VOICE_LINK_SDP,     /* our SDP question is out */
    VOICE_LINK_L2CAP,   /* our RFCOMM L2CAP channel is being opened */
    VOICE_LINK_RFCOMM,  /* the multiplexer and the DLC are being opened */
    VOICE_LINK_UP,      /* the DLC is open: hfp_t runs */
} voice_link_state_t;

typedef struct {
    void *ctx;
    bool (*sdp_query)(void *ctx, uint16_t uuid);
    bool (*l2cap_open)(void *ctx);
    bool (*l2cap_send)(void *ctx, const uint8_t *p, uint16_t len);
    void (*l2cap_close)(void *ctx);
    /* Set the audio connection up (codec: HFP_CODEC_*) or release it: the AG's part, and the HF's without codec
     * negotiation. */
    void (*audio)(void *ctx, bool up, uint8_t codec);
    /* The HFP or HSP events (hfp.h), and HFP_EV_CONNECTED with value -1 when the service level connection ended or
     * could not be made. */
    void (*event)(void *ctx, hfp_event_t ev, int value, const char *text);
    /* May be NULL. The profile is about to start on h (a new one for every connection): the caller's settings, as
     * hfp_set_options, hfp_ag_indicator or hfp_hf_battery. */
    void (*prepare)(void *ctx, hfp_t *h);
} voice_link_ops_t;

typedef struct {
    voice_link_ops_t ops;
    uint8_t   side;         /* voice_side_t */
    uint8_t   codecs;       /* bit n: HFP codec n */
    bool      hsp_only;     /* do not use HFP (the peer's HFP record is not asked for) */
    uint8_t   state;        /* voice_link_state_t */
    uint16_t  query;        /* the UUID asked for */
    uint8_t   peer_channel; /* the peer's RFCOMM server channel (ours to connect to) */
    uint16_t  peer_version; /* the profile version of its record */
    uint16_t  peer_sdp_features;
    bool      l2cap_up;
    uint8_t   dlci;         /* the DLC that carries the AT commands, 0 none */
    bool      opening;      /* our DLC is being opened */
    uint8_t   profile;      /* hfp_role_t of the DLC */
    uint8_t   linger;       /* ticks to close L2CAP after the DLC went */
    uint8_t   retries;      /* our attempts that the peer refused, in a row */
    uint8_t   retry_in;     /* ticks to the next attempt, 0 none */
    rfcomm_t  rf;
    hfp_t     hfp;
    uint32_t  sdp_misses, refused;
} voice_link_t;

void voice_link_init(voice_link_t *v, voice_side_t side, const voice_link_ops_t *ops);
/* Codecs, bit n for HFP codec n (CVSD always); HSP only. Before the link connects. */
void voice_link_set_codecs(voice_link_t *v, uint8_t mask);
void voice_link_set_hsp_only(voice_link_t *v, bool hsp_only);
/* Start the service level connection from this side. */
bool voice_link_connect(voice_link_t *v);
/* End it (RFCOMM, then L2CAP). */
void voice_link_disconnect(voice_link_t *v);
/* Bytes of AT commands and results that can be sent now (more is cut) */
size_t voice_link_room(voice_link_t *v);
/* What the caller's L2CAP and SDP parts report (btc_upper_ops_t: on_sdp_result, on_rfcomm_chan, on_rfcomm_pdu). */
void voice_link_on_sdp(voice_link_t *v, uint16_t uuid, const uint8_t *lists, uint16_t len);
void voice_link_on_l2cap(voice_link_t *v, bool open, bool ours, uint16_t mtu);
void voice_link_on_pdu(voice_link_t *v, const uint8_t *p, uint16_t len);
/* The ACL link ended. */
void voice_link_down(voice_link_t *v);
/* About every half second. */
void voice_link_tick(voice_link_t *v);
/* The audio connection is up or down (the caller's report). */
void voice_link_audio_state(voice_link_t *v, bool on);
bool voice_link_slc(const voice_link_t *v);

/* The record in SDP attribute lists (an SDP answer) whose ServiceClassIDList has `uuid` (and, for the HSP headset,
 * not the Audio Gateway's class): its RFCOMM server channel, BluetoothProfileDescriptorList version and
 * SupportedFeatures (0 when it has none). False: no such record with an RFCOMM channel. */
bool voice_sdp_find(const uint8_t *lists, uint16_t len, uint16_t uuid, uint8_t *channel, uint16_t *version,
                    uint16_t *features);

#ifdef __cplusplus
}
#endif
