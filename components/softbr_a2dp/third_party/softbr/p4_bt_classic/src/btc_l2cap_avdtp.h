/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Bluetooth Classic L2CAP + SDP + AVDTP 1.3 Source + AVRCP 1.5 Engine.
 *
 * Host-testable C++17 protocol layer operating over complete L2CAP PDUs on ACL handle 0x0B00.
 *
 * Local change: also the A2DP sink role (btc_upper_set_role), with AVRCP for a sink in btc_avrcp.cpp.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bt_classic.h"
#include "btc_aac.h"
#include "btc_browse.h"
#include "btc_cover.h"
#include "sbc_enc.h"
#include "softbr_features.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BTC_L2CAP_PSM_SDP   0x0001u
#define BTC_L2CAP_PSM_RFCOMM 0x0003u /* Local change: voice (HFP, HSP) */
#define BTC_L2CAP_PSM_AVCTP 0x0017u
#define BTC_L2CAP_PSM_AVDTP 0x0019u

#define BTC_L2CAP_MAX_CHANS (SOFTBR_WITH_VOICE != 0 && (SOFTBR_WITH_SOURCE != 0 || SOFTBR_WITH_SINK != 0) ? 10u : 8u)
#define BTC_L2CAP_LOCAL_MTU 668u /* Fits inside BR_ACL_SDU_MAX (672 B = 4 B L2CAP hdr + 668 B payload) */

typedef enum {
    BTC_CHAN_CLOSED = 0,
    BTC_CHAN_WAIT_CONN_RSP,
    BTC_CHAN_CONFIG,
    BTC_CHAN_OPEN,
    BTC_CHAN_WAIT_DISCONN_RSP,
} btc_chan_state_t;

typedef enum {
    BTC_CHAN_ROLE_NONE = 0,
    BTC_CHAN_ROLE_SDP_CLIENT,
    BTC_CHAN_ROLE_SDP_SERVER,
    BTC_CHAN_ROLE_AVDTP_SIG,
    BTC_CHAN_ROLE_AVDTP_MEDIA,
    BTC_CHAN_ROLE_AVCTP,
    BTC_CHAN_ROLE_RFCOMM, /* Local change: voice */
    BTC_CHAN_ROLE_BROWSE, /* Local change: AVRCP browsing (btc_browse.h) */
    BTC_CHAN_ROLE_COVER,  /* Local change: cover art (btc_cover.h), and the question where it is */
    BTC_CHAN_ROLE_SDP_COVER,
} btc_chan_role_t;

typedef struct {
    btc_chan_state_t state;
    btc_chan_role_t  role;
    uint16_t         psm;
    uint16_t         local_cid;
    uint16_t         remote_cid;
    uint16_t         remote_mtu;
    bool             local_cfg_sent;
    bool             local_cfg_acked;
    bool             remote_cfg_rcvd;
    bool             outgoing;         /* Local change: we asked for it */
} btc_l2cap_chan_t;

/* Local change: the A2DP sink role, the rest of AVDTP 1.3 for both stream end point types, and AVRCP for a sink
 * (btc_avrcp.cpp). See UPSTREAM.txt. */
typedef enum {
    BTC_UPPER_SOURCE = 0, /* the local stream end point sends audio (upstream's only role) */
    BTC_UPPER_SINK,       /* it receives audio; AVRCP controller, and target for the absolute volume */
} btc_upper_role_t;

/* The state of the local stream end point (AVDTP 1.3), btc_upper_sep_state. */
typedef enum {
    BTC_SEP_IDLE = 0,
    BTC_SEP_CONFIGURED,
    BTC_SEP_OPEN,
    BTC_SEP_STREAMING,
    BTC_SEP_CLOSING,   /* CLOSE accepted, the media channel still open */
    BTC_SEP_ABORTING,  /* ABORT accepted, likewise */
} btc_sep_state_t;

/* AVDTP signal identifiers, as btc_upper_ops_t.on_avdtp_result names them. */
#define BTC_AVDTP_DISCOVER             0x01u
#define BTC_AVDTP_GET_CAPABILITIES     0x02u
#define BTC_AVDTP_SET_CONFIGURATION    0x03u
#define BTC_AVDTP_GET_CONFIGURATION    0x04u
#define BTC_AVDTP_RECONFIGURE          0x05u
#define BTC_AVDTP_OPEN                 0x06u
#define BTC_AVDTP_START                0x07u
#define BTC_AVDTP_CLOSE                0x08u
#define BTC_AVDTP_SUSPEND              0x09u
#define BTC_AVDTP_ABORT                0x0Au
#define BTC_AVDTP_SECURITY_CONTROL     0x0Bu
#define BTC_AVDTP_GET_ALL_CAPABILITIES 0x0Cu
#define BTC_AVDTP_DELAYREPORT          0x0Du

/* Error codes of AVDTP and of A2DP, in the rejects sent and received. */
#define BTC_AVDTP_ERR_BAD_HEADER_FORMAT          0x01u
#define BTC_AVDTP_ERR_BAD_LENGTH                 0x11u
#define BTC_AVDTP_ERR_BAD_ACP_SEID               0x12u
#define BTC_AVDTP_ERR_SEP_IN_USE                 0x13u
#define BTC_AVDTP_ERR_SEP_NOT_IN_USE             0x14u
#define BTC_AVDTP_ERR_BAD_SERV_CATEGORY          0x17u
#define BTC_AVDTP_ERR_BAD_PAYLOAD_FORMAT         0x18u
#define BTC_AVDTP_ERR_NOT_SUPPORTED_COMMAND      0x19u
#define BTC_AVDTP_ERR_INVALID_CAPABILITIES       0x1Au
#define BTC_AVDTP_ERR_BAD_MEDIA_TRANSPORT_FORMAT 0x23u
#define BTC_AVDTP_ERR_BAD_CP_FORMAT              0x27u
#define BTC_AVDTP_ERR_UNSUPPORTED_CONFIGURATION  0x29u
#define BTC_AVDTP_ERR_BAD_STATE                  0x31u
#define BTC_A2DP_ERR_INVALID_CODEC_TYPE          0xC1u
#define BTC_A2DP_ERR_NOT_SUPPORTED_CODEC_TYPE    0xC2u
#define BTC_A2DP_ERR_INVALID_SAMPLING_FREQUENCY  0xC3u
#define BTC_A2DP_ERR_NOT_SUPPORTED_SAMPLING_FREQ 0xC4u
#define BTC_A2DP_ERR_INVALID_CHANNEL_MODE        0xC5u
#define BTC_A2DP_ERR_NOT_SUPPORTED_CHANNEL_MODE  0xC6u
#define BTC_A2DP_ERR_INVALID_SUBBANDS            0xC7u
#define BTC_A2DP_ERR_NOT_SUPPORTED_SUBBANDS      0xC8u
#define BTC_A2DP_ERR_INVALID_ALLOCATION_METHOD   0xC9u
#define BTC_A2DP_ERR_NOT_SUPPORTED_ALLOCATION    0xCAu
#define BTC_A2DP_ERR_INVALID_MINIMUM_BITPOOL     0xCBu
#define BTC_A2DP_ERR_NOT_SUPPORTED_MIN_BITPOOL   0xCCu
#define BTC_A2DP_ERR_INVALID_MAXIMUM_BITPOOL     0xCDu
#define BTC_A2DP_ERR_NOT_SUPPORTED_MAX_BITPOOL   0xCEu
#define BTC_A2DP_ERR_INVALID_BLOCK_LENGTH        0xDDu
#define BTC_A2DP_ERR_INVALID_CP_TYPE             0xE0u
#define BTC_A2DP_ERR_INVALID_CP_FORMAT           0xE1u
/* Not on the air: the peer answered with a general reject, or not within BTC_AVDTP_RSP_TICKS. */
#define BTC_AVDTP_ERR_GENERAL_REJECT             0xFEu
#define BTC_AVDTP_ERR_TIMEOUT                    0xFFu

/* The stream's configuration (btc_upper_ops_t.on_stream_config, btc_upper_stream_config). */
typedef struct {
    uint8_t      remote_seid;
    uint8_t      codec_ie[4];      /* the SBC codec information element (A2DP 4.3.2), one choice in every field */
    sbc_params_t sbc;              /* the same, decoded; bitpool: the largest the configuration allows */
    uint8_t      bitpool_min;
    uint8_t      bitpool_max;
    bool         delay_reporting;  /* the sink reports its delay (AVDTP 1.3 delay reporting) */
    bool         scms_t;           /* SCMS-T content protection: a byte before each media payload */
#if SOFTBR_WITH_AAC
    uint8_t      codec;            /* BTC_CODEC_SBC, or BTC_CODEC_AAC: then aac_ie, and the SBC fields are 0 */
    uint8_t      aac_ie[BTC_AAC_IE_LEN];
#endif
} btc_stream_cfg_t;

/* The player of a source, for the AVRCP target (btc_upper_ops_t.player_take). Texts are UTF-8 and terminated. */
#if SOFTBR_WITH_TRACK_INFO
#define BTC_TRACK_TEXT  128u
#define BTC_TRACK_GENRE (SOFTBR_WITH_COVER_ART ? 17u : 32u) /* so that a track's attributes fit one frame */
#else
#define BTC_TRACK_TEXT  1u
#define BTC_TRACK_GENRE 1u
#endif
#define BTC_PLAYER_AUTO  0xFEu /* btc_player_t.status: playing while the stream runs, else paused */
#define BTC_PLAYER_MODES 4u    /* AVRCP's equalizer 1, repeat 2, shuffle 3, scan 4; each has a value of 1 (off) up */
static inline uint8_t btc_player_mode_values(unsigned mode) { return mode == 1u ? 0x06u : mode == 2u ? 0x1Eu : 0x0Eu; } /* bits */
#define BTC_BATTERY_MAX  4u    /* 0 normal, 1 warning, 2 critical, 3 external power, 4 full */
typedef struct {
    uint8_t  status;                    /* 0 stopped, 1 playing, 2 paused, 3 seeking forward, 4 back, or _AUTO */
    uint8_t  battery;                   /* of this device; 0xFF: not told */
    uint8_t  mode[BTC_PLAYER_MODES];    /* mode n in [n - 1] */
    uint8_t  allowed[BTC_PLAYER_MODES]; /* bit v: the mode takes value v; 0: the player does not have it */
    uint8_t  track_serial;              /* counts the tracks, and the jumps within one */
    uint8_t  jump_serial;
    bool     has_track;
    uint32_t position_ms;               /* now; 0xFFFFFFFF: unknown */
    uint64_t uid;                       /* the track's in the library (btc_library_t), 0: none */
    uint32_t track, tracks, duration_ms; /* 0: unknown */
    char     title[BTC_TRACK_TEXT];
    char     artist[BTC_TRACK_TEXT];
    char     album[BTC_TRACK_TEXT];
    char     genre[BTC_TRACK_GENRE];
} btc_player_t;

#define BTC_AVRCP_EVENTS 14u /* AVRCP's events have the numbers 1 to 13 */

/* What the AVRCP controller of a sink learns from the target (btc_upper_ops_t.on_avrcp_event). */
typedef enum {
    BTC_AVRCP_EVT_EVENTS = 1,   /* value: the events the target can notify, bit n for event n */
    BTC_AVRCP_EVT_PLAY_STATUS,  /* value: 0 stopped, 1 playing, 2 paused, 3 seeking forward, 4 back, 0xFF error */
    BTC_AVRCP_EVT_TRACK,        /* value: the track's UID; 0: a track without one, all ones: no track */
    BTC_AVRCP_EVT_POSITION,     /* value: the playing position in ms, 0xFFFFFFFF when there is none */
    BTC_AVRCP_EVT_ATTRIBUTE,    /* attr: 1 title, 2 artist, 3 album, 4 track number, 5 tracks, 6 genre,
                                 * 7 playing time in ms; text and len (not terminated), charset (0x006A UTF-8) */
    BTC_AVRCP_EVT_KEY,          /* the answer to btc_upper_avrcp_key: attr the key (bt_classic_media_cmd_t),
                                 * value 1 accepted, 0 not */
    BTC_AVRCP_EVT_DURATION,     /* value: the track's playing time in ms */
    BTC_AVRCP_EVT_MODE,         /* attr: the player's mode (1 equalizer, 2 repeat, 3 shuffle, 4 scan), value: its value */
    BTC_AVRCP_EVT_BATTERY,      /* value: the target's battery (BTC_BATTERY_MAX) */
} btc_avrcp_event_id_t;

typedef struct {
    btc_avrcp_event_id_t id;
    uint32_t       attr;
    uint64_t       value;
    const uint8_t *text;
    uint16_t       len;
    uint16_t       charset;
} btc_avrcp_event_t;

typedef struct {
    void *ctx;
    /* Sends a complete L2CAP SDU (`[len_lo, len_hi, cid_lo, cid_hi, payload...]`) over ACL 0x0B00. */
    bool (*send_l2cap_pdu)(void *ctx, const uint8_t *l2cap_sdu, uint16_t sdu_len);
    void (*on_avdtp_ready)(void *ctx, const sbc_params_t *negotiated_sbc, uint16_t media_mtu);
    void (*on_stream_state)(void *ctx, bool streaming);
    void (*on_avrcp_state)(void *ctx, bool connected);
    void (*on_media_cmd)(void *ctx, bt_classic_media_cmd_t cmd);
    void (*on_peer_volume)(void *ctx, uint8_t vol_0_255);
    /* Local change: the calls below are new; any may be NULL. */
    /* The stream was configured or reconfigured; NULL: it has no configuration any more (closed, aborted). */
    void (*on_stream_config)(void *ctx, const btc_stream_cfg_t *cfg);
    /* Sink: a media packet (RTP header onwards) while the stream is started; see btc_media_rx.h. */
    void (*on_media_rx)(void *ctx, const uint8_t *pkt, uint16_t len);
    /* Source: the sink's delay report, in 1/10 ms. */
    void (*on_delay_report)(void *ctx, uint16_t delay_100us);
    /* The answer to an AVDTP command of ours: error 0 accepted, else the peer's error code (BTC_AVDTP_ERR_*). */
    void (*on_avdtp_result)(void *ctx, uint8_t sig_id, uint8_t error);
    /* Sink: what the AVRCP target reported. */
    void (*on_avrcp_event)(void *ctx, const btc_avrcp_event_t *ev);
    /* Source: the player, which stays as it is until player_give; NULL: play status only, from the stream. */
    const btc_player_t *(*player_take)(void *ctx);
    void (*player_give)(void *ctx);
    /* Local change, voice (btc_upper_set_voice): the RFCOMM channel (PSM 0x0003) opened (ours: we asked for it; mtu:
     * the peer's) or closed; a frame on it; the answer to btc_upper_sdp_query: the attribute lists of the matching
     * records (an SDP data element sequence, valid until the next question, which may be asked from this call) or
     * NULL when the peer had no answer. Any may be NULL. */
    void (*on_rfcomm_chan)(void *ctx, bool open, bool ours, uint16_t mtu);
    void (*on_rfcomm_pdu)(void *ctx, const uint8_t *p, uint16_t len);
    void (*on_sdp_result)(void *ctx, uint16_t uuid, const uint8_t *lists, uint16_t len);
    /* Local change: whether the link is encrypted. While it is not, only SDP is served and asked (Core Spec Vol 3
     * Part C 5.2.2.8, security mode 4); the peer's other channel requests get "security block". NULL: not checked. */
    bool (*link_encrypted)(void *ctx);
    /* Local change: encryption is off for a moment (a key refresh, a role switch) and comes back: a stream goes on, its
     * packets wait until then. NULL: never. */
    bool (*link_paused)(void *ctx);
#if SOFTBR_WITH_AAC
    /* AAC pass-through (btc_upper_request_codec): a codec one of the sink's end points has (`ie`: its codec
     * information element), and the end of a change of codec (BTC_SWITCH_*). Either may be NULL. */
    void (*on_peer_codec)(void *ctx, uint8_t seid, uint8_t codec_type, const uint8_t *ie, uint8_t ie_len);
    void (*on_codec_switch)(void *ctx, uint8_t result);
#endif
#if SOFTBR_WITH_BROWSING
    /* Source: what a controller may browse; NULL, or without a count: nothing. Sink: the answers to btc_upper_browse;
     * NULL: it does not browse. */
    const btc_library_t *library;
    void (*on_browse)(void *ctx, const btc_browse_event_t *ev);
#endif
#if SOFTBR_WITH_COVER_ART
    /* Source: the picture of its track (btc_cover.h); NULL: it never has one. Sink: the source's pictures; NULL: it does
     * not ask for them. */
    const btc_cover_t *cover;
    void (*on_cover)(void *ctx, const btc_cover_event_t *ev);
#endif
#if SOFTBR_WITH_ERTM
    /* Whether a frame of browsing or cover art may go now; false: later (btc_browse_resume). NULL: always. */
    bool (*gap_may_send)(void *ctx);
    void (*gap_sent)(void *ctx); /* one that it let go is on its way; may be NULL */
#endif
} btc_upper_ops_t;

/* A change of codec (btc_upper_request_codec): under way, done, refused by the sink (the stream is SBC), or failed
 * (signalling refused or unanswered). */
#define BTC_SWITCH_PENDING 0u
#define BTC_SWITCH_OK      1u
#define BTC_SWITCH_REFUSED 2u
#define BTC_SWITCH_FAILED  3u
/* btc_upper_on_tick calls (about two a second) that the questions before the change may take, and then the change. */
#define BTC_SWITCH_TICKS 12u

/* A sink that answers the request for the audio signalling channel with "no resources" is asked again after
 * BTC_UPPER_AUDIO_RETRY_TICKS calls of btc_upper_on_tick, at most BTC_UPPER_AUDIO_RETRIES times. */
#define BTC_UPPER_AUDIO_RETRY_TICKS 2u
#define BTC_UPPER_AUDIO_RETRIES     4u

/* One L2CAP frame of the link, kept for a diagnosis (btc_upper_trace_read). */
#if !SOFTBR_WITH_DIAG
#undef BTC_UPPER_TRACE
#define BTC_UPPER_TRACE 1u /* Local change: none kept */
#elif !defined(BTC_UPPER_TRACE)
#define BTC_UPPER_TRACE 64u
#endif
typedef struct {
    uint8_t  dir;   /* 0 sent, 1 received, 2 received but shorter than its header says (dropped) */
    uint8_t  tick;  /* btc_upper_on_tick calls since btc_upper_trace_clear, about two a second; stops at 255 */
    uint16_t cid;   /* the channel the frame is addressed to: the peer's for a sent frame, ours for a received one */
    uint16_t len;   /* payload length from the frame's header */
    uint8_t  d[24]; /* first payload bytes: enough for an SDP request or a set of AVDTP capabilities */
} btc_upper_rec_t;

/* Local change: AVDTP commands of ours wait here while one is answered; the largest is RECONFIGURE, with AAC the
 * SET_CONFIGURATION of a change of codec. */
#define BTC_AVDTP_CMD_QUEUE   3u
#if SOFTBR_WITH_AAC
#define BTC_AVDTP_CMD_PARAMS  16u
#else
#define BTC_AVDTP_CMD_PARAMS  14u
#endif
/* A signalling message that came in fragments (start, continue and end packets) is put together here. */
#ifndef BTC_AVDTP_REASSEMBLY
#define BTC_AVDTP_REASSEMBLY  128u
#endif
/* Ticks (about half a second each) for an answer to an AVDTP command, and that an acceptor waits for the peer to set
 * up the stream (and to open AVRCP) before it does so itself. */
#define BTC_AVDTP_RSP_TICKS     8u
#define BTC_UPPER_ACP_WAIT_TICKS 4u

typedef struct {
    uint8_t sig;
    uint8_t len;
    uint8_t p[BTC_AVDTP_CMD_PARAMS];
} btc_avdtp_cmd_t;

/* Local change, voice: the SDP records served, next to the A2DP ones or instead of them (btc_upper_set_voice), and the
 * RFCOMM server channels they name. */
#define BTC_VOICE_REC_HFP_AG 0x01u
#define BTC_VOICE_REC_HSP_AG 0x02u
#define BTC_VOICE_REC_HFP_HF 0x04u
#define BTC_VOICE_REC_HSP_HS 0x08u
/* In the HFP records, as in +BRSF: the gateway has voice recognition, a ring tone of its own; either side has echo
 * cancelling */
#define BTC_VOICE_AG_RECOGNITION  0x10u
#define BTC_VOICE_AG_RING_TONE    0x20u
#define BTC_VOICE_ECHO_CANCELLING 0x40u
#define BTC_VOICE_WIDE_BAND       0x80u /* mSBC */
#define BTC_VOICE_AG_TAGS         0x200u /* the gateway has numbers for voice tags */
#define BTC_VOICE_AG_STATUS       0x100u /* the gateway tells what its voice recognition does and hears */
#define BTC_RFCOMM_CH_HFP_AG 1u
#define BTC_RFCOMM_CH_HSP_AG 2u
#define BTC_RFCOMM_CH_HFP_HF 3u
#define BTC_RFCOMM_CH_HSP_HS 4u
/* The answer to one SDP question of the voice client, put together from its parts; a longer one is cut there (the
 * attributes asked for of two or three records take about 40 bytes each). */
#ifndef BTC_SDP_ANSWER_MAX
#define BTC_SDP_ANSWER_MAX 512u
#endif

typedef struct btc_upper {
    btc_upper_ops_t  ops;
    uint8_t          preferred_bitpool;
    bool             prefer_44k1;
    bool             prefer_32k;    /* take 32 kHz when the speaker offers it (btc_upper_set_prefer_32k) */

    /* Local change: settings of the roles (btc_upper_set_role and the setters below); btc_upper_reset keeps them. */
    uint8_t          role;             /* btc_upper_role_t */
    uint8_t          sink_bitpool_max; /* the largest bitpool the sink offers, 53 unless set (up to 250) */
    bool             offer_scms_t;     /* the sink offers SCMS-T content protection */
    bool             delay_reporting;  /* source: asks for delay reports; sink: offers them (on with the role) */
    uint16_t         sink_delay;       /* what the sink reports, 1/10 ms */

    uint8_t          next_sig_id;
    btc_l2cap_chan_t chans[BTC_L2CAP_MAX_CHANS];

    /* SDP discovery state */
    bool             sdp_done;
    uint16_t         sdp_tx_id;

    /* AVDTP Source state */
    uint8_t          avdtp_tx_label;
    uint8_t          sep_list[8];
    uint8_t          sep_count;
    uint8_t          sep_probe_idx;
    uint8_t          chosen_acp_seid;
    bool             chosen_has_delay_report;
    sbc_params_t     negotiated_sbc;
    /* The bitpools the configuration allows: the stream starts at negotiated_sbc.bitpool and may use any of them
     * (btc_rate.h). */
    uint8_t          negotiated_bitpool_min;
    uint8_t          negotiated_bitpool_max;
    bool             avdtp_configured;
    bool             avdtp_opened;
    bool             avdtp_streaming;
    bool             start_requested;
    bool             avrcp_opened_once;

    /* RTP state */
    uint16_t         rtp_seq;
    uint32_t         rtp_timestamp;
    uint32_t         rtp_ssrc;

    /* AVRCP state */
    uint8_t          avctp_tx_label;
    bool             vol_notify_pending;
    uint8_t          vol_notify_label;
    uint8_t          current_vol_7bit; /* 0x00..0x7F */
    bool             peer_abs_volume;  /* the peer accepted SetAbsoluteVolume (btc_upper_peer_sets_volume) */

    /* The peer's refusal of the audio signalling channel: its L2CAP result (btc_upper_audio_refusal), the ticks
     * until the request goes out again and how many times it has. */
    uint16_t         audio_refusal;
    uint8_t          audio_retry_in;
    uint8_t          audio_retries;

    /* Local change: the rest of AVDTP. initiator: btc_upper_start_initiator was called, so this side sets up the
     * stream and opens AVRCP; an acceptor waits acp_wait and avrcp_wait ticks for the peer to do it. */
    bool             initiator;
    uint8_t          acp_wait;
    uint8_t          avrcp_wait;
    uint8_t          sep_state;        /* btc_sep_state_t */
    bool             caps_basic;       /* the peer refused GET_ALL_CAPABILITIES: GET_CAPABILITIES from then on */
    bool             avctp_extra;      /* our AVCTP request crossed the peer's: ours is closed when it connects */
    btc_stream_cfg_t cfg;              /* valid while sep_state is not BTC_SEP_IDLE */
    uint8_t          cfg_next[4];      /* the codec of a SET_CONFIGURATION or RECONFIGURE of ours not yet answered */
    bool             cfg_next_delay;
    bool             cfg_next_cp;
    uint16_t         peer_delay;
    bool             vol_due;          /* our volume could not be told (encryption off, queue full): on the next tick */
    uint8_t          cmd_sig;          /* the command waiting for its answer, 0 none */
    uint8_t          cmd_ticks;
    uint8_t          cmd_n;
    bool             cmd_held;         /* some of them wait for encryption: a new one goes behind them */
    btc_avdtp_cmd_t  cmd_q[BTC_AVDTP_CMD_QUEUE];
    uint8_t          frag_hdr;         /* the message being put together: its first byte, its signal, the packets */
    uint8_t          frag_sig;         /* still to come (0: none) and the bytes so far (0xFFFF: too many) */
    uint8_t          frag_left;
    uint16_t         frag_len;
    uint8_t          frag[BTC_AVDTP_REASSEMBLY];
    /* AVRCP (btc_avrcp.cpp). The controller: the events the target notifies (bit n: event n) and those registered
     * for, now and ever, and the label each registration went out with (0xFF: none open); the questions without an answer yet, the ticks since they were asked and how often; a new
     * track whose registration is not renewed yet; the key held down; a source has set the volume; our battery (kept
     * by btc_upper_reset, 0xFF: not told); the track's attributes as they come, maybe in parts. */
    uint16_t         avrcp_events;
    uint16_t         avrcp_regs;
    uint16_t         ct_seen;
    uint8_t          ct_label[BTC_AVRCP_EVENTS];
    uint8_t          ct_want, ct_wait, ct_tries;
    bool             ct_track_told;
    uint8_t          ct_held;
    uint8_t          ct_held_ticks;
    bool             ct_volume_set;
    uint8_t          ct_battery;
    struct {
        uint8_t  left;    /* attributes still to come */
        uint8_t  parts;
        uint8_t  head_n;
        uint8_t  head[8]; /* the present one's ID, character set and length */
        uint16_t rest;    /* of its text: to come, and kept */
        uint16_t have;
        uint8_t  text[BTC_TRACK_TEXT];
    } ct_text;
    /* The target: the events a controller registered for, those it has yet to be told and those it ever asked for,
     * each one's label; the player as last looked at; the position told last and how often it wants it; the key held
     * down there. */
    struct {
        uint16_t regs, due, seen;
        uint8_t  label[BTC_AVRCP_EVENTS];
        uint8_t  status, battery, track_serial, jump_serial;
        uint16_t library_serial, library_list;
        uint8_t  mode[BTC_PLAYER_MODES];
        bool     ended;
        uint8_t  held, held_ticks;
        uint16_t interval_s;
        uint32_t told_ms;
    } tg;

    /* Local change, voice. voice_recs: the records served (BTC_VOICE_REC_*, 0: A2DP's), a setting kept by
     * btc_upper_reset; with it the AVDTP and AVCTP channels are refused and PSM 0x0003 is taken. The SDP question
     * of btc_upper_sdp_query (a UUID, 0 none) and its answer so far. rfcomm_extra: our RFCOMM request crossed the
     * peer's, ours goes when it connects. */
    uint16_t         voice_recs;
    bool             voice_only; /* and nothing else: no AVDTP, no AVCTP */
    bool             sdp_voice; /* the SDP client's channel is the voice client's */
    uint16_t         sdp_uuid;
    uint16_t         sdp_ans_len;
    bool             rfcomm_extra;
    uint8_t          sdp_ans[BTC_SDP_ANSWER_MAX];
    /* Local change, voice2: L2CAP echo requests sent (btc_upper_echo) and the answers, a test load for the ACL. */
    uint32_t         echo_tx;
    uint32_t         echo_rx;
    uint32_t         echo_rx_bytes;

#if SOFTBR_WITH_AAC
    /* AAC pass-through: a change of codec under way, and what the sink's end points offer (asked once a link). */
    struct {
        uint8_t  step;       /* SW_* (btc_l2cap_avdtp.cpp), 0: none */
        uint8_t  ticks;
        uint8_t  idx;        /* the end point being asked, in sep_list */
        uint32_t noted;      /* the end points of sep_list that have told their codec, a bit each */
        bool     asked;      /* all of them were asked */
        uint8_t  seid;       /* the one with AAC in use, or the first of `aac`; 0: none. Its codec element, and whether */
        uint8_t  caps[BTC_AAC_IE_LEN]; /* it reports its delay */
        bool     delay;
        struct {
            uint8_t seid;
            uint8_t caps[BTC_AAC_IE_LEN];
            bool    delay;
        } aac[BTC_AAC_SEPS]; /* the end points with AAC-LC: one may take a rate another does not */
        uint8_t  aac_n;
        uint8_t  codec;      /* what the stream changes to: AAC-LC at rate, channels, bitrate, or SBC */
        uint8_t  channels;
        uint32_t rate;
        uint32_t bitrate;
        uint8_t  ie[BTC_AAC_IE_LEN]; /* the AAC configuration for it */
        bool     refused;    /* the sink takes no such AAC: SBC stays or comes back */
        uint8_t  sbc_seid;   /* the SBC stream to come back to */
        uint8_t  sbc_ie[4];
        bool     sbc_delay;
    } sw;
#endif

#if SOFTBR_WITH_BROWSING
    btc_browse_t     br;
#endif
#if SOFTBR_WITH_COVER_ART
    btc_cover_link_t cv;
#endif

    /* The frames of the current or the last link, media packets left out. Kept last in the struct: btc_upper_reset
     * clears everything before them. */
    btc_upper_rec_t  trace[BTC_UPPER_TRACE];
    uint16_t         trace_n;
    uint8_t          trace_tick;
} btc_upper_t;

void btc_upper_init(btc_upper_t *u, const btc_upper_ops_t *ops, uint8_t preferred_bitpool, bool prefer_44k1);
/* For the next stream configuration: 32 kHz when the speaker offers it, else the usual choice. btc_upper_reset
 * clears it: the caller sets it again before each connection. */
void btc_upper_set_prefer_32k(btc_upper_t *u, bool on);
void btc_upper_reset(btc_upper_t *u);

/* The layer's clock, to be called about twice a second while the link is up: it times the request for the audio
 * channel that is sent again and the records of the trace. */
void btc_upper_on_tick(btc_upper_t *u);

/* Local change: whether a frame to this channel of the peer's is the stream's. */
bool btc_upper_is_media(const btc_upper_t *u, uint16_t remote_cid);

/* The L2CAP result with which the peer refused the audio signalling channel (0x0004 "no resources": it is busy,
 * as headphones that play from another device are), or 0 when it has not refused or the channel is open since. */
uint16_t btc_upper_audio_refusal(const btc_upper_t *u);

/* The trace of L2CAP frames: emptied where a new link begins and read oldest first (returns the number of records
 * copied, at most `max_out`). With a device whose setup stops after pairing the counters do not say at which frame
 * of SDP or AVDTP. */
void    btc_upper_trace_clear(btc_upper_t *u);
uint8_t btc_upper_trace_read(const btc_upper_t *u, btc_upper_rec_t *out, uint8_t max_out);

/* Begins outgoing SDP -> AVDTP -> AVRCP connection sequence once LMP + E0 encryption finish. */
void btc_upper_start_initiator(btc_upper_t *u);

/* Feeds a complete reassembled L2CAP PDU (`[len_lo, len_hi, cid_lo, cid_hi, payload...]`). */
void btc_upper_on_l2cap_pdu(btc_upper_t *u, const uint8_t *sdu, uint16_t sdu_len);

/* AVDTP stream control */
bool btc_upper_request_start(btc_upper_t *u);
bool btc_upper_request_suspend(btc_upper_t *u);
/* Local change: we want the stream to run, or it will once what is on its way has been answered. */
bool btc_upper_stream_wanted(const btc_upper_t *u);
bool btc_upper_can_send_media(const btc_upper_t *u);

/* Packs `num_frames` encoded SBC frames into an RTP + A2DP SBC Media L2CAP SDU and transmits it. False: the
 * packet did not go out (no room below, stream not open) and may be offered again; the sequence number and the
 * timestamp move on only with a packet that went out. */
bool btc_upper_send_media_packet(btc_upper_t *u, const uint8_t *sbc_frames, uint16_t sbc_bytes,
                                 uint8_t num_frames, uint16_t pcm_samples_per_frame);

/* The lowest and highest bitpool the stream may use under the configuration set with the peer. */
void btc_upper_bitpool_range(const btc_upper_t *u, uint8_t *min_bitpool, uint8_t *max_bitpool);

/* A media packet that was given up without being sent: its sequence number and its samples are counted, so that
 * the receiver sees one packet missing. */
void btc_upper_skip_media_packet(btc_upper_t *u, uint8_t num_frames, uint16_t pcm_samples_per_frame);

/* Sends AVRCP SetAbsoluteVolume (and/or CHANGED notification response) for volume 0..255. */
void btc_upper_set_volume(btc_upper_t *u, uint8_t vol_0_255);

/* True once the peer has accepted SetAbsoluteVolume on this connection: it sets the level itself and the samples
 * go out at full scale. False (no AVRCP, no answer yet, command rejected): the source has to scale them. */
bool btc_upper_peer_sets_volume(const btc_upper_t *u);

/* ==== Local change: the sink role and the rest of AVDTP and AVRCP ==== */

/* Settings, kept by btc_upper_reset. The role selects the local stream end point (SEID 1, SBC), the SDP records and
 * the AVRCP side; BTC_UPPER_SINK also turns delay reporting on. Call before the link comes up. */
void btc_upper_set_role(btc_upper_t *u, btc_upper_role_t role);
/* Sink: the largest bitpool offered, 53..250 (53 when out of range). */
void btc_upper_set_sink_bitpool_max(btc_upper_t *u, uint8_t max_bitpool);
/* Sink: offer SCMS-T content protection, and take it when a source offers it. */
void btc_upper_set_scms_t(btc_upper_t *u, bool on);
/* Source: ask a sink that offers it for delay reports (GET_ALL_CAPABILITIES, delay reporting in the configuration).
 * Sink: offer delay reporting. */
void btc_upper_set_delay_reporting(btc_upper_t *u, bool on);

/* The local stream end point and its configuration (false while it has none). */
btc_sep_state_t btc_upper_sep_state(const btc_upper_t *u);
bool            btc_upper_stream_config(const btc_upper_t *u, btc_stream_cfg_t *out);
/* Source: the sink's last delay report in 1/10 ms, 0 before one. */
uint16_t        btc_upper_peer_delay(const btc_upper_t *u);

/* AVDTP commands of either role; each answer comes through ops.on_avdtp_result. False: the state does not allow the
 * command (or the signalling channel is not open). One command is answered at a time, the others wait in turn. */
bool btc_upper_setup_stream(btc_upper_t *u);   /* DISCOVER and the rest up to the open media channel, as at connect */
bool btc_upper_request_close(btc_upper_t *u);
bool btc_upper_request_abort(btc_upper_t *u);  /* goes out at once, ahead of any waiting command */
bool btc_upper_request_reconfigure(btc_upper_t *u, const uint8_t codec_ie[4]); /* while open, not started */
bool btc_upper_request_get_configuration(btc_upper_t *u);
bool btc_upper_request_security_control(btc_upper_t *u, const uint8_t *data, uint8_t len);
/* Sink: report the delay (1/10 ms). It is also reported, with the last value, as soon as the stream is configured. */
bool btc_upper_send_delay_report(btc_upper_t *u, uint16_t delay_100us);

#if SOFTBR_WITH_AAC
/* ---- AAC pass-through (btc_aac.h), source only ----
 * Sets the stream up for `codec`: BTC_CODEC_AAC (AAC-LC at `sample_rate` and `channels`, `peak_bitrate` bit/s or 0) or
 * BTC_CODEC_SBC. The first request for AAC on a link asks the sink's end points for their codecs. A running stream is
 * suspended, closed and configured anew on the sink's end point for the codec, with a new media channel; one that has
 * the configuration already stays. BTC_SWITCH_PENDING when ops.on_codec_switch tells the end, else the result at once
 * (BTC_SWITCH_FAILED: no open stream, or a change under way). A sink that refuses AAC gets SBC back
 * (BTC_SWITCH_REFUSED); after a failure that left no stream one is set up as at the connection. The stream does not
 * start by itself. */
uint8_t btc_upper_request_codec(btc_upper_t *u, uint8_t codec, uint32_t sample_rate, uint8_t channels,
                                uint32_t peak_bitrate);
/* The sink's AAC capabilities: false when no end point with AAC was found, or not every one asked yet (`asked`). */
bool btc_upper_aac_caps(const btc_upper_t *u, uint8_t caps[BTC_AAC_IE_LEN], bool *asked);
/* A media packet built whole (RTP header and payload: btc_aac_tx_queue). False as with btc_upper_send_media_packet. */
bool btc_upper_send_rtp(btc_upper_t *u, const uint8_t *pkt, uint16_t len);
#endif

/* AVRCP controller (btc_avrcp.cpp): a key pressed and released, or FAST_FORWARD and REWIND held until the same key
 * with BTC_MEDIA_CMD_RELEASED; and the title and the rest of the playing track (BTC_AVRCP_EVT_ATTRIBUTE), its length
 * and position. The sink also asks for the track by itself whenever it changes. False: no AVRCP channel. */
bool btc_upper_avrcp_key(btc_upper_t *u, bt_classic_media_cmd_t key);
bool btc_upper_avrcp_get_track(btc_upper_t *u);
/* Sink: asks the player for a mode (1 equalizer, 2 repeat, 3 shuffle, 4 scan); BTC_AVRCP_EVT_MODE when it has changed.
 * Our battery (0..BTC_BATTERY_MAX) for the source, also told on each new link. */
bool btc_upper_avrcp_set_mode(btc_upper_t *u, uint8_t mode, uint8_t value);
bool btc_upper_avrcp_battery(btc_upper_t *u, uint8_t level);
/* Source: what player_take gives has changed; a controller that wants to know is told at once, else within 0.5 s. */
void btc_upper_player_changed(btc_upper_t *u);

#if SOFTBR_WITH_BROWSING
/* Sink: a request to the source's player (btc_browse.h); the answer comes through ops.on_browse, possibly at once.
 * False: another one is under way, or it makes no sense. */
bool btc_upper_browse(btc_upper_t *u, const btc_browse_request_t *r);
#endif

/* ==== Local change: voice (HFP and HSP over RFCOMM) ==== */

/* Serve these SDP records (BTC_VOICE_REC_*) and take RFCOMM channels; 0: none. only: and nothing else, the A2DP
 * records are not served, AVDTP and AVCTP refused. Kept by btc_upper_reset; before the link comes up. */
void btc_upper_set_voice(btc_upper_t *u, uint16_t records, bool only);
/* Asks the peer's SDP server for the records with this UUID (attributes 0x0001, 0x0004, 0x0009, 0x0311); the
 * answer comes through ops.on_sdp_result. False: a question is under way. */
bool btc_upper_sdp_query(btc_upper_t *u, uint16_t uuid);
/* The RFCOMM channel: open it (ops.on_rfcomm_chan when it is), send a frame on it, close it. */
bool btc_upper_rfcomm_open(btc_upper_t *u);
bool btc_upper_rfcomm_send(btc_upper_t *u, const uint8_t *p, uint16_t len);
void btc_upper_rfcomm_close(btc_upper_t *u);
/* Local change, voice2: an L2CAP Echo Request with len bytes (at most 120), a test load for the ACL next to voice;
 * the answers are counted in echo_rx and echo_rx_bytes. */
bool btc_upper_echo(btc_upper_t *u, uint8_t len);

#ifdef __cplusplus
}
#endif
