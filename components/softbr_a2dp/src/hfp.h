/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Hands-Free Profile 1.8 (Audio Gateway and Hands-Free unit) and Headset Profile 1.2 (Audio Gateway and Headset):
 * the AT commands and result codes over one RFCOMM channel. Service level connection, codec negotiation (CVSD and
 * mSBC), a minimal call model (one call: incoming, outgoing, active), volume, and the audio connection's start and
 * end, which the caller sets up (ops.audio). No heap, no locks: every call from one task.
 *
 * Unknown AT commands are answered with ERROR; an HF whose command is not answered gives it up after
 * HFP_CMD_TICKS and goes on, so neither side waits for ever.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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

/* What this implementation does: no three-way calling, no echo cancelling, no voice recognition, no HF indicators,
 * no in-band ring tone, and no S4/T2 settings (they need EDR eSCO packets, which these radios cannot send). */
#define HFP_AG_FEATURES (HFP_AGF_REJECT | HFP_AGF_ECS | HFP_AGF_EXT_ERR | HFP_AGF_CODEC_NEG)
#define HFP_HF_FEATURES (HFP_HFF_CLI | HFP_HFF_VOLUME | HFP_HFF_ECS | HFP_HFF_CODEC_NEG)

/* Call states, as the AG's indicators have them. */
typedef enum {
    HFP_CALL_IDLE = 0,
    HFP_CALL_INCOMING,  /* callsetup 1: ringing */
    HFP_CALL_DIALING,   /* callsetup 2 */
    HFP_CALL_ALERTING,  /* callsetup 3 */
    HFP_CALL_ACTIVE,    /* call 1 */
} hfp_call_t;

typedef enum {
    HFP_EV_CONNECTED = 1, /* service level connection up (HSP: the RFCOMM channel) */
    HFP_EV_CODEC,         /* value: the codec agreed for the next audio connection */
    HFP_EV_AUDIO_REQ,     /* AG: the HF asked for audio (AT+BCC, or HSP's button with no audio up) */
    HFP_EV_CALL,          /* value: hfp_call_t, the call's new state (both roles) */
    HFP_EV_RING,          /* HF/HS: RING */
    HFP_EV_CLIP,          /* HF: the caller's number (text) */
    HFP_EV_ANSWER,        /* AG: the HF answered (ATA) */
    HFP_EV_HANGUP,        /* AG: the HF ended or refused the call (AT+CHUP) */
    HFP_EV_DIAL,          /* AG: the HF dials (text: the number, empty for redial) */
    HFP_EV_BUTTON,        /* HSP AG: AT+CKPD=200 */
    HFP_EV_SPK_GAIN,      /* value 0..15: AT+VGS / +VGS */
    HFP_EV_MIC_GAIN,      /* value 0..15: AT+VGM / +VGM */
    HFP_EV_RESULT,        /* HF/HS: the answer to an AT command of the caller's (value 0 OK, else 1) */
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
    uint32_t  errors_sent, unknown, timeouts;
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
/* HF/HS: any AT command of the caller's ("AT+..." without the CR); its answer comes as HFP_EV_RESULT. */
bool hfp_send_command(hfp_t *h, const char *cmd);

bool hfp_is_ag(const hfp_t *h);

#ifdef __cplusplus
}
#endif
