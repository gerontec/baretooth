/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Hands-Free Profile 1.8 (Audio Gateway and Hands-Free unit) and Headset Profile 1.2 (Audio Gateway and Headset):
 * the AT commands and result codes over one RFCOMM channel. Service level connection, codec negotiation (CVSD and
 * mSBC), a small call model (one call: incoming, outgoing, active), volume, and the audio connection's start and
 * end, which the caller sets up (ops.audio). With SOFTBR_WITH_CALL_OPTIONS also a second call (waiting, held, joined:
 * AT+CHLD), DTMF, voice recognition, the in-band ring tone, the headset's battery (HF indicators) and the phone's
 * indicators. No heap, no locks: every call from one task.
 *
 * Unknown AT commands are answered with ERROR; an HF whose command is not answered gives it up after
 * HFP_CMD_TICKS and goes on, so neither side waits for ever.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "softbr_features.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HFP_ROLE_AG = 0,  /* HFP Audio Gateway (a phone's part) */
    HFP_ROLE_HF,      /* HFP Hands-Free unit (a headset's part) */
    HFP_ROLE_HSP_AG,  /* HSP Audio Gateway */
    HFP_ROLE_HSP_HS,  /* HSP Headset */
} hfp_role_t;

/* Codec IDs (HFP 1.8 Appendix B). */
#define HFP_CODEC_CVSD 1u
#define HFP_CODEC_MSBC 2u

/* AG features (+BRSF, HFP 1.8 4.34.1) and HF features (AT+BRSF). */
#define HFP_AGF_3WAY        (1u << 0)
#define HFP_AGF_ECNR        (1u << 1)
#define HFP_AGF_VR          (1u << 2)
#define HFP_AGF_INBAND_RING (1u << 3)
#define HFP_AGF_REJECT      (1u << 5)
#define HFP_AGF_ECS         (1u << 6)
#define HFP_AGF_ECC         (1u << 7)
#define HFP_AGF_EXT_ERR     (1u << 8)
#define HFP_AGF_CODEC_NEG   (1u << 9)
#define HFP_AGF_HF_IND      (1u << 10)
#define HFP_AGF_ESCO_S4     (1u << 11)
#define HFP_HFF_ECNR        (1u << 0)
#define HFP_HFF_3WAY        (1u << 1)
#define HFP_HFF_CLI         (1u << 2)
#define HFP_HFF_VR          (1u << 3)
#define HFP_HFF_VOLUME      (1u << 4)
#define HFP_HFF_ECS         (1u << 5)
#define HFP_HFF_ECC         (1u << 6)
#define HFP_HFF_CODEC_NEG   (1u << 7)
#define HFP_HFF_HF_IND      (1u << 8)
#define HFP_HFF_ESCO_S4     (1u << 9)

/* What this implementation does: no echo cancelling, and no S4/T2 settings (they need EDR eSCO packets, which these
 * radios cannot send). The AG says voice recognition and in-band ring tone when the caller has them
 * (hfp_ag_set_options). */
#if SOFTBR_WITH_CALL_OPTIONS
#define HFP_AG_OPTIONS (HFP_AGF_3WAY | HFP_AGF_HF_IND)
#define HFP_HF_OPTIONS (HFP_HFF_3WAY | HFP_HFF_VR | HFP_HFF_HF_IND)
#else
#define HFP_AG_OPTIONS 0u
#define HFP_HF_OPTIONS 0u
#endif
#define HFP_AG_FEATURES (HFP_AGF_REJECT | HFP_AGF_ECS | HFP_AGF_EXT_ERR | HFP_AGF_CODEC_NEG | HFP_AG_OPTIONS)
#define HFP_HF_FEATURES (HFP_HFF_CLI | HFP_HFF_VOLUME | HFP_HFF_ECS | HFP_HFF_CODEC_NEG | HFP_HF_OPTIONS)

/* Call states, as the AG's indicators have them. */
typedef enum {
    HFP_CALL_IDLE = 0,
    HFP_CALL_INCOMING,  /* callsetup 1: ringing */
    HFP_CALL_DIALING,   /* callsetup 2 */
    HFP_CALL_ALERTING,  /* callsetup 3 */
    HFP_CALL_ACTIVE,    /* call 1 */
} hfp_call_t;

/* The other call, next to the one above. */
typedef enum {
    HFP_OTHER_NONE = 0,
    HFP_OTHER_WAITING, /* it rings while the call is active: callsetup 1 */
    HFP_OTHER_HELD,    /* callheld 1, or 2 when no call is active */
    HFP_OTHER_JOINED,  /* AG only: both active (the HF sees one call) */
} hfp_other_t;

/* What to do with two calls: the numbers of AT+CHLD (HFP 1.8 4.22). */
typedef enum {
    HFP_CHLD_END_OTHER = 0, /* end the held call, or refuse the waiting one */
    HFP_CHLD_END_CURRENT,   /* end the active call and take the other one */
    HFP_CHLD_SWAP,          /* hold the active call and take the other one; with one call: hold it, or take it back */
    HFP_CHLD_JOIN,          /* all of them together */
} hfp_chld_t;

/* The phone's indicators that the caller sets (AG) or hears of (HF); as in +CIND. */
typedef enum { HFP_IND_SERVICE = 0, HFP_IND_SIGNAL, HFP_IND_ROAM, HFP_IND_BATTERY, HFP_INDS } hfp_ind_t;

typedef enum {
    HFP_EV_CONNECTED = 1, /* service level connection up (HSP: the RFCOMM channel) */
    HFP_EV_CODEC,         /* value: the codec agreed for the next audio connection */
    HFP_EV_AUDIO_REQ,     /* AG: the HF asked for audio (AT+BCC, or HSP's button with no audio up) */
    HFP_EV_CALL,          /* value: hfp_call_t, the call's new state (both roles) */
    HFP_EV_RING,          /* HF/HS: RING; value 1: the AG plays its ring tone over the audio connection */
    HFP_EV_CLIP,          /* HF: the caller's number (text) */
    HFP_EV_ANSWER,        /* AG: the HF answered (ATA) */
    HFP_EV_HANGUP,        /* AG: the HF ended or refused the call (AT+CHUP) */
    HFP_EV_DIAL,          /* AG: the HF dials (text: the number, empty for redial) */
    HFP_EV_BUTTON,        /* HSP AG: AT+CKPD=200 */
    HFP_EV_SPK_GAIN,      /* value 0..15: AT+VGS / +VGS */
    HFP_EV_MIC_GAIN,      /* value 0..15: AT+VGM / +VGM */
    HFP_EV_RESULT,        /* HF/HS: the answer to an AT command of the caller's (value 0 OK, else 1) */
    HFP_EV_OTHER,         /* value: hfp_other_t, the other call's new state; text: its number when known */
    HFP_EV_CHLD,          /* AG: the HF asked for this (hfp_chld_t); the call states follow by themselves */
    HFP_EV_DTMF,          /* AG: the HF sends this tone (value: '0'..'9', '*', '#', 'A'..'D') */
    HFP_EV_VR,            /* voice recognition on or off (value), by the peer */
    HFP_EV_BATTERY,       /* AG: the HF's battery (value 0..100) */
    HFP_EV_IND,           /* HF: value hfp_ind_t << 8 | the indicator's value */
    HFP_EV_COUNT
} hfp_event_t;

typedef struct {
    void *ctx;
    /* Bytes for the RFCOMM channel. */
    void (*send)(void *ctx, const uint8_t *p, size_t len);
    void (*event)(void *ctx, hfp_event_t ev, int value, const char *text);
    /* AG: set up (up, with the codec agreed) or release the audio connection (SCO or eSCO, by the caller). */
    void (*audio)(void *ctx, bool up, uint8_t codec);
} hfp_ops_t;

/* Ticks (about half a second) an HF waits for the answer to a command; RING repeats every HFP_RING_TICKS. */
#define HFP_CMD_TICKS  10u
#define HFP_RING_TICKS 6u
/* Longest line kept: an AG's +CIND=? answer with a dozen indicators. Longer lines are dropped (the AG answers ERROR).
 */
#define HFP_LINE_MAX   256u
#define HFP_QUEUE      8u
#define HFP_NUMBER_MAX 24u
/* Ticks an AG waits for AT+CHLD=? before the service level connection counts as up without it */
#define HFP_CHLD_TICKS 4u

/* The HF's view of the AG's indicators: their positions in +CIND (0: the AG has none of that name). */
typedef struct {
    uint8_t call, callsetup, callheld, service, signal, roam, battchg;
} hfp_ind_map_t;

typedef struct {
    hfp_ops_t ops;
    uint8_t   role;          /* hfp_role_t */
    bool      up;            /* the RFCOMM channel is open */
    bool      slc;           /* service level connection (HSP: the channel) */
    uint16_t  local_features;
    uint16_t  peer_features;
    bool      peer_brsf;     /* the peer told its features */
    uint8_t   peer_codecs;   /* bit n: codec n (AT+BAC); CVSD always */
    uint8_t   local_codecs;  /* bit n: codec n we take */
    uint8_t   codec;         /* agreed for the next audio connection, 0 none yet */
    uint8_t   codec_wait;    /* AG: +BCS sent for this codec, waiting for AT+BCS */
    uint8_t   codecs_failed; /* AG: bit n, the audio connection could not be set up with codec n (this SLC) */
    bool      audio_on;      /* the caller said the audio connection is up (hfp_audio_state) */
    bool      want_audio;    /* AG: set the audio up once the codec is agreed */
    uint8_t   call;          /* hfp_call_t */
    uint8_t   spk_gain, mic_gain;
    bool      cmer;          /* AG: indicator events on (AT+CMER) */
    bool      clip;          /* AG: caller ID on (AT+CLIP) */
    bool      cmee;          /* AG: extended errors (AT+CMEE) */
    uint8_t   ring_ticks;    /* AG: until the next RING */
    char      number[HFP_NUMBER_MAX];
    /* HF: the commands to send, one at a time */
    uint8_t   slc_step;
    char      q[HFP_QUEUE][40];
    uint8_t   q_head, q_n;
    bool      q_user[HFP_QUEUE]; /* the caller's command: its answer is an HFP_EV_RESULT */
    bool      waiting;
    uint8_t   wait_ticks;
    hfp_ind_map_t ind;
    uint8_t   ind_parsed;    /* HF: indicators named in +CIND=? */
    uint16_t  line_len;
    bool      line_over;
    char      line[HFP_LINE_MAX];
    uint8_t   i_call, i_setup, i_held; /* HF: the AG's indicators as they came */
    uint32_t  errors_sent, unknown, timeouts;
#if SOFTBR_WITH_CALL_OPTIONS
    uint8_t   other;         /* hfp_other_t */
    char      other_number[HFP_NUMBER_MAX];
    bool      in, other_in;  /* AG: the call (the other one) came in */
    bool      idx2;          /* AG: the call is number 2 of +CLCC, the other one number 1 */
    bool      ccwa;          /* AG: call waiting notices on (AT+CCWA) */
    bool      in_band;       /* the AG plays its ring tone over the audio connection (+BSIR) */
    bool      vr;            /* voice recognition runs */
    uint8_t   slc_ticks;     /* AG: until the connection counts as up without AT+CHLD=? */
    uint8_t   inds[HFP_INDS]; /* AG: what +CIND says */
    uint8_t   ind_off;       /* AG: bit n, indicator n of +CIND switched off (AT+BIA) */
    bool      waiting_call;  /* HF: the call that comes in does so next to an active one */
    uint8_t   chld;          /* HF: what we asked for last (hfp_chld_t), 0xFF nothing: says which call is left */
    uint8_t   settle;        /* HF: ticks until a state that is probably passing counts */
    bool      batt_on;       /* HF: the AG takes the battery level (+BIND: 2,1) */
    uint8_t   batt;          /* HF: our battery 0..100, 0xFF not told */
#endif
} hfp_t;

void hfp_init(hfp_t *h, hfp_role_t role, const hfp_ops_t *ops);
/* Codecs taken, bit n for codec n (default: CVSD and mSBC). Before hfp_connected. */
void hfp_set_codecs(hfp_t *h, uint8_t mask);
/* The RFCOMM channel opened (the HF then starts the service level connection) or closed. */
void hfp_connected(hfp_t *h);
void hfp_disconnected(hfp_t *h);
void hfp_input(hfp_t *h, const uint8_t *p, size_t len);
void hfp_tick(hfp_t *h);
/* The caller's report: the audio connection is up or down. */
void hfp_audio_state(hfp_t *h, bool on);

/* Either role: ask for the audio connection (AG: codec negotiation, then ops.audio; HF: AT+BCC, or the AG's
 * part with HSP's button), and end it (AG: ops.audio; HF/HS: nothing to send in HFP, the caller releases it). */
bool hfp_audio_connect(hfp_t *h);
bool hfp_audio_disconnect(hfp_t *h);
/* AG: the audio connection could not be set up with this codec (mSBC needs eSCO, which the peer or the link did not
 * give): codec negotiation again without it for the rest of the service level connection (CVSD, which every HF
 * takes). False for CVSD or without codec negotiation: nothing else to try. */
bool hfp_ag_codec_failed(hfp_t *h, uint8_t codec);
/* Volume 0..15: the AG tells the HF (+VGS, +VGM), the HF tells the AG (AT+VGS, AT+VGM). */
bool hfp_set_speaker(hfp_t *h, uint8_t gain);
bool hfp_set_mic(hfp_t *h, uint8_t gain);

/* AG calls: an incoming call (rings until answered), an outgoing one (dialing, alerting), answered on either side,
 * ended. */
bool hfp_ag_incoming(hfp_t *h, const char *number);
bool hfp_ag_outgoing(hfp_t *h);
bool hfp_ag_alerting(hfp_t *h);
bool hfp_ag_answered(hfp_t *h);
bool hfp_ag_ended(hfp_t *h);
/* HF calls: answer, hang up or refuse, dial (NULL: the last number again). HS: the button. */
bool hfp_hf_answer(hfp_t *h);
bool hfp_hf_hangup(hfp_t *h);
bool hfp_hf_dial(hfp_t *h, const char *number);
bool hfp_hs_button(hfp_t *h);
#if SOFTBR_WITH_CALL_OPTIONS
/* AG: what the caller has, before hfp_connected: voice recognition, a ring tone of its own over the audio connection. */
void hfp_ag_set_options(hfp_t *h, bool voice_recognition, bool in_band_ring);
/* Two calls: AG: done and told to the HF; HF: asked for. False: not possible now. */
bool hfp_chld(hfp_t *h, hfp_chld_t what);
/* HF: a tone for the active call. */
bool hfp_hf_dtmf(hfp_t *h, char tone);
/* Voice recognition on or off, either role. */
bool hfp_voice_recognition(hfp_t *h, bool on);
/* HF: our battery, 0..100; told now and with every connection. */
bool hfp_hf_battery(hfp_t *h, uint8_t percent);
/* AG: service 0..1, signal 0..5, roaming 0..1, battery 0..5. */
bool hfp_ag_indicator(hfp_t *h, hfp_ind_t which, uint8_t value);
#endif
/* HF: room for another command (hfp_hf_dtmf and the like return false without it). */
bool hfp_hf_room(const hfp_t *h);
/* HF/HS: any AT command of the caller's ("AT+..." without the CR); its answer comes as HFP_EV_RESULT. */
bool hfp_send_command(hfp_t *h, const char *cmd);

bool hfp_is_ag(const hfp_t *h);

#ifdef __cplusplus
}
#endif
