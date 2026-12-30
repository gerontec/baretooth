/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Bluetooth Classic L2CAP + SDP + AVDTP 1.3 Source + AVRCP 1.5 Engine.
 * Local change: and the A2DP sink role (see btc_l2cap_avdtp.h and UPSTREAM.txt).
 */
#include "btc_l2cap_avdtp.h"

#include <stddef.h>
#include <string.h>

#include "btc_avrcp.h" /* Local change: AVRCP of a sink */
#include "softbr_features.h"

namespace {

/* L2CAP Signaling CID & Command Codes */
enum {
    L2CAP_CID_SIGNALING = 0x0001u,

    L2CAP_CMD_REJECT       = 0x01u,
    L2CAP_CONN_REQ         = 0x02u,
    L2CAP_CONN_RSP         = 0x03u,
    L2CAP_CONF_REQ         = 0x04u,
    L2CAP_CONF_RSP         = 0x05u,
    L2CAP_DISCONN_REQ      = 0x06u,
    L2CAP_DISCONN_RSP      = 0x07u,
    L2CAP_ECHO_REQ         = 0x08u,
    L2CAP_ECHO_RSP         = 0x09u,
    L2CAP_INFO_REQ         = 0x0Au,
    L2CAP_INFO_RSP         = 0x0Bu,
};

/* Result of an L2CAP connection response: "Connection refused - no resources available" (Core Spec Vol 3 Part A
 * 4.3). */
enum {
    L2CAP_CONN_NO_RESOURCES = 0x0004u,
};

/* SDP PDU IDs */
enum {
    SDP_ERROR_RSP                      = 0x01u,
    SDP_SERVICE_SEARCH_REQ             = 0x02u,
    SDP_SERVICE_SEARCH_RSP             = 0x03u,
    SDP_SERVICE_ATTR_REQ               = 0x04u,
    SDP_SERVICE_ATTR_RSP               = 0x05u,
    SDP_SERVICE_SEARCH_ATTR_REQ        = 0x06u,
    SDP_SERVICE_SEARCH_ATTR_RSP        = 0x07u,
};

/* SDP error codes (Core Spec Vol 3 Part B, SDP_ErrorResponse) */
enum {
    SDP_ERR_INVALID_HANDLE       = 0x0002u,
    SDP_ERR_INVALID_SYNTAX       = 0x0003u,
    SDP_ERR_INVALID_CONTINUATION = 0x0005u,
};

/* AVDTP Signal IDs & Message Types */
enum {
    AVDTP_MSG_COMMAND        = 0x00u,
    AVDTP_MSG_GENERAL_REJECT = 0x01u,
    AVDTP_MSG_RESPONSE_ACCEPT = 0x02u,
    AVDTP_MSG_RESPONSE_REJECT = 0x03u,

    AVDTP_DISCOVER             = 0x01u,
    AVDTP_GET_CAPABILITIES     = 0x02u,
    AVDTP_SET_CONFIGURATION    = 0x03u,
    AVDTP_GET_CONFIGURATION    = 0x04u,
    AVDTP_RECONFIGURE          = 0x05u,
    AVDTP_OPEN                 = 0x06u,
    AVDTP_START                = 0x07u,
    AVDTP_CLOSE                = 0x08u,
    AVDTP_SUSPEND              = 0x09u,
    AVDTP_ABORT                = 0x0Au,
    AVDTP_SECURITY_CONTROL     = 0x0Bu, /* Local change */
    AVDTP_GET_ALL_CAPABILITIES = 0x0Cu,
    AVDTP_DELAYREPORT          = 0x0Du,

    AVDTP_CAT_MEDIA_TRANSPORT  = 0x01u,
    AVDTP_CAT_CONTENT_PROTECTION = 0x04u, /* Local change */
    AVDTP_CAT_MEDIA_CODEC      = 0x07u,
    AVDTP_CAT_DELAY_REPORTING  = 0x08u,

    AVDTP_LOCAL_SRC_SEID       = 0x01u,
    AVDTP_LOCAL_SEID           = 0x01u, /* Local change: the one stream end point, a source or a sink */
    AVDTP_LOCAL_AAC_SEID       = 0x02u, /* Local change: a source's stream while it is AAC (btc_aac.h) */
    AVDTP_MSG_MAX              = 62u,   /* Local change: the parameters of the longest message we build */
};

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void wr_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint8_t next_sig_ident(btc_upper_t *u)
{
    u->next_sig_id++;
    if (u->next_sig_id == 0u) {
        u->next_sig_id = 1u;
    }
    return u->next_sig_id;
}

/* Local change: what a role or feature that is not built in (softbr_features.h) always is, so that its side of every
 * branch, its SDP records and btc_avrcp.cpp stay out of the image. */
#define SELF_INLINE static inline __attribute__((always_inline))
SELF_INLINE bool local_is_sink(const btc_upper_t *u)
{
    return SOFTBR_WITH_SINK != 0 && (SOFTBR_WITH_SOURCE == 0 || u->role == BTC_UPPER_SINK);
}
constexpr bool kA2dp  = SOFTBR_WITH_SOURCE != 0 || SOFTBR_WITH_SINK != 0; /* else voice only: no AVDTP */
constexpr bool kAvrcp = SOFTBR_WITH_AVRCP != 0 && kA2dp;
SELF_INLINE uint16_t voice_recs(const btc_upper_t *u) { return SOFTBR_WITH_VOICE != 0 ? u->voice_recs : (uint16_t)0u; }
/* Calls and no music: no A2DP records, no AVDTP and AVCTP channels */
SELF_INLINE bool voice_only(const btc_upper_t *u) { return SOFTBR_WITH_VOICE != 0 && (!kA2dp || u->voice_only); }
/* The service the voice client asks for; 0: none, or no voice */
SELF_INLINE uint16_t voice_asks(const btc_upper_t *u) { return SOFTBR_WITH_VOICE != 0 ? u->sdp_uuid : (uint16_t)0u; }
#if SOFTBR_WITH_BROWSING
/* A controller may browse here, or we may browse */
static bool browses(const btc_upper_t *u)
{
    return !voice_only(u) && (local_is_sink(u) ? u->ops.on_browse != nullptr : btc_browse_served(u));
}
#endif
#if SOFTBR_WITH_COVER_ART
/* A controller may ask for the picture of the track here, or we may */
static bool covers(const btc_upper_t *u)
{
    return !voice_only(u) && (local_is_sink(u) ? u->ops.on_cover != nullptr : u->ops.cover != nullptr);
}
#endif

static void trace_put(btc_upper_t *u, uint8_t dir, uint16_t cid, uint16_t len, const uint8_t *payload, uint16_t have)
{
#if SOFTBR_WITH_DIAG
    btc_upper_rec_t *r = &u->trace[u->trace_n % BTC_UPPER_TRACE];
    memset(r, 0, sizeof(*r));
    r->dir  = dir;
    r->tick = u->trace_tick;
    r->cid  = cid;
    r->len  = len;
    if (have > 0u && payload != nullptr) {
        memcpy(r->d, payload, have < sizeof(r->d) ? have : sizeof(r->d));
    }
    if (u->trace_n < 0xFFFFu - BTC_UPPER_TRACE) {
        u->trace_n++;
    } else {
        u->trace_n = (uint16_t)(u->trace_n - BTC_UPPER_TRACE + 1u); /* same ring position, no wrap of the count */
    }
#else
    (void)u; (void)dir; (void)cid; (void)len; (void)payload; (void)have;
#endif
}

/* Media packets go out through this one, past the trace: fifty a second would leave nothing else in it. */
static bool send_l2cap_untraced(btc_upper_t *u, uint16_t remote_cid, const uint8_t *payload, uint16_t plen)
{
    if (!u->ops.send_l2cap_pdu || (uint32_t)plen + 4u > 672u) {
        return false;
    }
    uint8_t sdu[672];
    wr_le16(&sdu[0], plen);
    wr_le16(&sdu[2], remote_cid);
    if (plen > 0u && payload != nullptr) {
        memcpy(&sdu[4], payload, plen);
    }
    return u->ops.send_l2cap_pdu(u->ops.ctx, sdu, (uint16_t)(4u + plen));
}

static bool send_l2cap_frame(btc_upper_t *u, uint16_t remote_cid, const uint8_t *payload, uint16_t plen)
{
    trace_put(u, 0u, remote_cid, plen, payload, plen);
    return send_l2cap_untraced(u, remote_cid, payload, plen);
}

static void send_l2cap_sig(btc_upper_t *u, uint8_t code, uint8_t ident, const uint8_t *data, uint16_t dlen)
{
    uint8_t buf[128];
    if (4u + dlen > sizeof(buf)) {
        return;
    }
    buf[0] = code;
    buf[1] = ident;
    wr_le16(&buf[2], dlen);
    if (dlen > 0u && data != nullptr) {
        memcpy(&buf[4], data, dlen);
    }
    send_l2cap_frame(u, L2CAP_CID_SIGNALING, buf, (uint16_t)(4u + dlen));
}

static btc_l2cap_chan_t *find_chan_by_local_cid(btc_upper_t *u, uint16_t lcid)
{
    for (size_t i = 0; i < BTC_L2CAP_MAX_CHANS; i++) {
        if (u->chans[i].state != BTC_CHAN_CLOSED && u->chans[i].local_cid == lcid) {
            return &u->chans[i];
        }
    }
    return nullptr;
}

static btc_l2cap_chan_t *find_chan_by_role(btc_upper_t *u, btc_chan_role_t role)
{
    for (size_t i = 0; i < BTC_L2CAP_MAX_CHANS; i++) {
        if (u->chans[i].state != BTC_CHAN_CLOSED && u->chans[i].role == role) {
            return &u->chans[i];
        }
    }
    return nullptr;
}

static const btc_l2cap_chan_t *find_chan_by_role_const(const btc_upper_t *u, btc_chan_role_t role)
{
    for (size_t i = 0; i < BTC_L2CAP_MAX_CHANS; i++) {
        if (u->chans[i].state != BTC_CHAN_CLOSED && u->chans[i].role == role) {
            return &u->chans[i];
        }
    }
    return nullptr;
}

static btc_l2cap_chan_t *alloc_chan(btc_upper_t *u, uint16_t psm, btc_chan_role_t role)
{
    for (size_t i = 0; i < BTC_L2CAP_MAX_CHANS; i++) {
        if (u->chans[i].state == BTC_CHAN_CLOSED) {
            btc_l2cap_chan_t *c = &u->chans[i];
            memset(c, 0, sizeof(*c));
            c->psm        = psm;
            c->role       = role;
            c->local_cid  = (uint16_t)(0x0040u + i);
            c->remote_mtu = 672u;
            return c;
        }
    }
    return nullptr;
}

#if SOFTBR_WITH_ERTM
/* Local change: what is agreed on for a channel in enhanced retransmission mode; nullptr: it is in basic mode. */
static btc_ertm_neg_t *ertm_neg(btc_upper_t *u, const btc_l2cap_chan_t *c)
{
#if SOFTBR_WITH_BROWSING
    if (c->role == BTC_CHAN_ROLE_BROWSE) {
        return &u->br.n;
    }
#endif
#if SOFTBR_WITH_COVER_ART
    if (c->role == BTC_CHAN_ROLE_COVER) {
        return &u->cv.n;
    }
#endif
    return nullptr;
}

/* Local change: L2CAP's retransmission and flow control option for enhanced retransmission mode: in a request what this
 * side takes, in a response the timers of the other one's frames, which a request leaves at 0. */
#define RFC_LEN 11u
static void put_rfc(uint8_t *o, uint8_t window, uint8_t tries, bool timers, uint16_t mps)
{
    o[0] = 0x04u;
    o[1] = 0x09u;
    o[2] = 0x03u;
    o[3] = window;
    o[4] = tries;
    wr_le16(&o[5], timers ? BTC_ERTM_RETRANSMISSION_MS : 0u);
    wr_le16(&o[7], timers ? BTC_ERTM_MONITOR_MS : 0u);
    wr_le16(&o[9], mps);
}
#endif

static void send_chan_config_req(btc_upper_t *u, btc_l2cap_chan_t *c)
{
    if (c->local_cfg_sent) {
        return;
    }
    c->local_cfg_sent = true;
#if SOFTBR_WITH_ERTM
    if (const btc_ertm_neg_t *b = ertm_neg(u, c)) {
        uint8_t r[8u + RFC_LEN];
        wr_le16(&r[0], c->remote_cid);
        wr_le16(&r[2], 0x0000u);
        const bool less = b->our_mps != 0u;
        r[4] = 0x01u;
        r[5] = 0x02u;
        wr_le16(&r[6], less ? b->our_mtu : BTC_ERTM_SDU);
        put_rfc(&r[8], less ? b->our_window : BTC_ERTM_WINDOW, BTC_ERTM_TRIES, false, less ? b->our_mps : BTC_ERTM_MPS);
        send_l2cap_sig(u, L2CAP_CONF_REQ, next_sig_ident(u), r, sizeof(r));
        return;
    }
#endif
    uint8_t req[8];
    wr_le16(&req[0], c->remote_cid);
    wr_le16(&req[2], 0x0000u); /* flags = 0 */
    req[4] = 0x01u;            /* Option: MTU */
    req[5] = 0x02u;            /* Length: 2 */
    wr_le16(&req[6], BTC_L2CAP_LOCAL_MTU);
    send_l2cap_sig(u, L2CAP_CONF_REQ, next_sig_ident(u), req, sizeof(req));
}

/* Local change: see ops.link_encrypted */
static bool psm_allowed(const btc_upper_t *u, uint16_t psm)
{
    return psm == BTC_L2CAP_PSM_SDP || !u->ops.link_encrypted || u->ops.link_encrypted(u->ops.ctx);
}

static btc_l2cap_chan_t *open_outgoing_chan(btc_upper_t *u, uint16_t psm, btc_chan_role_t role)
{
    /* Local change: with SOFTBR_WITH_PEER_ENCRYPTION the request for a channel goes out in clear, as it is what makes the
     * peer ask for encryption. What the channel carries still waits for it (psm_allowed). */
    if ((!SOFTBR_WITH_PEER_ENCRYPTION && !psm_allowed(u, psm)) || (!kAvrcp && psm == BTC_L2CAP_PSM_AVCTP) || (!kA2dp && psm == BTC_L2CAP_PSM_AVDTP)) {
        return nullptr;
    }
    btc_l2cap_chan_t *existing = find_chan_by_role(u, role);
    if (existing) {
        return existing;
    }
    btc_l2cap_chan_t *c = alloc_chan(u, psm, role);
    if (!c) {
        return nullptr;
    }
    c->state    = BTC_CHAN_WAIT_CONN_RSP;
    c->outgoing = true; /* Local change */
    uint8_t req[4];
    wr_le16(&req[0], psm);
    wr_le16(&req[2], c->local_cid);
    send_l2cap_sig(u, L2CAP_CONN_REQ, next_sig_ident(u), req, sizeof(req));
    return c;
}

static void close_chan(btc_upper_t *u, btc_l2cap_chan_t *c)
{
    if (!c || c->state == BTC_CHAN_CLOSED) {
        return;
    }
    const bool asked = c->state == BTC_CHAN_WAIT_CONN_RSP;
    uint8_t req[4];
    wr_le16(&req[0], c->remote_cid);
    wr_le16(&req[2], c->local_cid);
    c->state = BTC_CHAN_WAIT_DISCONN_RSP;
    if (asked) {
        return; /* Local change: the peer's end has no number yet: L2CAP_CONN_RSP brings it, or its refusal */
    }
    send_l2cap_sig(u, L2CAP_DISCONN_REQ, next_sig_ident(u), req, sizeof(req));
}

/* Forward declarations */
#if SOFTBR_WITH_ERTM
/* A channel in enhanced retransmission mode, or the question before it, is given up; nullptr: there is none. */
static void ertm_end(btc_upper_t *u, btc_l2cap_chan_t *c)
{
    if (!c || c->state == BTC_CHAN_WAIT_DISCONN_RSP) {
        return;
    }
    const btc_chan_role_t role = c->role;
    if (c->state == BTC_CHAN_WAIT_CONN_RSP) {
        c->state = BTC_CHAN_CLOSED; /* the peer may never answer; the next request must not wait for it */
    } else {
        close_chan(u, c);
    }
#if SOFTBR_WITH_BROWSING
    if (role == BTC_CHAN_ROLE_BROWSE) {
        btc_browse_closed(u);
    }
#endif
#if SOFTBR_WITH_COVER_ART
    if (role != BTC_CHAN_ROLE_BROWSE) {
        btc_cover_closed(u);
    }
#endif
    (void)role;
}

/* The peer changed how much it takes on a channel that is open. */
static void ertm_mtu(btc_upper_t *u, const btc_l2cap_chan_t *c)
{
#if SOFTBR_WITH_BROWSING
    if (c->role == BTC_CHAN_ROLE_BROWSE) {
        u->br.mtu = c->remote_mtu;
    }
#endif
#if SOFTBR_WITH_COVER_ART
    if (c->role == BTC_CHAN_ROLE_COVER) {
        u->cv.mtu = c->remote_mtu;
    }
#endif
}
#endif

static void on_channel_opened(btc_upper_t *u, btc_l2cap_chan_t *c);
static void on_channel_closed(btc_upper_t *u, btc_chan_role_t old_role);
static void handle_sdp_pdu(btc_upper_t *u, btc_l2cap_chan_t *c, const uint8_t *p, uint16_t len);
static void handle_avdtp_sig_pdu(btc_upper_t *u, btc_l2cap_chan_t *c, const uint8_t *p, uint16_t len);
static void sdp_voice_query(btc_upper_t *u, const btc_l2cap_chan_t *c, const uint8_t *state, uint8_t state_len);
static void sdp_voice_result(btc_upper_t *u, bool ok);
#if SOFTBR_WITH_COVER_ART
static void sdp_cover_query(btc_upper_t *u, const btc_l2cap_chan_t *c, const uint8_t *state, uint8_t state_len);
static void sdp_cover_answer(btc_upper_t *u, btc_l2cap_chan_t *c, const uint8_t *p, uint16_t len);
#endif

/* Local change: AAC pass-through, a change of codec under way (defined after the acceptor's code). */
#if SOFTBR_WITH_AAC
static void sw_on_idle(btc_upper_t *u);
static void sw_on_suspended(btc_upper_t *u);
static void sw_on_media_open(btc_upper_t *u);
static bool sw_mtu_too_short(btc_upper_t *u, uint16_t media_mtu);
static void sw_on_peer_config(btc_upper_t *u);
static bool sw_accepted(btc_upper_t *u, uint8_t sig, const uint8_t *body, uint16_t blen);
static bool sw_rejected(btc_upper_t *u, uint8_t sig, uint8_t err);
static void sw_on_tick(btc_upper_t *u);
static void sw_note_caps(btc_upper_t *u, uint8_t idx, const uint8_t *caps, uint16_t n);
#else
static inline void sw_on_idle(btc_upper_t *) {}
static inline void sw_on_suspended(btc_upper_t *) {}
static inline void sw_on_media_open(btc_upper_t *) {}
static inline bool sw_mtu_too_short(btc_upper_t *, uint16_t) { return false; }
static inline void sw_on_peer_config(btc_upper_t *) {}
static inline bool sw_accepted(btc_upper_t *, uint8_t, const uint8_t *, uint16_t) { return false; }
static inline bool sw_rejected(btc_upper_t *, uint8_t, uint8_t) { return false; }
static inline void sw_on_tick(btc_upper_t *) {}
static inline void sw_note_caps(btc_upper_t *, uint8_t, const uint8_t *, uint16_t) {}
#endif

/* Local change: the stream is AAC. */
static inline __attribute__((always_inline)) bool stream_is_aac(const btc_upper_t *u)
{
#if SOFTBR_WITH_AAC
    return u->cfg.codec == BTC_CODEC_AAC;
#else
    (void)u;
    return false;
#endif
}

static void check_chan_open_transition(btc_upper_t *u, btc_l2cap_chan_t *c)
{
    if (c->state == BTC_CHAN_CONFIG && c->local_cfg_acked && c->remote_cfg_rcvd) {
        c->state = BTC_CHAN_OPEN;
        on_channel_opened(u, c);
    }
}

/* ==== AVDTP Signaling Helpers ==== */

/* Local change: the signalling channel, when it is open. */
static btc_l2cap_chan_t *avdtp_sig_chan(btc_upper_t *u)
{
    btc_l2cap_chan_t *c = find_chan_by_role(u, BTC_CHAN_ROLE_AVDTP_SIG);
    return (c && c->state == BTC_CHAN_OPEN) ? c : nullptr;
}

/* Local change: a channel of the role that is open (there may be a second one, being closed). */
static btc_l2cap_chan_t *find_open_chan(btc_upper_t *u, btc_chan_role_t role)
{
    for (size_t i = 0; i < BTC_L2CAP_MAX_CHANS; i++) {
        if (u->chans[i].state == BTC_CHAN_OPEN && u->chans[i].role == role) {
            return &u->chans[i];
        }
    }
    return nullptr;
}

/* Local change: one signalling message, in fragments when it is longer than the peer's MTU for the channel: a start
 * packet with the number of packets and the signal, then continue packets and an end packet. */
static void send_avdtp_msg(btc_upper_t *u, const btc_l2cap_chan_t *c, uint8_t label, uint8_t msg_type, uint8_t sig_id,
                           const uint8_t *params, uint16_t plen)
{
    uint8_t buf[3u + AVDTP_MSG_MAX];
    const uint8_t hdr = (uint8_t)(((label & 0x0Fu) << 4) | (msg_type & 0x03u));
    if (plen > AVDTP_MSG_MAX || c->remote_mtu < 4u) {
        return;
    }
    if (2u + plen <= c->remote_mtu) {
        buf[0] = hdr;
        buf[1] = (uint8_t)(sig_id & 0x3Fu);
        if (plen > 0u && params != nullptr) {
            memcpy(&buf[2], params, plen);
        }
        send_l2cap_frame(u, c->remote_cid, buf, (uint16_t)(2u + plen));
        return;
    }
    const uint16_t first = (uint16_t)(c->remote_mtu - 3u);
    const uint16_t each  = (uint16_t)(c->remote_mtu - 1u);
    buf[0] = (uint8_t)(hdr | 0x04u);
    buf[1] = (uint8_t)(1u + (plen - first + each - 1u) / each);
    buf[2] = (uint8_t)(sig_id & 0x3Fu);
    memcpy(&buf[3], params, first);
    send_l2cap_frame(u, c->remote_cid, buf, (uint16_t)(3u + first));
    for (uint16_t at = first; at < plen;) {
        const uint16_t n = (uint16_t)((plen - at) < each ? (plen - at) : each);
        buf[0] = (uint8_t)(hdr | ((at + n == plen) ? 0x0Cu : 0x08u));
        memcpy(&buf[1], &params[at], n);
        send_l2cap_frame(u, c->remote_cid, buf, (uint16_t)(1u + n));
        at = (uint16_t)(at + n);
    }
}

/* Local change: a command goes out now and is the one waiting for its answer. */
static void avdtp_cmd_now(btc_upper_t *u, const btc_l2cap_chan_t *c, uint8_t sig_id, const uint8_t *params,
                          uint16_t plen)
{
    uint8_t label = (uint8_t)(u->avdtp_tx_label & 0x0Fu);
    u->avdtp_tx_label = (uint8_t)((u->avdtp_tx_label + 1u) & 0x0Fu);
    u->cmd_sig   = sig_id;
    u->cmd_ticks = BTC_AVDTP_RSP_TICKS;
    send_avdtp_msg(u, c, label, AVDTP_MSG_COMMAND, sig_id, params, plen);
}

/* Local change: one command waits for its answer at a time; the next ones wait in turn (a SET_CONFIGURATION, too long
 * for the queue, only ever goes out right after an answer). */
static void send_avdtp_cmd(btc_upper_t *u, uint8_t sig_id, const uint8_t *params, uint16_t plen)
{
    const btc_l2cap_chan_t *c = avdtp_sig_chan(u);
    if (!c) {
        return;
    }
    const bool allowed = psm_allowed(u, c->psm);
    const bool queue   = u->cmd_n < BTC_AVDTP_CMD_QUEUE && plen <= BTC_AVDTP_CMD_PARAMS;
    /* After an answer the ones that waited go first (avdtp_cmd_next). */
    if (u->cmd_sig == 0u && !u->cmd_held && allowed && (u->cmd_n == 0u || !queue)) {
        avdtp_cmd_now(u, c, sig_id, params, plen);
    } else if (queue) {
        u->cmd_held = u->cmd_held || !allowed;
        btc_avdtp_cmd_t *q = &u->cmd_q[u->cmd_n++];
        q->sig = sig_id;
        q->len = (uint8_t)plen;
        if (plen > 0u && params != nullptr) {
            memcpy(q->p, params, plen);
        }
    }
}

#if SOFTBR_WITH_AAC
/* Whether a command waits for its answer or for its turn. */
static bool avdtp_cmd_waits(const btc_upper_t *u, uint8_t sig_id)
{
    bool waits = u->cmd_sig == sig_id;
    for (uint8_t i = 0u; i < u->cmd_n; i++) {
        waits = waits || u->cmd_q[i].sig == sig_id;
    }
    return waits;
}
#endif

/* Local change: whether the stream runs once everything that waits has been answered: our last START or SUSPEND counts,
 * then the state it is in. */
static bool stream_will_run(const btc_upper_t *u)
{
    for (uint8_t i = u->cmd_n; i != 0u; i--) {
        const uint8_t sig = u->cmd_q[i - 1u].sig;
        if (sig == AVDTP_START || sig == AVDTP_SUSPEND) {
            return sig == AVDTP_START;
        }
    }
    return u->cmd_sig == AVDTP_START || (u->avdtp_streaming && u->cmd_sig != AVDTP_SUSPEND);
}

/* Local change: a command that still waits for its turn is withdrawn (true); one on its way is not. */
static bool avdtp_cmd_withdraw(btc_upper_t *u, uint8_t sig_id)
{
    for (uint8_t i = 0u; i < u->cmd_n; i++) {
        if (u->cmd_q[i].sig == sig_id) {
            u->cmd_n--;
            u->cmd_held = u->cmd_held && u->cmd_n != 0u;
            memmove(&u->cmd_q[i], &u->cmd_q[i + 1u], (size_t)(u->cmd_n - i) * sizeof(u->cmd_q[0]));
            return true;
        }
    }
    return false;
}

/* Local change: the waiting command was answered (or its time ran out): the next one goes out. With encryption off
 * they wait for it (btc_upper_on_tick). */
static void avdtp_cmd_next(btc_upper_t *u)
{
    if (u->cmd_sig != 0u || u->cmd_n == 0u) {
        return;
    }
    const btc_l2cap_chan_t *c = avdtp_sig_chan(u);
    if (!c) {
        u->cmd_n    = 0u;
        u->cmd_held = false;
        return;
    }
    if (!psm_allowed(u, c->psm)) {
        return;
    }
    const btc_avdtp_cmd_t q = u->cmd_q[0];
    u->cmd_n--;
    u->cmd_held = u->cmd_held && u->cmd_n != 0u;
    memmove(&u->cmd_q[0], &u->cmd_q[1], (size_t)u->cmd_n * sizeof(u->cmd_q[0]));
    avdtp_cmd_now(u, c, q.sig, q.p, q.len);
}

static void send_avdtp_rsp(btc_upper_t *u, btc_l2cap_chan_t *c, uint8_t rx_label,
                           uint8_t msg_type, uint8_t sig_id, const uint8_t *params, uint16_t plen)
{
    send_avdtp_msg(u, c, rx_label, msg_type, sig_id, params, plen); /* Local change: through send_avdtp_msg */
}

/* Local change: the answer to a command of ours, for the layer above. */
static void avdtp_result(btc_upper_t *u, uint8_t sig_id, uint8_t err)
{
    if (u->ops.on_avdtp_result) {
        u->ops.on_avdtp_result(u->ops.ctx, sig_id, err);
    }
}

/* Local change: the state of the local stream end point, and upstream's three flags that follow it. */
static void set_sep_state(btc_upper_t *u, btc_sep_state_t st)
{
    u->sep_state        = (uint8_t)st;
    u->avdtp_configured = st != BTC_SEP_IDLE;
    u->avdtp_opened     = st == BTC_SEP_OPEN || st == BTC_SEP_STREAMING;
    u->avdtp_streaming  = st == BTC_SEP_STREAMING;
}

static void sep_to_idle(btc_upper_t *u)
{
    const bool had = u->sep_state != BTC_SEP_IDLE;
    set_sep_state(u, BTC_SEP_IDLE);
    memset(&u->cfg, 0, sizeof(u->cfg));
    if (had && u->ops.on_stream_config) {
        u->ops.on_stream_config(u->ops.ctx, nullptr);
    }
    sw_on_idle(u);
}

static void avdtp_probe_next_sep(btc_upper_t *u)
{
    if (u->sep_state != BTC_SEP_IDLE) {
        return; /* Local change: the peer configured our end point meanwhile */
    }
    if (u->sep_probe_idx >= u->sep_count) {
        avdtp_result(u, AVDTP_SET_CONFIGURATION, BTC_AVDTP_ERR_UNSUPPORTED_CONFIGURATION); /* Local change */
        return;
    }
    uint8_t seid = u->sep_list[u->sep_probe_idx];
    uint8_t p[1] = { (uint8_t)(seid << 2) };
    /* Local change: GET_ALL_CAPABILITIES shows delay reporting. A source asks so only when it wants delay reports;
     * upstream asked GET_CAPABILITIES. */
    const bool all = (local_is_sink(u) || u->delay_reporting) && !u->caps_basic;
    send_avdtp_cmd(u, all ? AVDTP_GET_ALL_CAPABILITIES : AVDTP_GET_CAPABILITIES, p, 1u);
}

/* Local change: DISCOVER and the rest of the setup, as the initiator. */
static void avdtp_begin_setup(btc_upper_t *u)
{
    u->acp_wait      = 0u;
    u->sep_count     = 0u;
    u->sep_probe_idx = 0u;
    send_avdtp_cmd(u, AVDTP_DISCOVER, nullptr, 0u);
}

/* Local change: the largest bitpool of a channel mode (A2DP Appendix B 12.5): 16 bits a subband, for each channel or for
 * both together. */
static uint8_t bitpool_limit(uint8_t mode_bit, uint8_t subbands)
{
    const unsigned most = ((mode_bit & 0x03u) != 0u ? 32u : 16u) * subbands;
    return (uint8_t)(most < 250u ? most : 250u);
}

static bool select_sbc_from_caps(btc_upper_t *u, const uint8_t *caps, uint16_t caps_len,
                                 uint8_t out_codec_ie[4], bool *out_has_delay)
{
    *out_has_delay = false;
    bool found_sbc = false;
    uint8_t sbc_ie[4] = {0};

    uint16_t pos = 0u;
    while (pos + 2u <= caps_len) {
        uint8_t cat  = caps[pos];
        uint8_t clen = caps[pos + 1u];
        if (pos + 2u + clen > caps_len) {
            break;
        }
        const uint8_t *body = &caps[pos + 2u];
        if (cat == AVDTP_CAT_DELAY_REPORTING) {
            *out_has_delay = true;
        } else if (cat == AVDTP_CAT_MEDIA_CODEC && clen >= 6u &&
                   (body[0] >> 4) == 0x00u /* Audio */ && body[1] == 0x00u /* SBC */) {
            memcpy(sbc_ie, &body[2], 4u);
            found_sbc = true;
        }
        pos = (uint16_t)(pos + 2u + clen);
    }

    if (!found_sbc) {
        return false;
    }

    /* Octet 0: [16k(7) | 32k(6) | 44.1k(5) | 48k(4) | Mono(3) | Dual(2) | Stereo(1) | JointStereo(0)] */
    uint8_t freq_mask = (uint8_t)(sbc_ie[0] & 0xF0u);
    uint8_t mode_mask = (uint8_t)(sbc_ie[0] & 0x0Fu);
    uint8_t sel_freq_bit = 0x20u;
    sbc_freq_t sel_freq  = SBC_FREQ_44100;

    if (SOFTBR_WITH_32K != 0 && u->prefer_32k && (freq_mask & 0x40u)) {
        sel_freq_bit = 0x40u; sel_freq = SBC_FREQ_32000;
    } else if (u->prefer_44k1 && (freq_mask & 0x20u)) {
        sel_freq_bit = 0x20u; sel_freq = SBC_FREQ_44100;
    } else if (freq_mask & 0x10u) {
        sel_freq_bit = 0x10u; sel_freq = SBC_FREQ_48000;
    } else if (freq_mask & 0x20u) {
        sel_freq_bit = 0x20u; sel_freq = SBC_FREQ_44100;
    } else if (freq_mask & 0x40u) {
        sel_freq_bit = 0x40u; sel_freq = SBC_FREQ_32000;
    } else if (freq_mask & 0x80u) {
        sel_freq_bit = 0x80u; sel_freq = SBC_FREQ_16000;
    } else {
        return false;
    }

    uint8_t sel_mode_bit = 0x01u;
    sbc_mode_t sel_mode  = SBC_MODE_JOINT_STEREO;
    if (mode_mask & 0x01u) {
        sel_mode_bit = 0x01u; sel_mode = SBC_MODE_JOINT_STEREO;
    } else if (mode_mask & 0x02u) {
        sel_mode_bit = 0x02u; sel_mode = SBC_MODE_STEREO;
    } else if (mode_mask & 0x04u) {
        sel_mode_bit = 0x04u; sel_mode = SBC_MODE_DUAL_CHANNEL;
    } else if (mode_mask & 0x08u) {
        sel_mode_bit = 0x08u; sel_mode = SBC_MODE_MONO;
    } else {
        return false;
    }

    /* Octet 1: [blk4(7) | blk8(6) | blk12(5) | blk16(4) | sb4(3) | sb8(2) | SNR(1) | Loudness(0)] */
    uint8_t blk_mask = (uint8_t)(sbc_ie[1] & 0xF0u);
    uint8_t sb_mask  = (uint8_t)(sbc_ie[1] & 0x0Cu);
    uint8_t al_mask  = (uint8_t)(sbc_ie[1] & 0x03u);

    if ((sb_mask & 0x04u) == 0u) {
        return false; /* 8 subbands is mandatory for A2DP Sink */
    }
    uint8_t sel_blk_bit = 0x10u;
    uint8_t sel_blocks  = 16u;
    if (blk_mask & 0x10u)      { sel_blk_bit = 0x10u; sel_blocks = 16u; }
    else if (blk_mask & 0x20u) { sel_blk_bit = 0x20u; sel_blocks = 12u; }
    else if (blk_mask & 0x40u) { sel_blk_bit = 0x40u; sel_blocks = 8u;  }
    else if (blk_mask & 0x80u) { sel_blk_bit = 0x80u; sel_blocks = 4u;  }
    else return false;

    uint8_t sel_al_bit   = (al_mask & 0x01u) ? 0x01u : 0x02u;
    sbc_alloc_t sel_alloc = (sel_al_bit == 0x01u) ? SBC_ALLOC_LOUDNESS : SBC_ALLOC_SNR;

    uint8_t min_bp = sbc_ie[2] < 2u ? 2u : sbc_ie[2];
    if (min_bp > bitpool_limit(sel_mode_bit, 8u)) {
        return false; /* local change: more than the channel mode has bits for */
    }
    uint8_t max_bp = sbc_ie[3] > 53u ? 53u : sbc_ie[3];
    if (max_bp < min_bp) {
        max_bp = min_bp;
    }
    uint8_t target_bp = u->preferred_bitpool;
    if (target_bp < min_bp) target_bp = min_bp;
    if (target_bp > max_bp) target_bp = max_bp;

    u->negotiated_sbc.freq     = sel_freq;
    u->negotiated_sbc.blocks   = sel_blocks;
    u->negotiated_sbc.mode     = sel_mode;
    u->negotiated_sbc.alloc    = sel_alloc;
    u->negotiated_sbc.subbands = 8u;
    u->negotiated_sbc.bitpool  = target_bp;
    u->negotiated_bitpool_min  = min_bp;
    u->negotiated_bitpool_max  = max_bp;

    /* The configuration names the range of bitpools the stream may use, not the one it starts with: the stream
     * raises its bitpool when the link has room (btc_rate.h), and every frame carries its own bitpool. */
    out_codec_ie[0] = (uint8_t)(sel_freq_bit | sel_mode_bit);
    out_codec_ie[1] = (uint8_t)(sel_blk_bit | 0x04u | sel_al_bit);
    out_codec_ie[2] = min_bp;
    out_codec_ie[3] = max_bp;
    return true;
}

static void on_channel_opened(btc_upper_t *u, btc_l2cap_chan_t *c)
{
    switch (c->role) {
    case BTC_CHAN_ROLE_SDP_CLIENT: {
        if (voice_asks(u) != 0u) {
            sdp_voice_query(u, c, nullptr, 0u); /* Local change: the voice client's question */
            break;
        }
        /* Send SDP_ServiceSearchAttributeRequest (0x06) for UUID16 AudioSink (0x110B), all attrs 0x0000..0xFFFF */
        u->sdp_tx_id = 0x0001u;
        static const uint8_t kSdpQueryAudioSink[] = {
            0x35, 0x03, 0x19, 0x11, 0x0B, /* ServiceSearchPattern:Seq(3B) { UUID16(0x110B) } */
            0x00, 0xFF,                   /* MaximumAttributeByteCount = 255 */
            0x35, 0x05, 0x0A, 0x00, 0x00, 0xFF, 0xFF, /* AttributeIDList: Seq(5B) { Range 0x0000..0xFFFF } */
            0x00                          /* ContinuationState = 0 */
        };
        uint8_t pdu[5 + sizeof(kSdpQueryAudioSink)];
        pdu[0] = SDP_SERVICE_SEARCH_ATTR_REQ;
        wr_be16(&pdu[1], u->sdp_tx_id);
        wr_be16(&pdu[3], (uint16_t)sizeof(kSdpQueryAudioSink));
        memcpy(&pdu[5], kSdpQueryAudioSink, sizeof(kSdpQueryAudioSink));
        if (local_is_sink(u)) {
            pdu[5 + 4] = 0x0Au; /* Local change: a sink looks for the AudioSource record */
        }
        send_l2cap_frame(u, c->remote_cid, pdu, sizeof(pdu));
        break;
    }

    case BTC_CHAN_ROLE_AVDTP_SIG: {
        if (!kA2dp) {
            break;
        }
        /* Ours or the one the peer opened after refusing ours: either way the refusal is over. */
        u->audio_refusal  = 0u;
        u->audio_retry_in = 0u;
        /* Local change: the side that set up the link sets up the stream (upstream's source always did); the other
         * waits for the peer to, a while. */
        if (u->initiator) {
            if (u->sep_state == BTC_SEP_IDLE) {
                avdtp_begin_setup(u);
            }
        } else {
            u->acp_wait = BTC_UPPER_ACP_WAIT_TICKS;
        }
        break;
    }

    case BTC_CHAN_ROLE_AVDTP_MEDIA: {
        if (!kA2dp) {
            break;
        }
        if (sw_mtu_too_short(u, c->remote_mtu)) {
            break; /* local change: back to SBC */
        }
        if (u->ops.on_avdtp_ready) {
            u->ops.on_avdtp_ready(u->ops.ctx, &u->negotiated_sbc, c->remote_mtu);
        }
        /* Open AVRCP (PSM 0x0017) in the background if speaker hasn't already opened it */
        if (!kAvrcp) {
            /* Local change: nothing to open */
        } else if (!u->initiator) {
            /* Local change: an acceptor leaves AVRCP to the peer, unless it does not open it in a while. */
            if (!find_chan_by_role(u, BTC_CHAN_ROLE_AVCTP)) {
                u->avrcp_wait = BTC_UPPER_ACP_WAIT_TICKS;
            }
        } else if (!u->avrcp_opened_once && !find_chan_by_role(u, BTC_CHAN_ROLE_AVCTP)) {
            u->avrcp_opened_once = true;
            open_outgoing_chan(u, BTC_L2CAP_PSM_AVCTP, BTC_CHAN_ROLE_AVCTP);
        }
        if (u->start_requested && !u->avdtp_streaming) {
            uint8_t p[1] = { (uint8_t)(u->chosen_acp_seid << 2) };
            send_avdtp_cmd(u, AVDTP_START, p, 1u);
        }
        sw_on_media_open(u);
        break;
    }

    case BTC_CHAN_ROLE_RFCOMM:
        /* Local change: voice */
        if (SOFTBR_WITH_VOICE != 0 && u->ops.on_rfcomm_chan) {
            u->ops.on_rfcomm_chan(u->ops.ctx, true, c->outgoing, c->remote_mtu);
        }
        break;

    case BTC_CHAN_ROLE_AVCTP: {
        if (!kAvrcp) {
            break;
        }
        if (u->ops.on_avrcp_state) {
            u->ops.on_avrcp_state(u->ops.ctx, true);
        }
        btc_avrcp_opened(u); /* Local change: the controller asks what the target notifies */
        break;
    }

#if SOFTBR_WITH_BROWSING
    case BTC_CHAN_ROLE_BROWSE:
        btc_browse_opened(u, c->local_cid, c->remote_cid, c->remote_mtu);
        break;
#endif
#if SOFTBR_WITH_COVER_ART
    case BTC_CHAN_ROLE_SDP_COVER:
        sdp_cover_query(u, c, nullptr, 0u);
        break;
    case BTC_CHAN_ROLE_COVER:
        btc_cover_opened(u, c->local_cid, c->remote_cid, c->remote_mtu);
        break;
#endif

    default:
        break;
    }
}

static void on_channel_closed(btc_upper_t *u, btc_chan_role_t old_role)
{
    if (SOFTBR_WITH_VOICE != 0 && old_role == BTC_CHAN_ROLE_SDP_CLIENT && u->sdp_voice) {
        /* Local change: the voice client's question; AVDTP does not begin after it */
        u->sdp_voice = false;
        if (voice_asks(u) != 0u) {
            sdp_voice_result(u, false);
        }
    } else if (SOFTBR_WITH_VOICE != 0 && old_role == BTC_CHAN_ROLE_RFCOMM) {
        /* Local change: voice. Reported when no RFCOMM channel is left (one that crossed ours may still be in its
         * configuration). */
        const btc_l2cap_chan_t *left = find_chan_by_role(u, BTC_CHAN_ROLE_RFCOMM);
        if (!left || left->state != BTC_CHAN_WAIT_CONN_RSP) {
            u->rfcomm_extra = false;
        }
        if (!left && u->ops.on_rfcomm_chan) {
            u->ops.on_rfcomm_chan(u->ops.ctx, false, false, 0u);
        }
    } else if (old_role == BTC_CHAN_ROLE_SDP_CLIENT) {
        u->sdp_done = true;
        if (!find_chan_by_role(u, BTC_CHAN_ROLE_AVDTP_SIG)) {
            open_outgoing_chan(u, BTC_L2CAP_PSM_AVDTP, BTC_CHAN_ROLE_AVDTP_SIG);
        }
    } else if (kA2dp && old_role == BTC_CHAN_ROLE_AVDTP_MEDIA) {
        if (u->sep_state == BTC_SEP_CLOSING || u->sep_state == BTC_SEP_ABORTING) {
            sep_to_idle(u); /* Local change: a closed or aborted stream ends with its media channel */
        } else if (u->avdtp_streaming) {
            set_sep_state(u, BTC_SEP_OPEN);
            if (u->ops.on_stream_state) {
                u->ops.on_stream_state(u->ops.ctx, false);
            }
        }
    } else if (kAvrcp && old_role == BTC_CHAN_ROLE_AVCTP) {
        /* Local change: not when the channel that went was the second of two that crossed. */
        if (!find_open_chan(u, BTC_CHAN_ROLE_AVCTP)) {
            u->avrcp_events = 0u;
            u->avrcp_regs   = 0u;
            u->ct_volume_set      = false;
            u->vol_notify_pending = false;
            btc_avrcp_closed(u);
            if (u->ops.on_avrcp_state) {
                u->ops.on_avrcp_state(u->ops.ctx, false);
            }
            /* these go with the control channel */
#if SOFTBR_WITH_BROWSING
            ertm_end(u, find_chan_by_role(u, BTC_CHAN_ROLE_BROWSE));
#endif
#if SOFTBR_WITH_COVER_ART
            btc_cover_stop(u);
            ertm_end(u, find_chan_by_role(u, BTC_CHAN_ROLE_SDP_COVER));
            ertm_end(u, find_chan_by_role(u, BTC_CHAN_ROLE_COVER));
#endif
        }
    }
#if SOFTBR_WITH_BROWSING
    /* Unless it is one that we closed, whose end a request for the next one waits for */
    if (old_role == BTC_CHAN_ROLE_BROWSE && (u->br.e.open || !u->br.unsent)) {
        btc_browse_closed(u);
    }
#endif
#if SOFTBR_WITH_COVER_ART
    if (old_role == BTC_CHAN_ROLE_COVER || old_role == BTC_CHAN_ROLE_SDP_COVER) {
        btc_cover_gone(u, old_role == BTC_CHAN_ROLE_COVER);
    }
#endif
}

#if SOFTBR_WITH_ERTM
/* What a peer answers that finds our configuration too much; true: asked for next. */
static bool ertm_less(btc_ertm_neg_t *b, const uint8_t *o, uint16_t n)
{
    uint8_t  win = BTC_ERTM_WINDOW;
    uint16_t mps = BTC_ERTM_MPS, mtu = BTC_ERTM_SDU;
    bool     any = false;
    for (uint16_t at = 0u; at + 2u <= n && at + 2u + o[at + 1u] <= n; at = (uint16_t)(at + 2u + o[at + 1u])) {
        const uint8_t *v = &o[at + 2u];
        if (o[at] == 0x01u && o[at + 1u] >= 2u) {
            mtu = rd_le16(v);
            any = true;
        } else if (o[at] == 0x04u) {
            if (o[at + 1u] < 9u || v[0] != 0x03u) {
                return false;
            }
            win = v[1];
            mps = rd_le16(&v[7]);
            any = true;
        }
    }
    if (!any || b->our_mps != 0u || win < 1u || win > BTC_ERTM_WINDOW || mps < BTC_ERTM_MPS_MIN || mps > BTC_ERTM_MPS ||
        mtu < 48u || mtu > BTC_ERTM_SDU) {
        return false;
    }
    b->our_window = win;
    b->our_mps    = mps;
    b->our_mtu    = mtu;
    return true;
}
#endif

/* ==== L2CAP Signaling Handler (`CID 0x0001`) ==== */
static void handle_l2cap_signaling(btc_upper_t *u, const uint8_t *p, uint16_t len)
{
    uint16_t pos = 0u;
    while (pos + 4u <= len) {
        uint8_t  code  = p[pos];
        uint8_t  ident = p[pos + 1u];
        uint16_t clen  = rd_le16(&p[pos + 2u]);
        if (pos + 4u + clen > len) {
            break;
        }
        const uint8_t *d = &p[pos + 4u];

        switch (code) {
        case L2CAP_CONN_REQ: {
            if (clen < 4u) break;
            uint16_t psm  = rd_le16(&d[0]);
            uint16_t scid = rd_le16(&d[2]);
            btc_chan_role_t role = BTC_CHAN_ROLE_NONE;
            bool busy = false; /* Local change: a PSM we serve, with no room for another channel: "no resources" */

            const bool blocked = !psm_allowed(u, psm); /* Local change */

            if (blocked) {
                role = BTC_CHAN_ROLE_NONE;
            } else if (psm == BTC_L2CAP_PSM_SDP) {
                role = BTC_CHAN_ROLE_SDP_SERVER;
            } else if (voice_recs(u) != 0u && psm == BTC_L2CAP_PSM_RFCOMM) {
                /* Local change, voice: one RFCOMM channel (a request that crosses ours is taken, ours closed when it
                 * connects) */
                const btc_l2cap_chan_t *ours = find_chan_by_role(u, BTC_CHAN_ROLE_RFCOMM);
                const bool ag_side = (voice_recs(u) & (BTC_VOICE_REC_HFP_AG | BTC_VOICE_REC_HSP_AG)) != 0u;
                if (!ours) {
                    role = BTC_CHAN_ROLE_RFCOMM;
                } else if (ours->state == BTC_CHAN_WAIT_CONN_RSP && ag_side) {
                    /* the two requests crossed: the hands-free side's channel is kept on both sides */
                    role            = BTC_CHAN_ROLE_RFCOMM;
                    u->rfcomm_extra = true;
                } else {
                    busy = true;
                }
            } else if (voice_only(u)) {
                role = BTC_CHAN_ROLE_NONE; /* Local change: no AVDTP or AVCTP */
            } else if (kAvrcp && psm == BTC_L2CAP_PSM_AVCTP) {
                /* Local change: one AVCTP channel. A request that crosses ours is taken, and ours closed as soon as it
                 * connects; with a channel there already the request is refused. */
                const btc_l2cap_chan_t *ours = find_chan_by_role(u, BTC_CHAN_ROLE_AVCTP);
                if (!ours) {
                    role = BTC_CHAN_ROLE_AVCTP;
                } else if (ours->state == BTC_CHAN_WAIT_CONN_RSP) {
                    role           = BTC_CHAN_ROLE_AVCTP;
                    u->avctp_extra = true;
                } else {
                    busy = true;
                }
#if SOFTBR_WITH_BROWSING
            } else if (psm == BTC_L2CAP_PSM_BROWSE && browses(u) && find_open_chan(u, BTC_CHAN_ROLE_AVCTP)) {
                busy = find_chan_by_role(u, BTC_CHAN_ROLE_BROWSE) != nullptr;
                role = busy ? BTC_CHAN_ROLE_NONE : BTC_CHAN_ROLE_BROWSE;
#endif
#if SOFTBR_WITH_COVER_ART
            } else if (psm == BTC_L2CAP_PSM_COVER && !local_is_sink(u) && covers(u) &&
                       find_open_chan(u, BTC_CHAN_ROLE_AVCTP)) {
                busy = find_chan_by_role(u, BTC_CHAN_ROLE_COVER) != nullptr;
                role = busy ? BTC_CHAN_ROLE_NONE : BTC_CHAN_ROLE_COVER;
#endif
            } else if (kA2dp && psm == BTC_L2CAP_PSM_AVDTP) {
                if (!find_chan_by_role(u, BTC_CHAN_ROLE_AVDTP_SIG)) {
                    role = BTC_CHAN_ROLE_AVDTP_SIG;
                } else if (u->sep_state == BTC_SEP_OPEN && !find_chan_by_role(u, BTC_CHAN_ROLE_AVDTP_MEDIA)) {
                    role = BTC_CHAN_ROLE_AVDTP_MEDIA; /* local change: after AVDTP_OPEN only, the stream is known */
                } else {
                    busy = true;
                }
            }

            btc_l2cap_chan_t *c = (role != BTC_CHAN_ROLE_NONE) ? alloc_chan(u, psm, role) : nullptr;
            uint8_t rsp[8];
            if (c) {
                c->remote_cid = scid;
                c->state      = BTC_CHAN_CONFIG;
                wr_le16(&rsp[0], c->local_cid);
                wr_le16(&rsp[2], scid);
                wr_le16(&rsp[4], 0x0000u); /* Connection Successful */
                wr_le16(&rsp[6], 0x0000u);
                send_l2cap_sig(u, L2CAP_CONN_RSP, ident, rsp, sizeof(rsp));
                send_chan_config_req(u, c);
            } else {
                wr_le16(&rsp[0], 0u);
                wr_le16(&rsp[2], scid);
                /* Local change: busy, blocked (0x0003: security block) */
                wr_le16(&rsp[4], blocked ? 0x0003u : (role == BTC_CHAN_ROLE_NONE && !busy) ? 0x0002u : 0x0004u);
                wr_le16(&rsp[6], 0x0000u);
                send_l2cap_sig(u, L2CAP_CONN_RSP, ident, rsp, sizeof(rsp));
            }
            break;
        }

        case L2CAP_CONN_RSP: {
            if (clen < 8u) break;
            uint16_t dcid   = rd_le16(&d[0]);
            uint16_t scid   = rd_le16(&d[2]);
            uint16_t result = rd_le16(&d[4]);
            btc_l2cap_chan_t *c = find_chan_by_local_cid(u, scid);
            if (!c) {
                if (result == 0x0000u) { /* Local change: given up in the meantime: the peer's end goes too */
                    uint8_t req[4];
                    wr_le16(&req[0], dcid);
                    wr_le16(&req[2], scid);
                    send_l2cap_sig(u, L2CAP_DISCONN_REQ, next_sig_ident(u), req, sizeof(req));
                }
                break;
            }
            /* Local change: closed before this answer came (close_chan), or no answer of ours at all. */
            const bool closing = c->state == BTC_CHAN_WAIT_DISCONN_RSP;
            if (!closing && c->state != BTC_CHAN_WAIT_CONN_RSP) break;

            if (result == 0x0001u) {
                /* Connection Pending (e.g. speaker finishing internal check): keep waiting */
                c->remote_cid = dcid;
                break;
            }
            if (result == 0x0000u) {
                c->remote_cid = dcid;
                c->state      = BTC_CHAN_CONFIG;
                if (closing) {
                    close_chan(u, c);
                    break;
                }
                if (c->role == BTC_CHAN_ROLE_AVCTP && u->avctp_extra) {
                    /* Local change: the peer's AVCTP channel crossed ours and was taken: ours goes. */
                    u->avctp_extra = false;
                    close_chan(u, c);
                    break;
                }
                if (c->role == BTC_CHAN_ROLE_RFCOMM && u->rfcomm_extra) {
                    u->rfcomm_extra = false; /* Local change: the same for RFCOMM */
                    close_chan(u, c);
                    break;
                }
                send_chan_config_req(u, c);
            } else {
                btc_chan_role_t old_role = c->role;
                c->state = BTC_CHAN_CLOSED;
                if (old_role == BTC_CHAN_ROLE_AVDTP_SIG) {
                    /* "No resources" passes: headphones give it while they are busy with their own start or with
                     * another device (Sony WH-1000XM3, 2026-11-15, after "pending"). The other results do not. */
                    u->audio_refusal = result;
                    if (result == L2CAP_CONN_NO_RESOURCES && u->audio_retries < BTC_UPPER_AUDIO_RETRIES) {
                        u->audio_retries++;
                        u->audio_retry_in = BTC_UPPER_AUDIO_RETRY_TICKS;
                    }
                }
                on_channel_closed(u, old_role);
            }
            break;
        }

        case L2CAP_CONF_REQ: {
            if (clen < 4u) break;
            uint16_t dcid  = rd_le16(&d[0]);
            uint16_t flags = rd_le16(&d[2]);
            btc_l2cap_chan_t *c = find_chan_by_local_cid(u, dcid);
            if (!c) {
                uint8_t rej[6] = {0x02, 0x00, d[0], d[1], 0x00, 0x00};
                send_l2cap_sig(u, L2CAP_CMD_REJECT, ident, rej, 6u);
                break;
            }

            uint16_t opt_pos = 4u;
            bool unacceptable_rfc = false;
            uint8_t rfc_fallback[11] = {0x04u, 0x09u, 0x00u, 0,0,0,0,0,0,0,0};
            /* Local change: options this side does not know (1..7 are defined) and that are not hints are refused with
             * "unknown options", and listed in the response. */
            uint8_t  unknown[16];
            uint16_t unknown_len = 0u;
#if SOFTBR_WITH_ERTM
            btc_ertm_neg_t *const b = ertm_neg(u, c);
            bool     fixed = false; /* another mode, or other values, for a channel that is open */
#endif

            while (opt_pos + 2u <= clen) {
                uint8_t otype = d[opt_pos];
                uint8_t olen  = d[opt_pos + 1u];
                if (opt_pos + 2u + olen > clen) break;
                const uint8_t *oval = &d[opt_pos + 2u];
                if ((otype & 0x7Fu) == 0x01u && olen >= 2u) {
                    uint16_t mtu = rd_le16(oval);
                    c->remote_mtu = (mtu < 48u) ? 48u : mtu;
#if SOFTBR_WITH_ERTM
                } else if ((otype & 0x7Fu) == 0x04u && b) {
                    const uint16_t mps = olen >= 9u ? rd_le16(&oval[7]) : 0u;
                    b->cfg_ok = olen >= 9u && oval[0] == 0x03u && oval[1] >= 1u && oval[1] <= 63u && mps >= BTC_ERTM_MPS_MIN;
                    if (c->state == BTC_CHAN_OPEN) {
                        fixed = !b->cfg_ok || oval[1] != b->peer_window || oval[2] != b->peer_tries || mps != b->peer_mps;
                    } else if (b->cfg_ok) { /* nothing else is kept: the channel may open with what is there */
                        b->peer_window = oval[1];
                        b->peer_tries  = oval[2];
                        b->peer_mps    = mps;
                    }
#endif
                } else if ((otype & 0x7Fu) == 0x04u && olen >= 1u && oval[0] != 0x00u) {
                    /* Reject ERTM/Streaming mode -> negotiate Basic L2CAP mode (0x00) */
                    unacceptable_rfc = true;
                } else if ((otype & 0x80u) == 0u && (otype == 0x00u || otype > 0x07u) &&
                           unknown_len + 2u + olen <= sizeof(unknown)) {
                    memcpy(&unknown[unknown_len], &d[opt_pos], 2u + olen);
                    unknown_len = (uint16_t)(unknown_len + 2u + olen);
                }
                opt_pos = (uint16_t)(opt_pos + 2u + olen);
            }

            if (unknown_len > 0u) {
                uint8_t rsp[6 + sizeof(unknown)];
                wr_le16(&rsp[0], c->remote_cid);
                wr_le16(&rsp[2], 0x0000u);
                wr_le16(&rsp[4], 0x0003u); /* Failure - unknown options */
                memcpy(&rsp[6], unknown, unknown_len);
                send_l2cap_sig(u, L2CAP_CONF_RSP, ident, rsp, (uint16_t)(6u + unknown_len));
                break;
            }

#if SOFTBR_WITH_ERTM
            if (fixed) {
                uint8_t rsp[6];
                wr_le16(&rsp[0], c->remote_cid);
                wr_le16(&rsp[2], 0x0000u);
                wr_le16(&rsp[4], 0x0002u); /* Rejected */
                b->cfg_ok = true;
                send_l2cap_sig(u, L2CAP_CONF_RSP, ident, rsp, sizeof(rsp));
                break;
            }
            if (b && (flags & 0x0001u) == 0u) {
                /* This channel has to have enhanced retransmission mode: a peer that asks for another one is told once. */
                if (!b->cfg_ok && b->cfg_refused) {
                    ertm_end(u, c);
                    break;
                }
                uint8_t rsp[6u + RFC_LEN];
                wr_le16(&rsp[0], c->remote_cid);
                wr_le16(&rsp[2], 0x0000u);
                wr_le16(&rsp[4], b->cfg_ok ? 0x0000u : 0x0001u);
                if (b->cfg_ok) {
                    put_rfc(&rsp[6], b->peer_window, b->peer_tries, true, b->peer_mps < BTC_ERTM_MPS ? b->peer_mps : BTC_ERTM_MPS);
                } else {
                    put_rfc(&rsp[6], BTC_ERTM_WINDOW, BTC_ERTM_TRIES, true, BTC_ERTM_MPS);
                }
                b->cfg_refused = !b->cfg_ok;
                c->remote_cfg_rcvd = b->cfg_ok; /* a refused one takes back what was agreed before */
                if (b->cfg_ok && c->state == BTC_CHAN_OPEN) {
                    ertm_mtu(u, c); /* another one than when the channel opened */
                }
                send_l2cap_sig(u, L2CAP_CONF_RSP, ident, rsp, sizeof(rsp));
                if (b->cfg_ok) {
                    send_chan_config_req(u, c);
                    check_chan_open_transition(u, c);
                }
                break;
            }
#endif

            if (unacceptable_rfc) {
                uint8_t rsp[6 + sizeof(rfc_fallback)];
                wr_le16(&rsp[0], c->remote_cid);
                wr_le16(&rsp[2], flags & 0x0001u);
                wr_le16(&rsp[4], 0x0001u); /* Unacceptable Parameters */
                memcpy(&rsp[6], rfc_fallback, sizeof(rfc_fallback));
                send_l2cap_sig(u, L2CAP_CONF_RSP, ident, rsp, sizeof(rsp));
                break;
            }

            uint8_t rsp[6];
            wr_le16(&rsp[0], c->remote_cid);
            wr_le16(&rsp[2], flags & 0x0001u);
            wr_le16(&rsp[4], 0x0000u); /* Success */
            send_l2cap_sig(u, L2CAP_CONF_RSP, ident, rsp, sizeof(rsp));

            if ((flags & 0x0001u) == 0u) {
                c->remote_cfg_rcvd = true;
                send_chan_config_req(u, c);
                check_chan_open_transition(u, c);
            }
            break;
        }

        case L2CAP_CONF_RSP: {
            if (clen < 6u) break;
            uint16_t scid   = rd_le16(&d[0]);
            uint16_t flags  = rd_le16(&d[2]);
            uint16_t result = rd_le16(&d[4]);
            btc_l2cap_chan_t *c = find_chan_by_local_cid(u, scid);
            if (!c) break;

            if (result == 0x0000u && (flags & 0x0001u) == 0u) {
                c->local_cfg_acked = true;
                check_chan_open_transition(u, c);
#if SOFTBR_WITH_ERTM
            } else if (result != 0x0000u && ertm_neg(u, c)) {
                /* Pending: another answer follows. A peer that takes less gets that, once; there is no other mode. */
                if (result == 0x0001u && ertm_less(ertm_neg(u, c), &d[6], (uint16_t)(clen - 6u))) {
                    c->local_cfg_sent = false;
                    send_chan_config_req(u, c);
                } else if (result != 0x0004u) {
                    ertm_end(u, c);
                }
#endif
            } else if (result == 0x0001u) {
                /* Retry config with peer's suggested MTU or default 672 */
                c->local_cfg_sent = false;
                uint8_t req[4];
                wr_le16(&req[0], c->remote_cid);
                wr_le16(&req[2], 0x0000u);
                send_l2cap_sig(u, L2CAP_CONF_REQ, next_sig_ident(u), req, sizeof(req));
                c->local_cfg_sent = true;
            }
            break;
        }

        case L2CAP_DISCONN_REQ: {
            if (clen < 4u) break;
            uint16_t dcid = rd_le16(&d[0]);
            uint16_t scid = rd_le16(&d[2]);
            uint8_t rsp[4];
            wr_le16(&rsp[0], dcid);
            wr_le16(&rsp[2], scid);

            btc_l2cap_chan_t *c = find_chan_by_local_cid(u, dcid);
            if (!c) {
                /* Local change: a channel we do not have: Command Reject, invalid CID (upstream answered it). */
                uint8_t rej[6] = { 0x02u, 0x00u, d[0], d[1], d[2], d[3] };
                send_l2cap_sig(u, L2CAP_CMD_REJECT, ident, rej, sizeof(rej));
                break;
            }
            send_l2cap_sig(u, L2CAP_DISCONN_RSP, ident, rsp, sizeof(rsp));
            {
                btc_chan_role_t old_role = c->role;
                c->state = BTC_CHAN_CLOSED;
                on_channel_closed(u, old_role);
            }
            break;
        }

        case L2CAP_DISCONN_RSP: {
            if (clen < 4u) break;
            uint16_t scid = rd_le16(&d[2]);
            btc_l2cap_chan_t *c = find_chan_by_local_cid(u, scid);
            if (c) {
                btc_chan_role_t old_role = c->role;
                c->state = BTC_CHAN_CLOSED;
                on_channel_closed(u, old_role);
            }
            break;
        }

        case L2CAP_ECHO_REQ:
            send_l2cap_sig(u, L2CAP_ECHO_RSP, ident, d, clen);
            break;

        case L2CAP_INFO_REQ: {
            if (clen < 2u) break;
            uint16_t itype = rd_le16(&d[0]);
            if (itype == 0x0002u) {
                /* Extended Features Mask = 0x00000000 (Basic Mode) */
                uint8_t rsp[8] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
                /* enhanced retransmission mode, for the channels of browsing and cover art */
#if SOFTBR_WITH_BROWSING
                rsp[4] |= browses(u) ? 0x08u : 0x00u;
#endif
#if SOFTBR_WITH_COVER_ART
                rsp[4] |= covers(u) ? 0x08u : 0x00u;
#endif
                send_l2cap_sig(u, L2CAP_INFO_RSP, ident, rsp, sizeof(rsp));
            } else if (itype == 0x0003u) {
                /* Fixed Channels Supported: bit 1 = L2CAP Signaling (0x0001) */
                uint8_t rsp[12] = { 0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0,0,0,0,0,0 };
                send_l2cap_sig(u, L2CAP_INFO_RSP, ident, rsp, sizeof(rsp));
            } else {
                uint8_t rsp[4] = { d[0], d[1], 0x01, 0x00 /* Not Supported */ };
                send_l2cap_sig(u, L2CAP_INFO_RSP, ident, rsp, sizeof(rsp));
            }
            break;
        }

        case L2CAP_ECHO_RSP:
            u->echo_rx++; /* local change, voice2: btc_upper_echo */
            u->echo_rx_bytes += clen;
            break;

        case L2CAP_INFO_RSP:
#if SOFTBR_WITH_BROWSING
            if (clen >= 4u && rd_le16(&d[0]) == 0x0002u) {
                btc_browse_features(u, rd_le16(&d[2]) == 0x0000u && clen >= 8u && (d[4] & 0x08u) != 0u);
            }
#endif
            break;

        case L2CAP_CMD_REJECT:
            /* Local change: "invalid CID": the channel that we are closing is not there any more. */
            if (clen >= 6u && rd_le16(&d[0]) == 0x0002u) {
                btc_l2cap_chan_t *c = find_chan_by_local_cid(u, rd_le16(&d[4]));
                if (c && c->state == BTC_CHAN_WAIT_DISCONN_RSP && c->remote_cid == rd_le16(&d[2])) {
                    const btc_chan_role_t old_role = c->role;
                    c->state = BTC_CHAN_CLOSED;
                    on_channel_closed(u, old_role);
                }
            }
            break;

        default: {
            /* Local change: a command this side does not know: Command Reject, "command not understood". */
            uint8_t rej[2] = { 0x00u, 0x00u };
            send_l2cap_sig(u, L2CAP_CMD_REJECT, ident, rej, sizeof(rej));
            break;
        }
        }

        pos = (uint16_t)(pos + 4u + clen);
    }
}

/* ==== SDP (`PSM 0x0001`): a client for one question, a server for two records (Core Spec Vol 3 Part B) ==== */

/* One attribute of a service record: its ID and its value, a data element. */
struct SdpAttr {
    uint16_t       id;
    const uint8_t *value;
    uint8_t        len;
};

struct SdpRecord {
    uint32_t        handle;
    const SdpAttr  *attrs;   /* in ascending order of ID, the order they are returned in */
    uint8_t         n_attrs;
    const uint16_t *uuids;   /* every UUID in the values: what a service search pattern is matched against */
    uint8_t         n_uuids;
};

/* AudioSource, A2DP 1.3 */
static const uint8_t kA2dpHandle[]   = { 0x0A, 0x00, 0x01, 0x00, 0x01 };
static const uint8_t kA2dpClasses[]  = { 0x35, 0x03, 0x19, 0x11, 0x0A };
static const uint8_t kA2dpProtocol[] = { 0x35, 0x10,
                                         0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x19,   /* L2CAP, PSM 0x0019 */
                                         0x35, 0x06, 0x19, 0x00, 0x19, 0x09, 0x01, 0x03 }; /* AVDTP 1.3 */
static const uint8_t kA2dpProfile[]  = { 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x0D, 0x09, 0x01, 0x03 };
static const uint8_t kA2dpFeatures[] = { 0x09, 0x00, 0x01 }; /* Player */
static constexpr SdpAttr kA2dpAttrs[] = {
    { 0x0000u, kA2dpHandle, sizeof(kA2dpHandle) },     /* ServiceRecordHandle */
    { 0x0001u, kA2dpClasses, sizeof(kA2dpClasses) },   /* ServiceClassIDList */
    { 0x0004u, kA2dpProtocol, sizeof(kA2dpProtocol) }, /* ProtocolDescriptorList */
    { 0x0009u, kA2dpProfile, sizeof(kA2dpProfile) },   /* BluetoothProfileDescriptorList */
    { 0x0311u, kA2dpFeatures, sizeof(kA2dpFeatures) }, /* SupportedFeatures */
};
static const uint16_t kA2dpUuids[] = { 0x110Au, 0x0100u, 0x0019u, 0x110Du };

/* AVRCP 1.5, with cover art 1.6: A/V Remote Control and its Target */
static const uint8_t kAvrcpHandle[]   = { 0x0A, 0x00, 0x01, 0x00, 0x02 };
static const uint8_t kAvrcpClasses[]  = { 0x35, 0x06, 0x19, 0x11, 0x0E, 0x19, 0x11, 0x0C };
static const uint8_t kAvrcpProtocol[] = { 0x35, 0x10,
                                          0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x17,   /* L2CAP, PSM 0x0017 */
                                          0x35, 0x06, 0x19, 0x00, 0x17, 0x09, 0x01, 0x04 }; /* AVCTP 1.4 */
static const uint8_t kAvrcpProfile[]  = { 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x0E, 0x09, 0x01,
                                          SOFTBR_WITH_COVER_ART ? 0x06 : 0x05 };
/* Local change: SupportedFeatures. Categories 1 (the player) and 2 (volume, both ways), the player's settings, and cover
 * art, with the channel for it. */
static const uint8_t kAvrcpFeatures[] = { 0x09, SOFTBR_WITH_COVER_ART ? 0x01 : 0x00, SOFTBR_WITH_TRACK_INFO ? 0x13 : 0x03 };
#if SOFTBR_WITH_COVER_ART
#define COVER_STACK 0x35, 0x0D, 0x35, 0x06, 0x19, 0x01, 0x00, 0x09, (uint8_t)(BTC_L2CAP_PSM_COVER >> 8), \
                    (uint8_t)BTC_L2CAP_PSM_COVER, 0x35, 0x03, 0x19, 0x00, 0x08 /* L2CAP and its PSM, OBEX */
static const uint8_t kAvrcpCover[] = { 0x35, 0x0F, COVER_STACK };
#endif
static constexpr SdpAttr kAvrcpAttrs[] = {
    { 0x0000u, kAvrcpHandle, sizeof(kAvrcpHandle) },
    { 0x0001u, kAvrcpClasses, sizeof(kAvrcpClasses) },
    { 0x0004u, kAvrcpProtocol, sizeof(kAvrcpProtocol) },
    { 0x0009u, kAvrcpProfile, sizeof(kAvrcpProfile) },
#if SOFTBR_WITH_COVER_ART
    { 0x000Du, kAvrcpCover, sizeof(kAvrcpCover) },
#endif
    { 0x0311u, kAvrcpFeatures, sizeof(kAvrcpFeatures) },
};
static const uint16_t kAvrcpUuids[] = { 0x110Eu, 0x110Cu, 0x0100u, 0x0017u,
#if SOFTBR_WITH_COVER_ART
                                        0x0008u,
#endif
};

#if SOFTBR_WITH_BROWSING
/* Local change: the same with a library: the browsing channel, and the feature "supports browsing" */
static const uint8_t kAvrcpBrowsing[] = { 0x35, 0x12, 0x35, 0x10,
                                          0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x1B,   /* L2CAP, PSM 0x001B */
                                          0x35, 0x06, 0x19, 0x00, 0x17, 0x09, 0x01, 0x04 }; /* AVCTP 1.4 */
static const uint8_t kAvrcpBrowsingFeatures[] = { 0x09, SOFTBR_WITH_COVER_ART ? 0x01 : 0x00, 0x53 };
#if SOFTBR_WITH_COVER_ART
static const uint8_t kAvrcpBoth[] = { 0x35, 0x21, 0x35, 0x10,
                                      0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x1B,
                                      0x35, 0x06, 0x19, 0x00, 0x17, 0x09, 0x01, 0x04, COVER_STACK };
#endif
static constexpr SdpAttr kAvrcpBrowsingAttrs[] = {
    { 0x0000u, kAvrcpHandle, sizeof(kAvrcpHandle) },
    { 0x0001u, kAvrcpClasses, sizeof(kAvrcpClasses) },
    { 0x0004u, kAvrcpProtocol, sizeof(kAvrcpProtocol) },
    { 0x0009u, kAvrcpProfile, sizeof(kAvrcpProfile) },
#if SOFTBR_WITH_COVER_ART
    { 0x000Du, kAvrcpBoth, sizeof(kAvrcpBoth) },
#else
    { 0x000Du, kAvrcpBrowsing, sizeof(kAvrcpBrowsing) },
#endif
    { 0x0311u, kAvrcpBrowsingFeatures, sizeof(kAvrcpBrowsingFeatures) },
};
[[maybe_unused]] static constexpr SdpRecord kSdpBrowsingRecords[] = { /* a source's */
    { 0x00010001u, kA2dpAttrs, (uint8_t)(sizeof(kA2dpAttrs) / sizeof(kA2dpAttrs[0])), kA2dpUuids,
      (uint8_t)(sizeof(kA2dpUuids) / sizeof(kA2dpUuids[0])) },
    { 0x00010002u, kAvrcpBrowsingAttrs, (uint8_t)(sizeof(kAvrcpBrowsingAttrs) / sizeof(kAvrcpBrowsingAttrs[0])),
      kAvrcpUuids, (uint8_t)(sizeof(kAvrcpUuids) / sizeof(kAvrcpUuids[0])) },
};
#endif

[[maybe_unused]] static constexpr SdpRecord kSdpRecords[] = { /* a source's */
    { 0x00010001u, kA2dpAttrs, (uint8_t)(sizeof(kA2dpAttrs) / sizeof(kA2dpAttrs[0])), kA2dpUuids,
      (uint8_t)(sizeof(kA2dpUuids) / sizeof(kA2dpUuids[0])) },
    { 0x00010002u, kAvrcpAttrs, (uint8_t)(sizeof(kAvrcpAttrs) / sizeof(kAvrcpAttrs[0])), kAvrcpUuids,
      (uint8_t)(sizeof(kAvrcpUuids) / sizeof(kAvrcpUuids[0])) },
};
#define SDP_RECORD_COUNT (sizeof(kSdpRecords) / sizeof(kSdpRecords[0]))

/* Local change: the records of a sink. AudioSink (A2DP 1.3, AVDTP 1.3, headphone and speaker); the AVRCP 1.5
 * controller (category 1: it controls a player) and target (category 2: the absolute volume), over AVCTP 1.4. Each
 * is in the public browse group. */
static const uint8_t kBrowseGroup[]  = { 0x35, 0x03, 0x19, 0x10, 0x02 }; /* PublicBrowseRoot */
static const uint8_t kSnkHandle[]    = { 0x0A, 0x00, 0x01, 0x00, 0x03 };
static const uint8_t kSnkClasses[]   = { 0x35, 0x03, 0x19, 0x11, 0x0B };
static const uint8_t kSnkFeatures[]  = { 0x09, 0x00, 0x03 }; /* Headphone, Speaker */
static constexpr SdpAttr kSnkAttrs[] = {
    { 0x0000u, kSnkHandle, sizeof(kSnkHandle) },
    { 0x0001u, kSnkClasses, sizeof(kSnkClasses) },
    { 0x0004u, kA2dpProtocol, sizeof(kA2dpProtocol) },
    { 0x0005u, kBrowseGroup, sizeof(kBrowseGroup) },     /* BrowseGroupList */
    { 0x0009u, kA2dpProfile, sizeof(kA2dpProfile) },
    { 0x0311u, kSnkFeatures, sizeof(kSnkFeatures) },
};
static const uint16_t kSnkUuids[] = { 0x110Bu, 0x0100u, 0x0019u, 0x1002u, 0x110Du };

static const uint8_t kCtHandle[]   = { 0x0A, 0x00, 0x01, 0x00, 0x04 };
static const uint8_t kCtClasses[]  = { 0x35, 0x06, 0x19, 0x11, 0x0E, 0x19, 0x11, 0x0F };
/* Category 1; browsing; cover art with GetLinkedThumbnail is added when it is wanted (sdp_put_record) */
static const uint8_t kCtFeatures[] = { 0x09, 0x00, SOFTBR_WITH_BROWSING ? 0x41 : 0x01 };
static constexpr SdpAttr kCtAttrs[] = {
    { 0x0000u, kCtHandle, sizeof(kCtHandle) },
    { 0x0001u, kCtClasses, sizeof(kCtClasses) },
    { 0x0004u, kAvrcpProtocol, sizeof(kAvrcpProtocol) },
    { 0x0005u, kBrowseGroup, sizeof(kBrowseGroup) },
    { 0x0009u, kAvrcpProfile, sizeof(kAvrcpProfile) },
#if SOFTBR_WITH_BROWSING
    { 0x000Du, kAvrcpBrowsing, sizeof(kAvrcpBrowsing) },
#endif
    { 0x0311u, kCtFeatures, sizeof(kCtFeatures) },
};
static const uint16_t kCtUuids[] = { 0x110Eu, 0x110Fu, 0x0100u, 0x0017u, 0x1002u };

static const uint8_t kTgHandle[]   = { 0x0A, 0x00, 0x01, 0x00, 0x05 };
static const uint8_t kTgClasses[]  = { 0x35, 0x03, 0x19, 0x11, 0x0C };
static const uint8_t kTgFeatures[] = { 0x09, 0x00, 0x02 }; /* Category 2 */
static constexpr SdpAttr kTgAttrs[] = {
    { 0x0000u, kTgHandle, sizeof(kTgHandle) },
    { 0x0001u, kTgClasses, sizeof(kTgClasses) },
    { 0x0004u, kAvrcpProtocol, sizeof(kAvrcpProtocol) },
    { 0x0005u, kBrowseGroup, sizeof(kBrowseGroup) },
    { 0x0009u, kAvrcpProfile, sizeof(kAvrcpProfile) },
    { 0x0311u, kTgFeatures, sizeof(kTgFeatures) },
};
static const uint16_t kTgUuids[] = { 0x110Cu, 0x0100u, 0x0017u, 0x1002u, 0x110Eu };

#define SDP_RECS(a, u) a, (uint8_t)(sizeof(a) / sizeof(a[0])), u, (uint8_t)(sizeof(u) / sizeof(u[0]))
static constexpr SdpRecord kSdpSinkRecords[] = {
    { 0x00010003u, SDP_RECS(kSnkAttrs, kSnkUuids) },
    { 0x00010004u, SDP_RECS(kCtAttrs, kCtUuids) },
    { 0x00010005u, SDP_RECS(kTgAttrs, kTgUuids) },
};
#define SDP_RECORD_MAX (SOFTBR_WITH_VOICE != 0 ? 5u : 3u) /* a sink's and a pair of voice records */

/* Local change, voice: HFP 1.8 and HSP 1.2 records, each on its RFCOMM server channel (btc_l2cap_avdtp.h), with
 * Generic Audio as the second class. The AG side (HFP Audio Gateway, HSP Audio Gateway) or the HF side (HFP
 * Hands-Free, HSP Headset). SupportedFeatures as SDP has them (HFP 1.8 5.3), not as AT+BRSF: AG three-way calling
 * (bit 0); HF three-way calling, CLI, voice recognition and remote volume (bits 1 to 4), voice recognition's status and
 * text (bits 6 and 7); and what the caller has (sdp_put_record): echo cancelling (AG bit 1, HF bit 0), the AG's voice
 * recognition, ring tone, voice tags, status and text (bits 2, 3, 4, 6 and 7), wide band speech (bit 5). The AG's Network 1: it can
 * reject a call. */
#define VOICE_PROTO(ch) { 0x35, 0x0C, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x05, 0x19, 0x00, 0x03, 0x08, (ch) }
static const uint8_t kHfpAgHandle[]   = { 0x0A, 0x00, 0x01, 0x00, 0x11 };
static const uint8_t kHfpAgClasses[]  = { 0x35, 0x06, 0x19, 0x11, 0x1F, 0x19, 0x12, 0x03 };
static const uint8_t kHfpAgProtocol[] = VOICE_PROTO(BTC_RFCOMM_CH_HFP_AG);
static const uint8_t kHfpProfile[]    = { 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x1E, 0x09, 0x01, 0x08 };
static const uint8_t kHfpAgNetwork[]  = { 0x08, 0x01 };
static const uint8_t kHfpAgFeatures[] = { 0x09, 0x00, SOFTBR_WITH_CALL_OPTIONS != 0 ? 0x01 : 0x00 };
static constexpr SdpAttr kHfpAgAttrs[] = {
    { 0x0000u, kHfpAgHandle, sizeof(kHfpAgHandle) },
    { 0x0001u, kHfpAgClasses, sizeof(kHfpAgClasses) },
    { 0x0004u, kHfpAgProtocol, sizeof(kHfpAgProtocol) },
    { 0x0005u, kBrowseGroup, sizeof(kBrowseGroup) },
    { 0x0009u, kHfpProfile, sizeof(kHfpProfile) },
    { 0x0301u, kHfpAgNetwork, sizeof(kHfpAgNetwork) }, /* Network */
    { 0x0311u, kHfpAgFeatures, sizeof(kHfpAgFeatures) },
};
static const uint16_t kHfpAgUuids[] = { 0x111Fu, 0x1203u, 0x0100u, 0x0003u, 0x1002u, 0x111Eu };

static const uint8_t kHspAgHandle[]   = { 0x0A, 0x00, 0x01, 0x00, 0x12 };
static const uint8_t kHspAgClasses[]  = { 0x35, 0x06, 0x19, 0x11, 0x12, 0x19, 0x12, 0x03 };
static const uint8_t kHspAgProtocol[] = VOICE_PROTO(BTC_RFCOMM_CH_HSP_AG);
static const uint8_t kHspProfile[]    = { 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x08, 0x09, 0x01, 0x02 };
static constexpr SdpAttr kHspAgAttrs[] = {
    { 0x0000u, kHspAgHandle, sizeof(kHspAgHandle) },
    { 0x0001u, kHspAgClasses, sizeof(kHspAgClasses) },
    { 0x0004u, kHspAgProtocol, sizeof(kHspAgProtocol) },
    { 0x0005u, kBrowseGroup, sizeof(kBrowseGroup) },
    { 0x0009u, kHspProfile, sizeof(kHspProfile) },
};
static const uint16_t kHspAgUuids[] = { 0x1112u, 0x1203u, 0x0100u, 0x0003u, 0x1002u, 0x1108u };

static const uint8_t kHfpHfHandle[]   = { 0x0A, 0x00, 0x01, 0x00, 0x13 };
static const uint8_t kHfpHfClasses[]  = { 0x35, 0x06, 0x19, 0x11, 0x1E, 0x19, 0x12, 0x03 };
static const uint8_t kHfpHfProtocol[] = VOICE_PROTO(BTC_RFCOMM_CH_HFP_HF);
static const uint8_t kHfpHfFeatures[] = { 0x09, 0x00, SOFTBR_WITH_CALL_OPTIONS != 0 ? 0xDE : 0x14 };
static constexpr SdpAttr kHfpHfAttrs[] = {
    { 0x0000u, kHfpHfHandle, sizeof(kHfpHfHandle) },
    { 0x0001u, kHfpHfClasses, sizeof(kHfpHfClasses) },
    { 0x0004u, kHfpHfProtocol, sizeof(kHfpHfProtocol) },
    { 0x0005u, kBrowseGroup, sizeof(kBrowseGroup) },
    { 0x0009u, kHfpProfile, sizeof(kHfpProfile) },
    { 0x0311u, kHfpHfFeatures, sizeof(kHfpHfFeatures) },
};
static const uint16_t kHfpHfUuids[] = { 0x111Eu, 0x1203u, 0x0100u, 0x0003u, 0x1002u };

/* HSP 1.2 5.3: Headset, Headset-HS and Generic Audio; Remote Audio Volume Control (0x0302) true. */
static const uint8_t kHspHsHandle[]   = { 0x0A, 0x00, 0x01, 0x00, 0x14 };
static const uint8_t kHspHsClasses[]  = { 0x35, 0x09, 0x19, 0x11, 0x08, 0x19, 0x11, 0x31, 0x19, 0x12, 0x03 };
static const uint8_t kHspHsProtocol[] = VOICE_PROTO(BTC_RFCOMM_CH_HSP_HS);
static const uint8_t kHspHsVolume[]   = { 0x28, 0x01 };
static constexpr SdpAttr kHspHsAttrs[] = {
    { 0x0000u, kHspHsHandle, sizeof(kHspHsHandle) },
    { 0x0001u, kHspHsClasses, sizeof(kHspHsClasses) },
    { 0x0004u, kHspHsProtocol, sizeof(kHspHsProtocol) },
    { 0x0005u, kBrowseGroup, sizeof(kBrowseGroup) },
    { 0x0009u, kHspProfile, sizeof(kHspProfile) },
    { 0x0302u, kHspHsVolume, sizeof(kHspHsVolume) },
};
static const uint16_t kHspHsUuids[] = { 0x1108u, 0x1131u, 0x1203u, 0x0100u, 0x0003u, 0x1002u };

static constexpr SdpRecord kSdpVoiceRecords[] = {
    { 0x00010011u, SDP_RECS(kHfpAgAttrs, kHfpAgUuids) },
    { 0x00010012u, SDP_RECS(kHspAgAttrs, kHspAgUuids) },
    { 0x00010013u, SDP_RECS(kHfpHfAttrs, kHfpHfUuids) },
    { 0x00010014u, SDP_RECS(kHspHsAttrs, kHspHsUuids) },
};

/* The records of the voice side: the AG pair or the HF pair (not both sides at once), or one of the pair. */
static const SdpRecord *sdp_voice_records(const btc_upper_t *u, size_t *n)
{
    const bool ag = (voice_recs(u) & (BTC_VOICE_REC_HFP_AG | BTC_VOICE_REC_HSP_AG)) != 0u;
    const uint8_t want = ag ? (uint8_t)(voice_recs(u) & (BTC_VOICE_REC_HFP_AG | BTC_VOICE_REC_HSP_AG))
                            : (uint8_t)(voice_recs(u) & (BTC_VOICE_REC_HFP_HF | BTC_VOICE_REC_HSP_HS));
    const size_t first = ag ? 0u : 2u;
    if (want == (ag ? BTC_VOICE_REC_HFP_AG | BTC_VOICE_REC_HSP_AG : BTC_VOICE_REC_HFP_HF | BTC_VOICE_REC_HSP_HS)) {
        *n = 2u;
        return &kSdpVoiceRecords[first];
    }
    *n = want != 0u ? 1u : 0u;
    return &kSdpVoiceRecords[first + ((want & (BTC_VOICE_REC_HSP_AG | BTC_VOICE_REC_HSP_HS)) ? 1u : 0u)];
}

/* The music's, by its role */
static const SdpRecord *sdp_music_records(const btc_upper_t *u, size_t *n)
{
    if (local_is_sink(u)) {
        *n = kAvrcp ? sizeof(kSdpSinkRecords) / sizeof(kSdpSinkRecords[0]) : 1u;
        return kSdpSinkRecords;
    }
#if SOFTBR_WITH_SOURCE
#if SOFTBR_WITH_BROWSING
    if (browses(u)) {
        *n = sizeof(kSdpBrowsingRecords) / sizeof(kSdpBrowsingRecords[0]);
        return kSdpBrowsingRecords;
    }
#endif
    *n = kAvrcp ? SDP_RECORD_COUNT : 1u;
    return kSdpRecords;
#else
    *n = 0u;
    return nullptr;
#endif
}

/* All the records we serve, the music's first */
struct SdpServed {
    const SdpRecord *music, *voice;
    size_t           n_music, n;
    const SdpRecord &operator[](size_t i) const { return i < n_music ? music[i] : voice[i - n_music]; }
};

static SdpServed sdp_records(const btc_upper_t *u)
{
    SdpServed s = {};
    if (!voice_only(u)) {
        s.music = sdp_music_records(u, &s.n_music);
    }
    size_t n_voice = 0u;
    if (voice_recs(u) != 0u) {
        s.voice = sdp_voice_records(u, &n_voice);
    }
    s.n = s.n_music + n_voice;
    return s;
}

/* The longest answer: a sequence of all the records of a role with every attribute (per attribute three bytes of ID,
 * per sequence two of header). Local change: worked out from the records (upstream: 128 bytes). */
static constexpr size_t sdp_answer_size(const SdpRecord *recs, size_t n)
{
    size_t total = 2u;
    for (size_t r = 0; r < n; r++) {
        total += 2u;
        for (size_t i = 0; i < recs[r].n_attrs; i++) {
            total += 3u + recs[r].attrs[i].len;
        }
    }
    return total;
}
static constexpr size_t sdp_larger(size_t a, size_t b) { return a > b ? a : b; }
#define SDP_ANSWER(recs) sdp_answer_size(recs, sizeof(recs) / sizeof(recs[0]))
static constexpr size_t kSdpMusicMax = !kA2dp ? 0u : sdp_larger(SDP_ANSWER(kSdpRecords), SDP_ANSWER(kSdpSinkRecords));
static constexpr size_t kSdpVoiceMax = SOFTBR_WITH_VOICE == 0 ? 0u :
    sdp_larger(sdp_answer_size(&kSdpVoiceRecords[0], 2u), sdp_answer_size(&kSdpVoiceRecords[2], 2u));
/* Local change: both, and a byte more for the length of a sequence of more than 255 bytes */
static constexpr size_t SDP_ANSWER_MAX = kSdpMusicMax + kSdpVoiceMax + 1u;
#if SOFTBR_WITH_BROWSING
static_assert(!kA2dp || SDP_ANSWER(kSdpBrowsingRecords) <= kSdpMusicMax, "a source's records with a library fit too");
#endif
static_assert(kSdpMusicMax < 0x100u && kSdpVoiceMax < 0x100u, "the sequence of a record has a one-byte length");

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)rd_be16(&p[0]) << 16) | rd_be16(&p[2]);
}

/* The data element sequence that starts at `p`: its contents, and in `used` the length of the whole element. False
 * when there is no sequence there or it is longer than the `len` bytes that are left. */
static bool sdp_sequence(const uint8_t *p, uint16_t len, const uint8_t **body, uint16_t *body_len, uint16_t *used)
{
    uint32_t n   = 0u;
    uint16_t hdr = 0u;
    if (len >= 2u && p[0] == 0x35u) {
        n   = p[1];
        hdr = 2u;
    } else if (len >= 3u && p[0] == 0x36u) {
        n   = rd_be16(&p[1]);
        hdr = 3u;
    } else if (len >= 5u && p[0] == 0x37u) {
        n   = rd_be32(&p[1]);
        hdr = 5u;
    } else {
        return false;
    }
    if (n > (uint32_t)(len - hdr)) {
        return false;
    }
    *body     = &p[hdr];
    *body_len = (uint16_t)n;
    *used     = (uint16_t)(hdr + n);
    return true;
}

/* The UUID element at `p` (16, 32 or 128 bits): its length, 0 when there is none, and its value as the short form
 * of the Bluetooth base UUID; a 128-bit UUID that is not built on the base gets a value no record holds. */
static uint16_t sdp_uuid(const uint8_t *p, uint16_t len, uint32_t *value)
{
    static const uint8_t kBaseTail[12] = { 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB };
    if (len >= 3u && p[0] == 0x19u) {
        *value = rd_be16(&p[1]);
        return 3u;
    }
    if (len >= 5u && p[0] == 0x1Au) {
        *value = rd_be32(&p[1]);
        return 5u;
    }
    if (len >= 17u && p[0] == 0x1Cu) {
        *value = (memcmp(&p[5], kBaseTail, sizeof(kBaseTail)) == 0) ? rd_be32(&p[1]) : 0xFFFFFFFFu;
        return 17u;
    }
    return 0u;
}

/* A service search pattern is a list of UUIDs, at least one. */
static bool sdp_pattern_valid(const uint8_t *pattern, uint16_t len)
{
    uint16_t pos = 0u;
    while (pos < len) {
        uint32_t value = 0u;
        const uint16_t used = sdp_uuid(&pattern[pos], (uint16_t)(len - pos), &value);
        if (used == 0u) {
            return false;
        }
        pos = (uint16_t)(pos + used);
    }
    return len > 0u;
}

/* A pattern matches a record that holds every one of its UUIDs, in any attribute and any order (Core Spec Vol 3
 * Part B, Service Search Patterns). The pattern has passed sdp_pattern_valid. */
static bool sdp_record_matches(const SdpRecord &r, const uint8_t *pattern, uint16_t len)
{
    uint16_t pos = 0u;
    while (pos < len) {
        uint32_t value = 0u;
        pos = (uint16_t)(pos + sdp_uuid(&pattern[pos], (uint16_t)(len - pos), &value));
        bool held = false;
        for (uint8_t i = 0; i < r.n_uuids; i++) {
            held = held || (r.uuids[i] == value);
        }
        if (!held) {
            return false;
        }
    }
    return true;
}

/* The element of an attribute ID list at `p`: a 16-bit ID, or a 32-bit range with the first ID in its high half and
 * the last in its low half. Returns the element's length, 0 when it is neither. */
static uint16_t sdp_id_range(const uint8_t *p, uint16_t len, uint16_t *first, uint16_t *last)
{
    if (len >= 3u && p[0] == 0x09u) {
        *first = rd_be16(&p[1]);
        *last  = *first;
        return 3u;
    }
    if (len >= 5u && p[0] == 0x0Au) {
        *first = rd_be16(&p[1]);
        *last  = rd_be16(&p[3]);
        return 5u;
    }
    return 0u;
}

static bool sdp_id_list_valid(const uint8_t *ids, uint16_t len)
{
    uint16_t pos = 0u;
    while (pos < len) {
        uint16_t first = 0u, last = 0u;
        const uint16_t used = sdp_id_range(&ids[pos], (uint16_t)(len - pos), &first, &last);
        if (used == 0u) {
            return false;
        }
        pos = (uint16_t)(pos + used);
    }
    return len > 0u;
}

/* The list has passed sdp_id_list_valid. */
static bool sdp_id_wanted(const uint8_t *ids, uint16_t len, uint16_t id)
{
    uint16_t pos = 0u;
    while (pos < len) {
        uint16_t first = 0u, last = 0u;
        pos = (uint16_t)(pos + sdp_id_range(&ids[pos], (uint16_t)(len - pos), &first, &last));
        if (id >= first && id <= last) {
            return true;
        }
    }
    return false;
}

/* The attribute list of one record, with the attributes the request names: a sequence of IDs and values. Returns
 * its length; SDP_ANSWER_MAX is room for all of it. */
static uint16_t sdp_put_record(const btc_upper_t *u, const SdpRecord &r, const uint8_t *ids, uint16_t ids_len, uint8_t *out)
{
    const uint16_t voice_flags = voice_recs(u); /* BTC_VOICE_* */
    uint16_t at = 2u;
    for (uint8_t i = 0; i < r.n_attrs; i++) {
        const SdpAttr &a = r.attrs[i];
        if (!sdp_id_wanted(ids, ids_len, a.id)) {
            continue;
        }
        out[at] = 0x09u;
        wr_be16(&out[at + 1u], a.id);
        memcpy(&out[at + 3u], a.value, a.len);
        const bool ag = a.value == kHfpAgFeatures;
        if (SOFTBR_WITH_VOICE != 0 && (ag || a.value == kHfpHfFeatures)) {
            out[at + 5u] |= (uint8_t)((ag && (voice_flags & BTC_VOICE_AG_RECOGNITION) ? 0x04u : 0u) |
                                      (ag && (voice_flags & BTC_VOICE_AG_RING_TONE) ? 0x08u : 0u) |
                                      (ag && (voice_flags & BTC_VOICE_AG_TAGS) ? 0x10u : 0u) |
                                      (ag && (voice_flags & BTC_VOICE_AG_STATUS) ? 0xC0u : 0u) |
                                      ((voice_flags & BTC_VOICE_ECHO_CANCELLING) ? (ag ? 0x02u : 0x01u) : 0u) |
                                      ((voice_flags & BTC_VOICE_WIDE_BAND) ? 0x20u : 0u));
        }
#if SOFTBR_WITH_COVER_ART
        if (a.value == kCtFeatures && covers(u)) {
            out[at + 4u] |= 0x02u;
        }
#endif
        at = (uint16_t)(at + 3u + a.len);
    }
    out[0] = 0x35u;
    out[1] = (uint8_t)(at - 2u);
    return at;
}

static void sdp_send_error(btc_upper_t *u, const btc_l2cap_chan_t *c, uint16_t tx_id, uint16_t code)
{
    uint8_t err[7] = { SDP_ERROR_RSP, 0, 0, 0x00, 0x02, 0, 0 };
    wr_be16(&err[1], tx_id);
    wr_be16(&err[5], code);
    send_l2cap_frame(u, c->remote_cid, err, sizeof(err));
}

/* One part of an attribute answer. The request's MaximumAttributeByteCount limits the attribute bytes of one
 * response (Core Spec Vol 3 Part B, SDP_ServiceAttributeRequest and SDP_ServiceSearchAttributeRequest: 7 is its
 * smallest value), and the PDU has to fit the MTU the peer gave for the channel; what is left
 * follows when the peer repeats its request with the continuation state of this part, which is the offset of the
 * next one. Headphones ask in small steps: Sony WH-1000XM3 allows 32 bytes on a channel with an MTU of 48, and an
 * answer that ignored both was dropped there (2026-11-15). `state` is the request's continuation state, its
 * length byte first. */
static void sdp_send_attr_part(btc_upper_t *u, const btc_l2cap_chan_t *c, uint8_t pdu_id, uint16_t tx_id,
                               const uint8_t *answer, uint16_t total, uint16_t max_bytes, const uint8_t *state,
                               uint16_t state_len)
{
    if (max_bytes < 7u || state_len < 1u || state_len != (uint16_t)(1u + state[0])) {
        sdp_send_error(u, c, tx_id, SDP_ERR_INVALID_SYNTAX);
        return;
    }
    uint16_t offset = 0u;
    if (state[0] != 0u) {
        offset = (state[0] == 2u) ? rd_be16(&state[1]) : 0u;
        if (offset == 0u || offset >= total) {
            sdp_send_error(u, c, tx_id, SDP_ERR_INVALID_CONTINUATION);
            return;
        }
    }
    /* Next to the attribute bytes: PDU header 5, byte count 2, continuation state up to 3. The MTU is 48 or more. */
    const uint16_t room = (uint16_t)(c->remote_mtu - 10u);
    uint16_t part = (uint16_t)(total - offset);
    if (part > max_bytes) {
        part = max_bytes;
    }
    if (part > room) {
        part = room;
    }
    uint8_t rsp[10u + SDP_ANSWER_MAX];
    rsp[0] = pdu_id;
    wr_be16(&rsp[1], tx_id);
    wr_be16(&rsp[5], part);
    memcpy(&rsp[7], &answer[offset], part);
    uint16_t at = (uint16_t)(7u + part);
    if ((uint16_t)(offset + part) < total) {
        rsp[at] = 0x02u;
        wr_be16(&rsp[at + 1u], (uint16_t)(offset + part));
        at = (uint16_t)(at + 3u);
    } else {
        rsp[at++] = 0x00u;
    }
    wr_be16(&rsp[3], (uint16_t)(at - 5u));
    send_l2cap_frame(u, c->remote_cid, rsp, at);
}

static void handle_sdp_pdu(btc_upper_t *u, btc_l2cap_chan_t *c, const uint8_t *p, uint16_t len)
{
    if (len < 5u) {
        return;
    }
    uint8_t  pdu_id = p[0];
    uint16_t tx_id  = rd_be16(&p[1]);
    uint16_t plen   = rd_be16(&p[3]);
    if (5u + plen > len) {
        return;
    }
    const uint8_t *body = &p[5];

    if (c->role == BTC_CHAN_ROLE_SDP_CLIENT && voice_asks(u) != 0u) {
        /* Local change: the voice client puts the parts of the answer together, asking again while there is a
         * continuation state */
        /* the answer goes to the caller before the channel closes: its next question takes the same channel */
        if (pdu_id != SDP_SERVICE_SEARCH_ATTR_RSP || tx_id != u->sdp_tx_id || plen < 3u) {
            if (pdu_id == SDP_ERROR_RSP) {
                sdp_voice_result(u, false);
                if (voice_asks(u) == 0u) {
                    close_chan(u, c);
                }
            }
            return;
        }
        const uint16_t n = rd_be16(&body[0]);
        if (2u + n + 1u > plen || 2u + n + 1u + body[2u + n] > plen || body[2u + n] > 16u) {
            sdp_voice_result(u, false);
            if (voice_asks(u) == 0u) {
                close_chan(u, c);
            }
            return;
        }
        const uint16_t room = (uint16_t)(sizeof(u->sdp_ans) - u->sdp_ans_len);
        const uint16_t take = n < room ? n : room;
        memcpy(&u->sdp_ans[u->sdp_ans_len], &body[2], take);
        u->sdp_ans_len = (uint16_t)(u->sdp_ans_len + take);
        const uint8_t *state = &body[2u + n];
        if (state[0] != 0u && take == n && n != 0u) {
            sdp_voice_query(u, c, state, (uint8_t)(1u + state[0]));
            return;
        }
        sdp_voice_result(u, state[0] == 0u || n != 0u); /* "more to come" without anything: no answer */
        if (voice_asks(u) == 0u) {
            close_chan(u, c);
        }
        return;
    }

    if (c->role == BTC_CHAN_ROLE_SDP_CLIENT) {
        /* Any valid SDP response completes discovery -> disconnect SDP and open AVDTP! */
        if (pdu_id == SDP_SERVICE_SEARCH_ATTR_RSP || pdu_id == SDP_SERVICE_SEARCH_RSP || pdu_id == SDP_ERROR_RSP) {
            close_chan(u, c);
        }
        return;
    }

    /* SDP server for the peer's questions about the source. Each request: parameters, then a continuation state.
     * Local change: the records of the role (sdp_records). */
    const SdpServed recs = sdp_records(u);
    const uint8_t *pattern = nullptr, *ids = nullptr;
    uint16_t pattern_len = 0u, ids_len = 0u, used = 0u;

    if (pdu_id == SDP_SERVICE_SEARCH_REQ) {
        /* ServiceSearchPattern, MaximumServiceRecordCount, ContinuationState (none: the handles fit one answer) */
        if (!sdp_sequence(body, plen, &pattern, &pattern_len, &used) || !sdp_pattern_valid(pattern, pattern_len) ||
            plen != (uint16_t)(used + 3u) || body[used + 2u] != 0u) {
            sdp_send_error(u, c, tx_id, SDP_ERR_INVALID_SYNTAX);
            return;
        }
        const uint16_t max_count = rd_be16(&body[used]);
        uint8_t  rsp[5u + 4u + 4u * SDP_RECORD_MAX + 1u];
        uint16_t count = 0u;
        for (size_t i = 0; i < recs.n && count < max_count; i++) {
            if (sdp_record_matches(recs[i], pattern, pattern_len)) {
                wr_be32(&rsp[9u + 4u * count], recs[i].handle);
                count++;
            }
        }
        const uint16_t at = (uint16_t)(9u + 4u * count);
        rsp[0] = SDP_SERVICE_SEARCH_RSP;
        wr_be16(&rsp[1], tx_id);
        wr_be16(&rsp[3], (uint16_t)(at + 1u - 5u));
        wr_be16(&rsp[5], count); /* TotalServiceRecordCount */
        wr_be16(&rsp[7], count); /* CurrentServiceRecordCount */
        rsp[at] = 0x00u;         /* ContinuationState: none */
        send_l2cap_frame(u, c->remote_cid, rsp, (uint16_t)(at + 1u));
    } else if (pdu_id == SDP_SERVICE_ATTR_REQ) {
        /* ServiceRecordHandle, MaximumAttributeByteCount, AttributeIDList, ContinuationState */
        if (plen < 6u || !sdp_sequence(&body[6], (uint16_t)(plen - 6u), &ids, &ids_len, &used) ||
            !sdp_id_list_valid(ids, ids_len)) {
            sdp_send_error(u, c, tx_id, SDP_ERR_INVALID_SYNTAX);
            return;
        }
        const uint32_t handle = rd_be32(&body[0]);
        const SdpRecord *rec  = nullptr;
        for (size_t i = 0; i < recs.n; i++) {
            if (recs[i].handle == handle) {
                rec = &recs[i];
            }
        }
        if (rec == nullptr) {
            sdp_send_error(u, c, tx_id, SDP_ERR_INVALID_HANDLE);
            return;
        }
        uint8_t answer[SDP_ANSWER_MAX];
        const uint16_t total = sdp_put_record(u, *rec, ids, ids_len, answer);
        sdp_send_attr_part(u, c, SDP_SERVICE_ATTR_RSP, tx_id, answer, total, rd_be16(&body[4]), &body[6u + used],
                           (uint16_t)(plen - 6u - used));
    } else if (pdu_id == SDP_SERVICE_SEARCH_ATTR_REQ) {
        /* ServiceSearchPattern, MaximumAttributeByteCount, AttributeIDList, ContinuationState */
        uint16_t ids_used = 0u;
        if (!sdp_sequence(body, plen, &pattern, &pattern_len, &used) || !sdp_pattern_valid(pattern, pattern_len) ||
            plen < (uint16_t)(used + 2u) ||
            !sdp_sequence(&body[used + 2u], (uint16_t)(plen - used - 2u), &ids, &ids_len, &ids_used) ||
            !sdp_id_list_valid(ids, ids_len)) {
            sdp_send_error(u, c, tx_id, SDP_ERR_INVALID_SYNTAX);
            return;
        }
        /* One attribute list per matching record, in a sequence; none match: an empty sequence. */
        uint8_t  buf[SDP_ANSWER_MAX];
        uint16_t total = 3u;
        for (size_t i = 0; i < recs.n; i++) {
            if (sdp_record_matches(recs[i], pattern, pattern_len)) {
                total = (uint16_t)(total + sdp_put_record(u, recs[i], ids, ids_len, &buf[total]));
            }
        }
        const uint16_t lists  = (uint16_t)(total - 3u);
        uint8_t       *answer = buf;
        if (lists < 0x100u) { /* a one-byte length */
            answer = &buf[1];
            total--;
            answer[0] = 0x35u;
            answer[1] = (uint8_t)lists;
        } else {
            answer[0] = 0x36u;
            wr_be16(&answer[1], lists);
        }
        const uint16_t state_at = (uint16_t)(used + 2u + ids_used);
        sdp_send_attr_part(u, c, SDP_SERVICE_SEARCH_ATTR_RSP, tx_id, answer, total, rd_be16(&body[used]),
                           &body[state_at], (uint16_t)(plen - state_at));
    } else {
        sdp_send_error(u, c, tx_id, SDP_ERR_INVALID_SYNTAX);
    }
}

/* Local change, voice: SDP_ServiceSearchAttributeRequest for one UUID, the attributes a voice client needs
 * (ServiceClassIDList, ProtocolDescriptorList, BluetoothProfileDescriptorList, SupportedFeatures), with the
 * continuation state of the last part. */
static void sdp_voice_query(btc_upper_t *u, const btc_l2cap_chan_t *c, const uint8_t *state, uint8_t state_len)
{
    if (!state) {
        u->sdp_ans_len = 0u;
    }
    const uint16_t max_bytes = (uint16_t)(c->remote_mtu > 64u ? c->remote_mtu - 10u : 48u);
    uint8_t q[5u + 5u + 2u + 14u + 17u];
    uint16_t at = 5u;
    const uint8_t pattern[5] = { 0x35, 0x03, 0x19, (uint8_t)(voice_asks(u) >> 8), (uint8_t)voice_asks(u) };
    memcpy(&q[at], pattern, sizeof(pattern));
    at = (uint16_t)(at + sizeof(pattern));
    wr_be16(&q[at], max_bytes);
    at = (uint16_t)(at + 2u);
    static const uint8_t kIds[] = { 0x35, 0x0C, 0x09, 0x00, 0x01, 0x09, 0x00, 0x04, 0x09, 0x00, 0x09, 0x09, 0x03, 0x11 };
    memcpy(&q[at], kIds, sizeof(kIds));
    at = (uint16_t)(at + sizeof(kIds));
    if (state && state_len > 0u && state_len <= 17u) {
        memcpy(&q[at], state, state_len);
        at = (uint16_t)(at + state_len);
    } else {
        q[at++] = 0x00u;
    }
    u->sdp_tx_id = (uint16_t)(u->sdp_tx_id + 1u);
    q[0] = SDP_SERVICE_SEARCH_ATTR_REQ;
    wr_be16(&q[1], u->sdp_tx_id);
    wr_be16(&q[3], (uint16_t)(at - 5u));
    send_l2cap_frame(u, c->remote_cid, q, at);
}

static void sdp_voice_result(btc_upper_t *u, bool ok)
{
    const uint16_t uuid = voice_asks(u);
    if (uuid == 0u) {
        return;
    }
    u->sdp_uuid = 0u;
    if (u->ops.on_sdp_result) {
        u->ops.on_sdp_result(u->ops.ctx, uuid, ok ? u->sdp_ans : nullptr, ok ? u->sdp_ans_len : 0u);
    }
}

#if SOFTBR_WITH_COVER_ART
/* Local change, a sink: where the source has its pictures: SDP_ServiceSearchAttributeRequest for the additional
 * protocols (0x000D) of its remote control target. The answer is put together in btc_cover.cpp's memory, as is. */
static void sdp_cover_query(btc_upper_t *u, const btc_l2cap_chan_t *c, const uint8_t *state, uint8_t state_len)
{
    static const uint8_t kQuery[] = { 0x35, 0x03, 0x19, 0x11, 0x0C, 0x02, 0x00, 0x35, 0x03, 0x09, 0x00, 0x0D };
    uint8_t q[5u + sizeof(kQuery) + 17u];
    if (!state) {
        u->cv.sdp_have = 0u;
    }
    memcpy(&q[5], kQuery, sizeof(kQuery));
    uint16_t at = 5u + sizeof(kQuery);
    if (state && state_len <= 17u) {
        memcpy(&q[at], state, state_len);
        at = (uint16_t)(at + state_len);
    } else {
        q[at++] = 0x00u;
    }
    u->cv.sdp_tx = (uint16_t)(u->cv.sdp_tx + 1u);
    q[0] = SDP_SERVICE_SEARCH_ATTR_REQ;
    wr_be16(&q[1], u->cv.sdp_tx);
    wr_be16(&q[3], (uint16_t)(at - 5u));
    send_l2cap_frame(u, c->remote_cid, q, at);
}

/* The next sequence of a list of them; false: there is no more. */
static bool sdp_next(const uint8_t **p, uint16_t *n, const uint8_t **body, uint16_t *body_n)
{
    uint16_t used = 0u;
    if (!sdp_sequence(*p, *n, body, body_n, &used)) {
        return false;
    }
    *p += used;
    *n = (uint16_t)(*n - used);
    return true;
}

/* The PSM of the first protocol stack in an answer about attribute 0x000D that has OBEX over L2CAP; 0: none has. */
static uint16_t sdp_obex_psm(const uint8_t *p, uint16_t n)
{
    const uint8_t *recs, *rec, *stacks, *stack, *proto;
    uint16_t       recs_n, rec_n, stacks_n, stack_n, proto_n;
    if (!sdp_next(&p, &n, &recs, &recs_n)) {
        return 0u;
    }
    while (sdp_next(&recs, &recs_n, &rec, &rec_n)) {
        if (rec_n < 3u || rec[0] != 0x09u || rd_be16(&rec[1]) != 0x000Du) {
            continue; /* a record without it */
        }
        rec += 3;
        rec_n = (uint16_t)(rec_n - 3u);
        if (!sdp_next(&rec, &rec_n, &stacks, &stacks_n)) {
            continue;
        }
        while (sdp_next(&stacks, &stacks_n, &stack, &stack_n)) {
            uint16_t psm  = 0u;
            bool     obex = false;
            while (sdp_next(&stack, &stack_n, &proto, &proto_n)) {
                uint32_t       id   = 0u;
                const uint16_t used = sdp_uuid(proto, proto_n, &id);
                if (used != 0u && id == 0x0100u && proto_n >= used + 3u && proto[used] == 0x09u) {
                    psm = rd_be16(&proto[used + 1u]);
                }
                obex = obex || (used != 0u && id == 0x0008u);
            }
            if (obex && psm > 0x1000u && (psm & 0x0101u) == 0x0001u) { /* as every PSM of no fixed use is */
                return psm;
            }
        }
    }
    return 0u;
}

static void sdp_cover_answer(btc_upper_t *u, btc_l2cap_chan_t *c, const uint8_t *p, uint16_t len)
{
    if (len < 5u || rd_be16(&p[1]) != u->cv.sdp_tx) {
        return;
    }
    const uint8_t *body = &p[5];
    const uint16_t plen = (uint16_t)(len - 5u);
    uint16_t       room = 0u;
    uint8_t       *ans  = btc_cover_scratch(u, &room);
    const uint16_t have = u->cv.sdp_have;
    uint16_t       psm  = 0u;
    if (p[0] == SDP_SERVICE_SEARCH_ATTR_RSP && plen >= 3u) {
        const uint16_t n = rd_be16(&body[0]);
        if (n <= plen - 3u && n <= room - have && body[2u + n] <= 16u && body[2u + n] <= plen - 3u - n) {
            memcpy(&ans[have], &body[2], n);
            u->cv.sdp_have = (uint16_t)(have + n);
            if (body[2u + n] != 0u && n != 0u) {
                sdp_cover_query(u, c, &body[2u + n], (uint8_t)(1u + body[2u + n]));
                return;
            }
            psm = sdp_obex_psm(ans, u->cv.sdp_have);
        }
    }
    btc_cover_found(u, psm);
    close_chan(u, c); /* its end begins the next step */
}
#endif

/* ==== AVDTP 1.3 Signaling Handler (`PSM 0x0019`) ==== */
/* Local change: rewritten. Upstream accepted every command and took only the answers of a source's own setup. Here
 * one stream end point of either type (SEID 1, SBC) with the states and error codes of AVDTP 1.3, as acceptor and as
 * initiator of every signal, and messages in fragments both ways. The source's own setup sends what it sent before
 * (GET_ALL_CAPABILITIES and delay reporting only when btc_upper_set_delay_reporting asks for them). */

/* What the local codec takes, as an SBC codec information element and a bitpool range. The source: what its encoder
 * can do, more than it offers (a peer that configures it may pick 32 kHz or 8 blocks, as upstream let it); 8
 * subbands. The sink: everything the decoder does, up to its bitpool. */
struct SbcAbility {
    uint8_t octet0, octet1, max_bp;
};

static SbcAbility sbc_ability(const btc_upper_t *u)
{
    if (local_is_sink(u)) {
        return { 0xFFu, 0xFFu, u->sink_bitpool_max };
    }
    return { 0xFFu, 0xF7u, 250u };
}

static bool one_bit(uint8_t x)
{
    return x != 0u && (x & (x - 1u)) == 0u;
}

/* A2DP's error for a configuration the local codec cannot take, 0 when it can. */
static uint8_t check_sbc(const btc_upper_t *u, const uint8_t ie[4])
{
    const SbcAbility a = sbc_ability(u);
    const uint8_t freq = ie[0] & 0xF0u, mode = ie[0] & 0x0Fu;
    const uint8_t blk = ie[1] & 0xF0u, sb = ie[1] & 0x0Cu, al = ie[1] & 0x03u;
    if (!one_bit(freq)) return BTC_A2DP_ERR_INVALID_SAMPLING_FREQUENCY;
    if (!(freq & a.octet0)) return BTC_A2DP_ERR_NOT_SUPPORTED_SAMPLING_FREQ;
    if (!one_bit(mode)) return BTC_A2DP_ERR_INVALID_CHANNEL_MODE;
    if (!(mode & a.octet0)) return BTC_A2DP_ERR_NOT_SUPPORTED_CHANNEL_MODE;
    if (!one_bit(blk) || !(blk & a.octet1)) return BTC_A2DP_ERR_INVALID_BLOCK_LENGTH;
    if (!one_bit(sb)) return BTC_A2DP_ERR_INVALID_SUBBANDS;
    if (!(sb & a.octet1)) return BTC_A2DP_ERR_NOT_SUPPORTED_SUBBANDS;
    if (!one_bit(al)) return BTC_A2DP_ERR_INVALID_ALLOCATION_METHOD;
    if (!(al & a.octet1)) return BTC_A2DP_ERR_NOT_SUPPORTED_ALLOCATION;
    if (ie[2] < 2u || ie[2] > bitpool_limit(mode, (sb & 0x04u) ? 8u : 4u) || ie[2] > ie[3]) {
        return BTC_A2DP_ERR_INVALID_MINIMUM_BITPOOL;
    }
    if (ie[3] > 250u) return BTC_A2DP_ERR_INVALID_MAXIMUM_BITPOOL;
    if (ie[3] > a.max_bp) return BTC_A2DP_ERR_NOT_SUPPORTED_MAX_BITPOOL;
    return 0u;
}

static uint16_t put_codec(uint8_t *out, const uint8_t ie[4])
{
    out[0] = AVDTP_CAT_MEDIA_CODEC;
    out[1] = 0x06u;
    out[2] = 0x00u; /* Audio */
    out[3] = 0x00u; /* SBC */
    memcpy(&out[4], ie, 4u);
    return 8u;
}

/* The capabilities of the local end point. The source's are upstream's: 44.1 and 48 kHz, every mode, 16 blocks,
 * 8 subbands, loudness, bitpool 2 to 53. Delay reporting only in GET_ALL_CAPABILITIES. */
static uint16_t avdtp_local_caps(const btc_upper_t *u, bool all, uint8_t *out)
{
    static const uint8_t kSrcIe[4] = { 0x3Fu, 0x15u, 2u, 53u };
    const uint8_t snk_ie[4] = { 0xFFu, 0xFFu, 2u, u->sink_bitpool_max };
    uint16_t n = 0u;
    out[n++] = AVDTP_CAT_MEDIA_TRANSPORT;
    out[n++] = 0x00u;
    n = (uint16_t)(n + put_codec(&out[n], local_is_sink(u) ? snk_ie : kSrcIe));
    if (local_is_sink(u) && u->offer_scms_t) {
        out[n++] = AVDTP_CAT_CONTENT_PROTECTION;
        out[n++] = 0x02u;
        out[n++] = 0x02u; /* SCMS-T, 0x0002 */
        out[n++] = 0x00u;
    }
    if (all && u->delay_reporting) {
        out[n++] = AVDTP_CAT_DELAY_REPORTING;
        out[n++] = 0x00u;
    }
    return n;
}

/* A configuration as service capabilities: media transport, the codec, content protection, delay reporting. */
static uint16_t avdtp_cfg_caps(const uint8_t ie[4], bool cp, bool delay, uint8_t *out)
{
    uint16_t n = 0u;
    out[n++] = AVDTP_CAT_MEDIA_TRANSPORT;
    out[n++] = 0x00u;
    n = (uint16_t)(n + put_codec(&out[n], ie));
    if (cp) {
        out[n++] = AVDTP_CAT_CONTENT_PROTECTION;
        out[n++] = 0x02u;
        out[n++] = 0x02u;
        out[n++] = 0x00u;
    }
    if (delay) {
        out[n++] = AVDTP_CAT_DELAY_REPORTING;
        out[n++] = 0x00u;
    }
    return n;
}

#if SOFTBR_WITH_AAC
/* The same for AAC: media transport, the codec, delay reporting. */
static uint16_t aac_cfg_caps(const uint8_t ie[BTC_AAC_IE_LEN], bool delay, uint8_t *out)
{
    out[0] = AVDTP_CAT_MEDIA_TRANSPORT;
    out[1] = 0x00u;
    out[2] = AVDTP_CAT_MEDIA_CODEC;
    out[3] = 2u + BTC_AAC_IE_LEN;
    out[4] = 0x00u; /* Audio */
    out[5] = BTC_CODEC_AAC;
    memcpy(&out[6], ie, BTC_AAC_IE_LEN);
    if (!delay) {
        return 6u + BTC_AAC_IE_LEN;
    }
    out[6u + BTC_AAC_IE_LEN] = AVDTP_CAT_DELAY_REPORTING;
    out[7u + BTC_AAC_IE_LEN] = 0x00u;
    return 8u + BTC_AAC_IE_LEN;
}
#endif

static void stream_config_changed(btc_upper_t *u)
{
    if (u->ops.on_stream_config) {
        u->ops.on_stream_config(u->ops.ctx, &u->cfg);
    }
}

static const btc_l2cap_chan_t *media_chan(const btc_upper_t *u)
{
    return find_chan_by_role_const(u, BTC_CHAN_ROLE_AVDTP_MEDIA);
}

/* The configuration in force: u->cfg, and for a sink upstream's negotiated_* too (a source sets those from the
 * configuration with select_sbc_from_caps, which also picks its starting bitpool). */
static void cfg_set(btc_upper_t *u, uint8_t remote_seid, const uint8_t ie[4], bool delay, bool cp)
{
    btc_stream_cfg_t &k = u->cfg;
    k.remote_seid = remote_seid;
#if SOFTBR_WITH_AAC
    k.codec = BTC_CODEC_SBC;
#endif
    memcpy(k.codec_ie, ie, 4u);
    k.delay_reporting = delay;
    k.scms_t          = cp;
    const uint8_t f = ie[0] & 0xF0u, m = ie[0] & 0x0Fu, b = ie[1] & 0xF0u;
    k.sbc.freq     = f == 0x80u ? SBC_FREQ_16000 : f == 0x40u ? SBC_FREQ_32000 : f == 0x20u ? SBC_FREQ_44100
                                                                                           : SBC_FREQ_48000;
    k.sbc.mode     = m == 0x08u ? SBC_MODE_MONO : m == 0x04u ? SBC_MODE_DUAL_CHANNEL : m == 0x02u ? SBC_MODE_STEREO
                                                                                           : SBC_MODE_JOINT_STEREO;
    k.sbc.blocks   = b == 0x80u ? 4u : b == 0x40u ? 8u : b == 0x20u ? 12u : 16u;
    k.sbc.subbands = (ie[1] & 0x08u) ? 4u : 8u;
    k.sbc.alloc    = (ie[1] & 0x02u) ? SBC_ALLOC_SNR : SBC_ALLOC_LOUDNESS;
    const uint8_t limit = bitpool_limit(m, k.sbc.subbands), most = ie[3] < limit ? ie[3] : limit;
    k.sbc.bitpool  = most;
    k.bitpool_min  = ie[2];
    k.bitpool_max  = most;
    u->chosen_acp_seid = remote_seid;
    if (local_is_sink(u)) {
        u->negotiated_sbc         = k.sbc;
        u->negotiated_bitpool_min = ie[2];
        u->negotiated_bitpool_max = most;
    }
}

/* A configuration for the local end point (SET_CONFIGURATION) or a change of it (RECONFIGURE, which may only name
 * the codec and content protection). 0, or the error and in *cat the category at fault. */
struct CfgIn {
    uint8_t ie[4];
    bool    transport, codec, cp, delay;
};

static uint8_t avdtp_parse_cfg(const btc_upper_t *u, const uint8_t *p, uint16_t n, bool reconfigure, CfgIn *out,
                               uint8_t *cat)
{
    memset(out, 0, sizeof(*out));
    *cat = 0u;
    uint16_t pos = 0u;
    while (pos < n) {
        if ((uint16_t)(n - pos) < 2u) {
            return BTC_AVDTP_ERR_BAD_PAYLOAD_FORMAT;
        }
        const uint8_t  c = p[pos], l = p[pos + 1u];
        const uint8_t *v = &p[pos + 2u];
        *cat = c;
        if ((uint32_t)pos + 2u + l > n) {
            return BTC_AVDTP_ERR_BAD_LENGTH;
        }
        if (c == 0u || c > AVDTP_CAT_DELAY_REPORTING) {
            return BTC_AVDTP_ERR_BAD_SERV_CATEGORY;
        }
        if (reconfigure && c != AVDTP_CAT_MEDIA_CODEC && c != AVDTP_CAT_CONTENT_PROTECTION) {
            return BTC_AVDTP_ERR_INVALID_CAPABILITIES;
        }
        switch (c) {
        case AVDTP_CAT_MEDIA_TRANSPORT:
            if (l != 0u) return BTC_AVDTP_ERR_BAD_MEDIA_TRANSPORT_FORMAT;
            out->transport = true;
            break;
        case AVDTP_CAT_CONTENT_PROTECTION:
            if (!local_is_sink(u) || !u->offer_scms_t) return BTC_AVDTP_ERR_UNSUPPORTED_CONFIGURATION;
            if (l < 2u) return BTC_A2DP_ERR_INVALID_CP_FORMAT;
            if (rd_le16(v) != 0x0002u) return BTC_A2DP_ERR_INVALID_CP_TYPE;
            if (l != 2u) return BTC_A2DP_ERR_INVALID_CP_FORMAT; /* SCMS-T carries no data here */
            out->cp = true;
            break;
        case AVDTP_CAT_MEDIA_CODEC: {
            if (l < 2u) return BTC_AVDTP_ERR_BAD_PAYLOAD_FORMAT;
            if ((v[0] >> 4) != 0x00u) return BTC_A2DP_ERR_INVALID_CODEC_TYPE; /* not audio */
            if (v[1] != 0x00u) {
                /* MPEG-1,2 Audio, MPEG-2,4 AAC, ATRAC and vendor codecs exist; other values do not */
                const bool known = v[1] == 0x01u || v[1] == 0x02u || v[1] == 0x04u || v[1] == 0xFFu;
                return known ? BTC_A2DP_ERR_NOT_SUPPORTED_CODEC_TYPE : BTC_A2DP_ERR_INVALID_CODEC_TYPE;
            }
            if (l != 6u) return BTC_AVDTP_ERR_BAD_PAYLOAD_FORMAT;
            const uint8_t err = check_sbc(u, &v[2]);
            if (err != 0u) return err;
            memcpy(out->ie, &v[2], 4u);
            out->codec = true;
            break;
        }
        case AVDTP_CAT_DELAY_REPORTING:
            /* A source takes delay reports whether it asked for them or not, as upstream did. */
            if (local_is_sink(u) && !u->delay_reporting) return BTC_AVDTP_ERR_UNSUPPORTED_CONFIGURATION;
            if (l != 0u) return BTC_AVDTP_ERR_BAD_PAYLOAD_FORMAT;
            out->delay = true;
            break;
        default: /* reporting, recovery, header compression, multiplexing */
            return BTC_AVDTP_ERR_UNSUPPORTED_CONFIGURATION;
        }
        pos = (uint16_t)(pos + 2u + l);
    }
    if (reconfigure) {
        if (!out->codec && !out->cp) {
            *cat = 0u;
            return BTC_AVDTP_ERR_BAD_PAYLOAD_FORMAT;
        }
    } else if (!out->transport) {
        *cat = AVDTP_CAT_MEDIA_TRANSPORT;
        return BTC_AVDTP_ERR_BAD_MEDIA_TRANSPORT_FORMAT;
    } else if (!out->codec) {
        *cat = AVDTP_CAT_MEDIA_CODEC;
        return BTC_AVDTP_ERR_UNSUPPORTED_CONFIGURATION;
    }
    return 0u;
}

/* A configuration taken now: by SET_CONFIGURATION, RECONFIGURE, or the answer to ours. A source's encoder follows a
 * reconfiguration that comes with the media channel open. */
static void avdtp_apply(btc_upper_t *u, uint8_t remote_seid, const uint8_t ie[4], bool delay, bool cp, bool again)
{
    if (!local_is_sink(u)) {
        uint8_t caps[8], unused[4];
        bool    d = false;
        put_codec(caps, ie);
        select_sbc_from_caps(u, caps, sizeof(caps), unused, &d);
    }
    cfg_set(u, remote_seid, ie, delay, cp);
    stream_config_changed(u);
    const btc_l2cap_chan_t *m = media_chan(u);
    if (again && !local_is_sink(u) && m && m->state == BTC_CHAN_OPEN && u->ops.on_avdtp_ready) {
        u->ops.on_avdtp_ready(u->ops.ctx, &u->negotiated_sbc, m->remote_mtu);
    }
}

static void avdtp_send_delay_report(btc_upper_t *u)
{
    const uint8_t p[3] = { (uint8_t)(u->cfg.remote_seid << 2), (uint8_t)(u->sink_delay >> 8), (uint8_t)u->sink_delay };
    send_avdtp_cmd(u, AVDTP_DELAYREPORT, p, 3u);
}

/* A stream that ends (CLOSE, ABORT): its media channel goes first, released by the initiator; without one it is idle
 * at once. */
static void avdtp_end_stream(btc_upper_t *u, btc_sep_state_t st, bool initiator)
{
    set_sep_state(u, st);
    if (u->cmd_held) { /* they waited for encryption, and were for this stream */
        u->cmd_n    = 0u;
        u->cmd_held = false;
    }
    btc_l2cap_chan_t *m = find_chan_by_role(u, BTC_CHAN_ROLE_AVDTP_MEDIA);
    if (!m) {
        sep_to_idle(u);
    } else if (initiator && m->state != BTC_CHAN_WAIT_DISCONN_RSP) {
        close_chan(u, m);
    }
}

static void avdtp_reject(btc_upper_t *u, btc_l2cap_chan_t *c, uint8_t label, uint8_t sig, uint8_t err, uint8_t first)
{
    uint8_t  p[2];
    uint16_t n = 0u;
    switch (sig) {
    case AVDTP_ABORT:
        return; /* ABORT has no reject */
    case AVDTP_SET_CONFIGURATION:
    case AVDTP_RECONFIGURE:
    case AVDTP_START:
    case AVDTP_SUSPEND:
        p[n++] = first; /* the category at fault, or the first SEID that failed */
        break;
    default:
        break;
    }
    p[n++] = err;
    send_avdtp_msg(u, c, label, AVDTP_MSG_RESPONSE_REJECT, sig, p, n);
}

static void avdtp_accept(btc_upper_t *u, btc_l2cap_chan_t *c, uint8_t label, uint8_t sig, const uint8_t *p, uint16_t n)
{
    send_avdtp_msg(u, c, label, AVDTP_MSG_RESPONSE_ACCEPT, sig, p, n);
}

/* The SEID of a command about the stream. */
static bool seid_is_ours(const btc_upper_t *u, uint8_t b)
{
    return (b >> 2) == (stream_is_aac(u) ? AVDTP_LOCAL_AAC_SEID : AVDTP_LOCAL_SEID);
}

static void stream_state_cb(btc_upper_t *u, bool streaming)
{
    if (u->ops.on_stream_state) {
        u->ops.on_stream_state(u->ops.ctx, streaming);
    }
}

/* ---- The peer's commands (acceptor) ---- */
static void avdtp_acp(btc_upper_t *u, btc_l2cap_chan_t *c, uint8_t label, uint8_t sig, const uint8_t *b, uint16_t n)
{
    const btc_sep_state_t st = (btc_sep_state_t)u->sep_state;
    u->acp_wait = 0u; /* the peer is setting up the stream */

    switch (sig) {
    case AVDTP_DISCOVER: {
        const uint8_t info[2] = { (uint8_t)((AVDTP_LOCAL_SEID << 2) | (st != BTC_SEP_IDLE ? 0x02u : 0x00u)),
                                  (uint8_t)(local_is_sink(u) ? 0x08u : 0x00u) }; /* Audio; TSEP 0 source, 1 sink */
        avdtp_accept(u, c, label, sig, info, 2u);
        return;
    }
    case AVDTP_GET_CAPABILITIES:
    case AVDTP_GET_ALL_CAPABILITIES: {
        if (n < 1u) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_LENGTH, 0u);
#if SOFTBR_WITH_AAC
        } else if (!local_is_sink(u) && (b[0] >> 2) == AVDTP_LOCAL_AAC_SEID) {
            /* The end point AAC is configured from: MPEG-2 and MPEG-4 AAC LC, 8 to 48 kHz, one or two channels, VBR,
             * up to 320 kbit/s. DISCOVER does not list it, so that a sink never picks it by itself. */
            static const uint8_t kAacIe[BTC_AAC_IE_LEN] = { 0xC0u, 0xFFu, 0x8Cu, 0x84u, 0xE2u, 0x00u };
            uint8_t caps[24];
            avdtp_accept(u, c, label, sig, caps,
                         aac_cfg_caps(kAacIe, sig == AVDTP_GET_ALL_CAPABILITIES && u->delay_reporting, caps));
#endif
        } else if ((b[0] >> 2) != AVDTP_LOCAL_SEID) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_ACP_SEID, 0u);
        } else {
            uint8_t caps[24];
            avdtp_accept(u, c, label, sig, caps, avdtp_local_caps(u, sig == AVDTP_GET_ALL_CAPABILITIES, caps));
        }
        return;
    }
    case AVDTP_SET_CONFIGURATION: {
        CfgIn   in;
        uint8_t cat = 0u, err = 0u;
        if (n < 2u) {
            err = BTC_AVDTP_ERR_BAD_LENGTH;
        } else if ((b[0] >> 2) != AVDTP_LOCAL_SEID) {
            err = BTC_AVDTP_ERR_BAD_ACP_SEID;
        } else if (st != BTC_SEP_IDLE) {
            err = BTC_AVDTP_ERR_SEP_IN_USE;
        } else {
            err = avdtp_parse_cfg(u, &b[2], (uint16_t)(n - 2u), false, &in, &cat);
        }
        if (err != 0u) {
            avdtp_reject(u, c, label, sig, err, cat);
            return;
        }
        u->sep_probe_idx = u->sep_count; /* the peer sets up the stream: our own setup stops */
        sw_on_peer_config(u);
        set_sep_state(u, BTC_SEP_CONFIGURED);
        avdtp_accept(u, c, label, sig, nullptr, 0u);
        if (u->cmd_sig == AVDTP_DISCOVER || u->cmd_sig == AVDTP_GET_CAPABILITIES ||
            u->cmd_sig == AVDTP_GET_ALL_CAPABILITIES) {
            u->cmd_sig = 0u; /* and its answer, should it come, is not waited for: the next commands go at once */
            avdtp_cmd_next(u);
        }
        avdtp_apply(u, (uint8_t)((b[1] >> 2) & 0x3Fu), in.ie, in.delay, in.cp, false);
        if (local_is_sink(u) && in.delay) {
            avdtp_send_delay_report(u); /* the sink reports its delay once configured */
        }
        return;
    }
    case AVDTP_GET_CONFIGURATION: {
        if (n < 1u) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_LENGTH, 0u);
        } else if (!seid_is_ours(u, b[0])) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_ACP_SEID, 0u);
        } else if (st == BTC_SEP_IDLE) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_STATE, 0u);
        } else {
            uint8_t  caps[24];
            uint16_t len = 0u;
#if SOFTBR_WITH_AAC
            if (stream_is_aac(u)) {
                len = aac_cfg_caps(u->cfg.aac_ie, u->cfg.delay_reporting, caps);
            }
#endif
            if (len == 0u) {
                len = avdtp_cfg_caps(u->cfg.codec_ie, u->cfg.scms_t, u->cfg.delay_reporting, caps);
            }
            avdtp_accept(u, c, label, sig, caps, len);
        }
        return;
    }
    case AVDTP_RECONFIGURE: {
        CfgIn   in;
        uint8_t cat = 0u, err = 0u;
        if (n < 1u) {
            err = BTC_AVDTP_ERR_BAD_LENGTH;
        } else if (!seid_is_ours(u, b[0])) {
            err = BTC_AVDTP_ERR_BAD_ACP_SEID;
        } else if (st == BTC_SEP_IDLE) {
            err = BTC_AVDTP_ERR_SEP_NOT_IN_USE;
        } else if (st != BTC_SEP_OPEN) {
            err = BTC_AVDTP_ERR_BAD_STATE; /* only an open stream, not started, is reconfigured */
        } else if (stream_is_aac(u)) {
            err = BTC_AVDTP_ERR_UNSUPPORTED_CONFIGURATION; /* its units come as they are in one configuration */
            cat = AVDTP_CAT_MEDIA_CODEC;
        } else {
            err = avdtp_parse_cfg(u, &b[1], (uint16_t)(n - 1u), true, &in, &cat);
        }
        if (err != 0u) {
            avdtp_reject(u, c, label, sig, err, cat);
            return;
        }
        avdtp_accept(u, c, label, sig, nullptr, 0u);
        uint8_t ie[4];
        memcpy(ie, in.codec ? in.ie : u->cfg.codec_ie, 4u);
        avdtp_apply(u, u->cfg.remote_seid, ie, u->cfg.delay_reporting, in.cp || u->cfg.scms_t, true);
        return;
    }
    case AVDTP_OPEN: {
        if (n < 1u) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_LENGTH, 0u);
        } else if (!seid_is_ours(u, b[0])) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_ACP_SEID, 0u);
        } else if (st != BTC_SEP_CONFIGURED) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_STATE, 0u);
        } else {
            set_sep_state(u, BTC_SEP_OPEN); /* the initiator opens the media channel next */
            avdtp_accept(u, c, label, sig, nullptr, 0u);
        }
        return;
    }
    case AVDTP_START:
    case AVDTP_SUSPEND: {
        if (n < 1u) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_LENGTH, 0u);
            return;
        }
        for (uint16_t i = 0u; i < n; i++) {
            if (!seid_is_ours(u, b[i])) {
                avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_ACP_SEID, b[i]);
                return;
            }
        }
        const btc_l2cap_chan_t *m = media_chan(u);
        if (sig == AVDTP_START ? (st != BTC_SEP_OPEN || !m || m->state != BTC_CHAN_OPEN)
                               : st != BTC_SEP_STREAMING) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_STATE, b[0]);
            return;
        }
        set_sep_state(u, sig == AVDTP_START ? BTC_SEP_STREAMING : BTC_SEP_OPEN);
        avdtp_accept(u, c, label, sig, nullptr, 0u);
        stream_state_cb(u, sig == AVDTP_START);
        return;
    }
    case AVDTP_CLOSE: {
        if (n < 1u) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_LENGTH, 0u);
        } else if (!seid_is_ours(u, b[0])) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_ACP_SEID, 0u);
        } else if (st != BTC_SEP_OPEN && st != BTC_SEP_STREAMING) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_STATE, 0u);
        } else {
            avdtp_accept(u, c, label, sig, nullptr, 0u);
            stream_state_cb(u, false);
            avdtp_end_stream(u, BTC_SEP_CLOSING, false);
        }
        return;
    }
    case AVDTP_ABORT: {
        if (n < 1u || !seid_is_ours(u, b[0])) {
            return; /* no reject for ABORT: ignored */
        }
        avdtp_accept(u, c, label, sig, nullptr, 0u);
        stream_state_cb(u, false);
        if (st != BTC_SEP_IDLE) {
            avdtp_end_stream(u, BTC_SEP_ABORTING, false);
        }
        return;
    }
    case AVDTP_SECURITY_CONTROL: {
        if (n < 1u) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_LENGTH, 0u);
        } else if (!seid_is_ours(u, b[0])) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_ACP_SEID, 0u);
        } else if (st == BTC_SEP_IDLE) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_STATE, 0u);
        } else if (!local_is_sink(u) || !u->offer_scms_t) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_NOT_SUPPORTED_COMMAND, 0u);
        } else {
            /* SCMS-T defines no exchange here: the data comes back as it came. */
            const uint16_t len = (uint16_t)((n - 1u) > 32u ? 32u : (n - 1u));
            avdtp_accept(u, c, label, sig, &b[1], len);
        }
        return;
    }
    case AVDTP_DELAYREPORT: {
        if (n < 3u) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_LENGTH, 0u);
        } else if (!seid_is_ours(u, b[0])) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_ACP_SEID, 0u);
        } else if (local_is_sink(u)) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_NOT_SUPPORTED_COMMAND, 0u); /* a sink sends them */
        } else if (st == BTC_SEP_IDLE || st == BTC_SEP_CLOSING || st == BTC_SEP_ABORTING) {
            avdtp_reject(u, c, label, sig, BTC_AVDTP_ERR_BAD_STATE, 0u);
        } else {
            u->peer_delay = rd_be16(&b[1]);
            avdtp_accept(u, c, label, sig, nullptr, 0u);
            if (u->ops.on_delay_report) {
                u->ops.on_delay_report(u->ops.ctx, u->peer_delay);
            }
        }
        return;
    }
    default:
        send_avdtp_rsp(u, c, label, AVDTP_MSG_GENERAL_REJECT, sig, nullptr, 0u);
        return;
    }
}

/* ---- The configuration a sink picks from a source's capabilities ---- */
static bool sink_pick(const btc_upper_t *u, const uint8_t *caps, uint16_t n, uint8_t ie[4], bool *delay, bool *cp)
{
    uint8_t r[4]  = { 0u, 0u, 0u, 0u };
    bool    sbc   = false;
    *delay = false;
    *cp    = false;
    for (uint16_t pos = 0u; pos + 2u <= n;) {
        const uint8_t  cat = caps[pos], len = caps[pos + 1u];
        const uint8_t *v   = &caps[pos + 2u];
        if ((uint32_t)pos + 2u + len > n) {
            break;
        }
        if (cat == AVDTP_CAT_DELAY_REPORTING) {
            *delay = true;
        } else if (cat == AVDTP_CAT_CONTENT_PROTECTION && len >= 2u && rd_le16(v) == 0x0002u) {
            *cp = true;
        } else if (cat == AVDTP_CAT_MEDIA_CODEC && len >= 6u && (v[0] >> 4) == 0x00u && v[1] == 0x00u) {
            memcpy(r, &v[2], 4u);
            sbc = true;
        }
        pos = (uint16_t)(pos + 2u + len);
    }
    if (!sbc) {
        return false;
    }
    /* Each field: the first the source offers, in this order. */
    static const uint8_t kFreq44[4] = { 0x20u, 0x10u, 0x40u, 0x80u }, kFreq48[4] = { 0x10u, 0x20u, 0x40u, 0x80u };
    static const uint8_t kMode[4] = { 0x01u, 0x02u, 0x04u, 0x08u }, kBlk[4] = { 0x10u, 0x20u, 0x40u, 0x80u };
    static const uint8_t kSb[2] = { 0x04u, 0x08u }, kAl[2] = { 0x01u, 0x02u };
    auto pick = [](uint8_t have, const uint8_t *order, int k) -> uint8_t {
        for (int i = 0; i < k; i++) {
            if (have & order[i]) {
                return order[i];
            }
        }
        return 0u;
    };
    const uint8_t f = pick(r[0], u->prefer_44k1 ? kFreq44 : kFreq48, 4), m = pick(r[0], kMode, 4);
    const uint8_t b = pick(r[1], kBlk, 4), s = pick(r[1], kSb, 2), a = pick(r[1], kAl, 2);
    const uint8_t lo = r[2] < 2u ? 2u : r[2];
    const uint8_t hi = r[3] > u->sink_bitpool_max ? u->sink_bitpool_max : r[3];
    if (!f || !m || !b || !s || !a || hi < lo) {
        return false;
    }
    ie[0]  = (uint8_t)(f | m);
    ie[1]  = (uint8_t)(b | s | a);
    ie[2]  = lo;
    ie[3]  = hi;
    *delay = *delay && u->delay_reporting;
    *cp    = *cp && u->offer_scms_t;
    return true;
}

/* The peer's audio end points of the other type than ours, from its answer to DISCOVER; with `all`, those in use too. */
static void avdtp_list_seps(btc_upper_t *u, const uint8_t *body, uint16_t blen, bool all)
{
    u->sep_count = 0u;
    const uint8_t want_tsep = local_is_sink(u) ? 0x00u : 0x01u;
    for (uint16_t i = 0u; i + 1u < blen && u->sep_count < sizeof(u->sep_list); i += 2u) {
        uint8_t seid       = (uint8_t)((body[i] >> 2) & 0x3Fu);
        bool    in_use     = (body[i] & 0x02u) != 0u;
        uint8_t media_type = (uint8_t)((body[i + 1u] >> 4) & 0x0Fu);
        uint8_t tsep       = (uint8_t)((body[i + 1u] >> 3) & 0x01u);
        if ((all || !in_use) && media_type == 0x00u /* Audio */ && tsep == want_tsep && seid != 0u) {
            u->sep_list[u->sep_count++] = seid;
        }
    }
#if SOFTBR_WITH_AAC
    u->sw.noted = 0u;
    u->sw.asked = false;
    u->sw.seid  = 0u;
    u->sw.delay = false;
    u->sw.aac_n = 0u;
#endif
}

/* ---- Answers to our commands (initiator) ---- */
static void avdtp_int_accepted(btc_upper_t *u, uint8_t sig, const uint8_t *body, uint16_t blen)
{
    if (sw_accepted(u, sig, body, blen)) {
        return;
    }
    const btc_sep_state_t st = (btc_sep_state_t)u->sep_state;
    switch (sig) {
    case AVDTP_DISCOVER: {
        avdtp_list_seps(u, body, blen, false);
        u->sep_probe_idx = 0u;
        avdtp_result(u, sig, 0u);
        avdtp_probe_next_sep(u);
        return;
    }

    case AVDTP_GET_CAPABILITIES:
    case AVDTP_GET_ALL_CAPABILITIES: {
        if (st != BTC_SEP_IDLE || u->sep_probe_idx >= u->sep_count) {
            return;
        }
        avdtp_result(u, sig, 0u);
        sw_note_caps(u, u->sep_probe_idx, body, blen);
        uint8_t codec_ie[4];
        bool    has_delay = false, has_cp = false, ok;
        if (local_is_sink(u)) {
            ok = sink_pick(u, body, blen, codec_ie, &has_delay, &has_cp);
        } else {
            ok = select_sbc_from_caps(u, body, blen, codec_ie, &has_delay);
            u->chosen_has_delay_report = has_delay;
            has_delay = has_delay && u->delay_reporting;
        }
        if (!ok) {
            u->sep_probe_idx++;
            avdtp_probe_next_sep(u);
            return;
        }
        u->chosen_acp_seid = u->sep_list[u->sep_probe_idx];
        memcpy(u->cfg_next, codec_ie, 4u);
        u->cfg_next_delay = has_delay;
        u->cfg_next_cp    = has_cp;
        uint8_t cfg[2u + 16u];
        cfg[0] = (uint8_t)(u->chosen_acp_seid << 2);
        cfg[1] = (uint8_t)(AVDTP_LOCAL_SEID << 2);
        const uint16_t clen = (uint16_t)(2u + avdtp_cfg_caps(codec_ie, has_cp, has_delay, &cfg[2]));
        send_avdtp_cmd(u, AVDTP_SET_CONFIGURATION, cfg, clen);
        return;
    }

    case AVDTP_SET_CONFIGURATION: {
        avdtp_result(u, sig, 0u);
        if (st != BTC_SEP_IDLE) {
            return; /* the peer configured our end point meanwhile and goes on with the setup */
        }
        set_sep_state(u, BTC_SEP_CONFIGURED);
        avdtp_apply(u, u->chosen_acp_seid, u->cfg_next, u->cfg_next_delay, u->cfg_next_cp, false);
        if (local_is_sink(u) && u->cfg.delay_reporting) {
            avdtp_send_delay_report(u);
        }
        uint8_t op[1] = { (uint8_t)(u->chosen_acp_seid << 2) };
        send_avdtp_cmd(u, AVDTP_OPEN, op, 1u);
        return;
    }

    case AVDTP_OPEN:
        if (st == BTC_SEP_CONFIGURED) {
            set_sep_state(u, BTC_SEP_OPEN);
            open_outgoing_chan(u, BTC_L2CAP_PSM_AVDTP, BTC_CHAN_ROLE_AVDTP_MEDIA);
        }
        break;

    case AVDTP_START:
        if (st == BTC_SEP_OPEN || st == BTC_SEP_STREAMING) {
            set_sep_state(u, BTC_SEP_STREAMING);
            stream_state_cb(u, true);
        }
        break;

    case AVDTP_SUSPEND:
        if (st == BTC_SEP_STREAMING) {
            set_sep_state(u, BTC_SEP_OPEN);
        }
        stream_state_cb(u, false);
        sw_on_suspended(u);
        break;

    case AVDTP_CLOSE:
    case AVDTP_ABORT:
        if (st != BTC_SEP_IDLE) {
            if (st == BTC_SEP_STREAMING) {
                stream_state_cb(u, false);
            }
            avdtp_end_stream(u, sig == AVDTP_CLOSE ? BTC_SEP_CLOSING : BTC_SEP_ABORTING, true);
        }
        break;

    case AVDTP_RECONFIGURE:
        if (st == BTC_SEP_OPEN) {
            avdtp_apply(u, u->cfg.remote_seid, u->cfg_next, u->cfg.delay_reporting, u->cfg.scms_t, true);
        }
        break;

    default: /* GET_CONFIGURATION, SECURITY_CONTROL, DELAYREPORT */
        break;
    }
    avdtp_result(u, sig, 0u);
}

static void avdtp_int_rejected(btc_upper_t *u, uint8_t sig, uint8_t err)
{
    avdtp_result(u, sig, err);
    if (sw_rejected(u, sig, err)) {
        return;
    }
    if (sig == AVDTP_GET_ALL_CAPABILITIES && !u->caps_basic) {
        u->caps_basic = true; /* a peer before AVDTP 1.3: the same end point again, with GET_CAPABILITIES */
        avdtp_probe_next_sep(u);
    } else if (sig == AVDTP_GET_CAPABILITIES || sig == AVDTP_GET_ALL_CAPABILITIES || sig == AVDTP_SET_CONFIGURATION) {
        u->sep_probe_idx++;
        avdtp_probe_next_sep(u);
    }
}

#if SOFTBR_WITH_AAC
/* ==== Local change: AAC pass-through (btc_aac.h): the sink's codecs, and a change of codec ====
 * One step after the other, each begun by the answer to the last: what the sink offers (once a link), SUSPEND, CLOSE
 * and the release of the media channel, SET_CONFIGURATION on the other end point, OPEN and a new media channel. */
enum {
    SW_NONE = 0u,
    SW_LIST,      /* DISCOVER: the sink set up the stream itself, so its end points are not known */
    SW_ASK,       /* each of them is asked for its codec */
    SW_SUSPEND,
    SW_CLOSE,     /* until the media channel is gone */
    SW_CONFIGURE, /* until the new one is open */
    SW_RESTORE,   /* failed half way: the stream is aborted, then one is set up as at the connection */
};

static void sw_finish(btc_upper_t *u, uint8_t result)
{
    u->sw.step = SW_NONE;
    if (result == BTC_SWITCH_FAILED && avdtp_sig_chan(u)) {
        const btc_l2cap_chan_t *m = media_chan(u);
        if (u->sep_state == BTC_SEP_IDLE) {
            avdtp_begin_setup(u);
        } else if (!m || m->state != BTC_CHAN_OPEN) {
            u->sw.step  = SW_RESTORE;
            u->sw.ticks = 0u;
            (void)btc_upper_request_abort(u);
        }
    }
    if (u->ops.on_codec_switch) {
        u->ops.on_codec_switch(u->ops.ctx, result);
    }
}

static void sw_configure(btc_upper_t *u)
{
    const bool aac = u->sw.codec == BTC_CODEC_AAC;
    uint8_t    cfg[BTC_AVDTP_CMD_PARAMS];
    uint16_t   n = 2u;
    u->sw.step         = SW_CONFIGURE;
    u->chosen_acp_seid = aac ? u->sw.seid : u->sw.sbc_seid;
    cfg[0] = (uint8_t)(u->chosen_acp_seid << 2);
    cfg[1] = (uint8_t)((aac ? AVDTP_LOCAL_AAC_SEID : AVDTP_LOCAL_SEID) << 2);
    if (aac) {
        n = (uint16_t)(n + aac_cfg_caps(u->sw.ie, u->sw.delay && u->delay_reporting, &cfg[2]));
    } else {
        /* What avdtp_int_accepted takes for the stream once it is accepted. */
        memcpy(u->cfg_next, u->sw.sbc_ie, 4u);
        u->cfg_next_delay = u->sw.sbc_delay;
        u->cfg_next_cp    = false;
        n = (uint16_t)(n + avdtp_cfg_caps(u->sw.sbc_ie, false, u->sw.sbc_delay, &cfg[2]));
    }
    send_avdtp_cmd(u, AVDTP_SET_CONFIGURATION, cfg, n);
}

static void sw_close(btc_upper_t *u)
{
    if (u->sep_state == BTC_SEP_IDLE) {
        sw_configure(u);
        return;
    }
    u->sw.step = SW_CLOSE; /* a stream the sink is closing itself: on with it when that is done (sw_on_idle) */
    if (u->sep_state == BTC_SEP_OPEN || u->sep_state == BTC_SEP_STREAMING) {
        const uint8_t p[1] = { (uint8_t)(u->cfg.remote_seid << 2) };
        send_avdtp_cmd(u, AVDTP_CLOSE, p, 1u);
    }
}

/* What the sink offers is known: the result at once, or BTC_SWITCH_PENDING with the stream's release under way. */
static uint8_t sw_go(btc_upper_t *u)
{
    if (u->sw.codec == BTC_CODEC_AAC) {
        uint8_t i = 0u;
        while (i < u->sw.aac_n &&
               !btc_aac_pick(u->sw.aac[i].caps, u->sw.rate, u->sw.channels, u->sw.bitrate, u->sw.ie)) {
            i++;
        }
        if (i < u->sw.aac_n) {
            u->sw.seid  = u->sw.aac[i].seid;
            u->sw.delay = u->sw.aac[i].delay;
            memcpy(u->sw.caps, u->sw.aac[i].caps, BTC_AAC_IE_LEN);
        }
        if (i == u->sw.aac_n) {
            u->sw.codec   = BTC_CODEC_SBC;
            u->sw.refused = true;
        } else if (stream_is_aac(u) && u->cfg.remote_seid == u->sw.seid && memcmp(u->cfg.aac_ie, u->sw.ie, 3u) == 0) {
            return BTC_SWITCH_OK; /* same object type, rate and channels: AAC tracks follow on without a gap */
        }
    }
    if (u->sw.codec == BTC_CODEC_SBC && !stream_is_aac(u) && u->sep_state != BTC_SEP_IDLE) {
        return u->sw.refused ? BTC_SWITCH_REFUSED : BTC_SWITCH_OK;
    }
    u->start_requested = false;
    u->sw.ticks        = 0u;
    if (u->sep_state == BTC_SEP_STREAMING) {
        u->sw.step         = SW_SUSPEND;
        const uint8_t p[1] = { (uint8_t)(u->cfg.remote_seid << 2) };
        if (!avdtp_cmd_waits(u, AVDTP_SUSPEND)) { /* the host may have just asked for one */
            send_avdtp_cmd(u, AVDTP_SUSPEND, p, 1u);
        }
    } else {
        sw_close(u);
    }
    return BTC_SWITCH_PENDING;
}

/* The next end point is asked for its codec; after the last one the change goes on. */
static uint8_t sw_ask(btc_upper_t *u)
{
    static_assert(sizeof(u->sep_list) <= 32u, "a bit of sw.noted for each end point");
    u->sw.step = SW_ASK;
    while (u->sw.idx < u->sep_count && (u->sw.noted & (1u << u->sw.idx)) != 0u) {
        u->sw.idx++; /* told already, at the connection */
    }
    if (u->sw.idx < u->sep_count) {
        const uint8_t p[1] = { (uint8_t)(u->sep_list[u->sw.idx] << 2) };
        const bool    all  = u->delay_reporting && !u->caps_basic;
        send_avdtp_cmd(u, all ? AVDTP_GET_ALL_CAPABILITIES : AVDTP_GET_CAPABILITIES, p, 1u);
        return BTC_SWITCH_PENDING;
    }
    u->sw.asked = true;
    return sw_go(u);
}

static void sw_ask_next(btc_upper_t *u)
{
    u->sw.idx++;
    const uint8_t r = sw_ask(u);
    if (r != BTC_SWITCH_PENDING) {
        sw_finish(u, r);
    }
}

/* The codec of end point `idx` of sep_list, from its capabilities: told to the host, the AAC-LC ones kept. */
static void sw_note_caps(btc_upper_t *u, uint8_t idx, const uint8_t *caps, uint16_t n)
{
    if (local_is_sink(u) || (u->sw.noted & (1u << idx)) != 0u) {
        return;
    }
    const uint8_t  seid  = u->sep_list[idx];
    const uint8_t *aac   = nullptr;
    bool           delay = false;
    u->sw.noted |= 1u << idx;
    u->sw.asked = u->sw.noted == (uint32_t)((1ull << u->sep_count) - 1u);
    for (uint16_t i = 0u; i + 2u <= n;) {
        const uint8_t cat = caps[i], len = caps[i + 1u];
        if ((uint32_t)i + 2u + len > n) {
            break;
        }
        if (cat == AVDTP_CAT_DELAY_REPORTING) {
            delay = true;
        } else if (cat == AVDTP_CAT_MEDIA_CODEC && len >= 2u && (caps[i + 2u] >> 4) == 0x00u /* audio */) {
            const uint8_t *ie     = &caps[i + 4u];
            const uint8_t  ie_len = (uint8_t)(len - 2u);
            if (u->ops.on_peer_codec) {
                u->ops.on_peer_codec(u->ops.ctx, seid, caps[i + 3u], ie, ie_len);
            }
            if (caps[i + 3u] == BTC_CODEC_AAC && ie_len >= BTC_AAC_IE_LEN &&
                (ie[0] & (BTC_AAC_OBJ_MPEG2_LC | BTC_AAC_OBJ_MPEG4_LC)) != 0u) {
                aac = ie;
            }
        }
        i = (uint16_t)(i + 2u + len);
    }
    if (!aac || u->sw.aac_n == BTC_AAC_SEPS) {
        return;
    }
    auto &e = u->sw.aac[u->sw.aac_n++];
    e.seid  = seid;
    e.delay = delay;
    memcpy(e.caps, aac, BTC_AAC_IE_LEN);
    if (u->sw.seid == 0u) {
        u->sw.seid  = seid;
        u->sw.delay = delay;
        memcpy(u->sw.caps, aac, BTC_AAC_IE_LEN);
    }
}

/* An answer to a command of the change. True when it is dealt with here. */
static bool sw_accepted(btc_upper_t *u, uint8_t sig, const uint8_t *body, uint16_t blen)
{
    if (u->sw.step == SW_LIST && sig == AVDTP_DISCOVER) {
        avdtp_list_seps(u, body, blen, true);
        u->sep_probe_idx = u->sep_count;
        const uint8_t r  = sw_ask(u);
        if (r != BTC_SWITCH_PENDING) {
            sw_finish(u, r);
        }
        return true;
    }
    if (u->sw.step == SW_ASK && (sig == AVDTP_GET_CAPABILITIES || sig == AVDTP_GET_ALL_CAPABILITIES)) {
        sw_note_caps(u, u->sw.idx, body, blen);
        sw_ask_next(u);
        return true;
    }
    if (u->sw.step == SW_CONFIGURE && sig == AVDTP_SET_CONFIGURATION && u->sw.codec == BTC_CODEC_AAC &&
        u->sep_state == BTC_SEP_IDLE) {
        set_sep_state(u, BTC_SEP_CONFIGURED);
        memset(&u->cfg, 0, sizeof(u->cfg));
        u->cfg.remote_seid     = u->sw.seid;
        u->cfg.delay_reporting = u->sw.delay && u->delay_reporting;
        u->cfg.codec           = BTC_CODEC_AAC;
        memcpy(u->cfg.aac_ie, u->sw.ie, BTC_AAC_IE_LEN);
        stream_config_changed(u);
        const uint8_t op[1] = { (uint8_t)(u->sw.seid << 2) };
        send_avdtp_cmd(u, AVDTP_OPEN, op, 1u);
        return true;
    }
    return false;
}

/* A command of the change refused, or not answered in time. */
static bool sw_rejected(btc_upper_t *u, uint8_t sig, uint8_t err)
{
    switch (u->sw.step) {
    case SW_LIST:
        if (sig != AVDTP_DISCOVER) {
            return false;
        }
        sw_finish(u, BTC_SWITCH_REFUSED); /* nothing is known of AAC, and the stream stays */
        return true;
    case SW_ASK:
        if (sig != AVDTP_GET_CAPABILITIES && sig != AVDTP_GET_ALL_CAPABILITIES) {
            return false;
        }
        if (sig == AVDTP_GET_ALL_CAPABILITIES && !u->caps_basic && err != BTC_AVDTP_ERR_TIMEOUT) {
            u->caps_basic = true; /* a peer before AVDTP 1.3: the same end point again */
            (void)sw_ask(u);
        } else {
            sw_ask_next(u);
        }
        return true;
    case SW_SUSPEND:
        if (sig != AVDTP_SUSPEND) {
            return false;
        }
        sw_close(u); /* CLOSE is allowed while streaming too */
        return true;
    case SW_CLOSE:
        if (sig != AVDTP_CLOSE) {
            return false;
        }
        sw_finish(u, BTC_SWITCH_FAILED); /* the old stream stays */
        return true;
    case SW_CONFIGURE:
        if (sig == AVDTP_SET_CONFIGURATION && u->sep_state != BTC_SEP_IDLE) {
            return true; /* the sink configured our end point meanwhile, and goes on with it */
        }
        if (sig == AVDTP_SET_CONFIGURATION && u->sw.codec == BTC_CODEC_AAC) {
            u->sw.codec   = BTC_CODEC_SBC;
            u->sw.refused = true;
            sw_configure(u);
            return true;
        }
        if (sig != AVDTP_SET_CONFIGURATION && sig != AVDTP_OPEN) {
            return false;
        }
        sw_finish(u, BTC_SWITCH_FAILED);
        return true;
    default:
        return false;
    }
}

static void sw_on_suspended(btc_upper_t *u)
{
    if (u->sw.step == SW_SUSPEND) {
        sw_close(u);
    }
}

/* The stream has ended: closed for the change, or by the sink. */
static void sw_on_idle(btc_upper_t *u)
{
    switch (u->sw.step) {
    case SW_SUSPEND:
    case SW_CLOSE:
        sw_configure(u);
        break;
    case SW_CONFIGURE:
        sw_finish(u, BTC_SWITCH_FAILED);
        break;
    case SW_RESTORE:
        u->sw.step = SW_NONE;
        avdtp_begin_setup(u);
        break;
    default:
        break;
    }
}

/* The sink configured our SBC end point while the change was under way: that stream is the one there will be. */
static void sw_on_peer_config(btc_upper_t *u)
{
    if (u->sw.step == SW_SUSPEND || u->sw.step == SW_CLOSE || u->sw.step == SW_CONFIGURE) {
        u->sw.refused = u->sw.refused || u->sw.codec == BTC_CODEC_AAC;
        u->sw.codec   = BTC_CODEC_SBC;
        u->sw.step    = SW_CONFIGURE;
    } else if (u->sw.step == SW_RESTORE) {
        u->sw.step = SW_NONE;
    }
}

/* A media channel too short for AAC (btc_aac_mtu_ok; its MTU is known only when it is open): the stream is closed
 * again and comes back as SBC. */
static bool sw_mtu_too_short(btc_upper_t *u, uint16_t media_mtu)
{
    if (!stream_is_aac(u) || media_mtu == 0u || btc_aac_mtu_ok(media_mtu)) {
        return false;
    }
    u->sw.codec   = BTC_CODEC_SBC;
    u->sw.refused = true;
    sw_close(u);
    return true;
}

static void sw_on_media_open(btc_upper_t *u)
{
    if (u->sw.step == SW_CONFIGURE) {
        sw_finish(u, u->sw.refused ? BTC_SWITCH_REFUSED : BTC_SWITCH_OK);
    }
}

static void sw_on_tick(btc_upper_t *u)
{
    if (u->sw.step == SW_NONE || ++u->sw.ticks < BTC_SWITCH_TICKS) {
        return;
    }
    if (u->sw.step == SW_RESTORE) {
        u->sw.step = SW_NONE;
    } else {
        sw_finish(u, BTC_SWITCH_FAILED);
    }
}
#endif /* SOFTBR_WITH_AAC */

static void avdtp_message(btc_upper_t *u, btc_l2cap_chan_t *c, uint8_t hdr, uint8_t sig, const uint8_t *b, uint16_t n)
{
    const uint8_t msg_type = (uint8_t)(hdr & 0x03u);
    if (msg_type == AVDTP_MSG_COMMAND) {
        avdtp_acp(u, c, (uint8_t)(hdr >> 4), sig, b, n);
        return;
    }
    if (sig != u->cmd_sig) {
        return; /* an answer to no command of ours that waits: late, or a mistake of the peer */
    }
    u->cmd_sig = 0u;
    if (msg_type == AVDTP_MSG_RESPONSE_ACCEPT) {
        avdtp_int_accepted(u, sig, b, n);
    } else {
        uint8_t err = BTC_AVDTP_ERR_GENERAL_REJECT;
        if (msg_type == AVDTP_MSG_RESPONSE_REJECT) {
            const uint16_t at = (sig == AVDTP_SET_CONFIGURATION || sig == AVDTP_RECONFIGURE || sig == AVDTP_START ||
                                 sig == AVDTP_SUSPEND) ? 1u : 0u;
            err = n > at ? b[at] : BTC_AVDTP_ERR_BAD_LENGTH;
        }
        avdtp_int_rejected(u, sig, err);
    }
    avdtp_cmd_next(u);
}

static void frag_add(btc_upper_t *u, const uint8_t *p, uint16_t n)
{
    if (u->frag_len == 0xFFFFu) {
        return;
    }
    if ((uint32_t)u->frag_len + n > sizeof(u->frag)) {
        u->frag_len = 0xFFFFu; /* too long: dropped when it ends */
        return;
    }
    memcpy(&u->frag[u->frag_len], p, n);
    u->frag_len = (uint16_t)(u->frag_len + n);
}

static void handle_avdtp_sig_pdu(btc_upper_t *u, btc_l2cap_chan_t *c, const uint8_t *p, uint16_t len)
{
    if (len < 1u) {
        return;
    }
    const uint8_t pkt_type = (uint8_t)((p[0] >> 2) & 0x03u);
    if (pkt_type == 0u) {
        if (len >= 2u) {
            avdtp_message(u, c, p[0], (uint8_t)(p[1] & 0x3Fu), &p[2], (uint16_t)(len - 2u));
        }
        return;
    }
    if (pkt_type == 1u) {
        /* Start: the number of packets of the message, then the signal. */
        if (len < 3u || p[1] < 2u) {
            u->frag_left = 0u;
            return;
        }
        u->frag_hdr  = p[0];
        u->frag_sig  = (uint8_t)(p[2] & 0x3Fu);
        u->frag_left = (uint8_t)(p[1] - 1u);
        u->frag_len  = 0u;
        frag_add(u, &p[3], (uint16_t)(len - 3u));
        return;
    }
    /* Continue or end: of the message being put together, with its label and message type. */
    if (u->frag_left == 0u || ((p[0] ^ u->frag_hdr) & 0xF3u) != 0u) {
        u->frag_left = 0u;
        return;
    }
    frag_add(u, &p[1], (uint16_t)(len - 1u));
    u->frag_left--;
    if (pkt_type == 2u) {
        return; /* a continue packet too many leaves frag_left at 0, and the end packet is dropped */
    }
    if (u->frag_left != 0u) {
        u->frag_left = 0u; /* fewer packets than the start packet said */
        return;
    }
    if (u->frag_len == 0xFFFFu) {
        if ((u->frag_hdr & 0x03u) == AVDTP_MSG_COMMAND) {
            avdtp_reject(u, c, (uint8_t)(u->frag_hdr >> 4), u->frag_sig, BTC_AVDTP_ERR_BAD_LENGTH, 0u);
        }
        return;
    }
    avdtp_message(u, c, u->frag_hdr, u->frag_sig, u->frag, u->frag_len);
}

} /* namespace */

extern "C" void btc_upper_init(btc_upper_t *u, const btc_upper_ops_t *ops, uint8_t preferred_bitpool, bool prefer_44k1)
{
    if (!u) {
        return;
    }
    memset(u, 0, sizeof(*u));
    if (ops) {
        u->ops = *ops;
    }
    /* The same range as the stream's start (btc_host.cpp); the speaker's own range applies on top. */
    u->preferred_bitpool = (preferred_bitpool >= 10u && preferred_bitpool <= 53u) ? preferred_bitpool : 35u;
    u->prefer_44k1       = prefer_44k1;
    u->rtp_ssrc          = 0x43594252u;
    u->current_vol_7bit  = 0x64u;
    /* Local change: the settings of the roles (btc_upper_set_role and the setters below). */
    u->role              = BTC_UPPER_SOURCE;
    u->sink_bitpool_max  = 53u;
    u->ct_battery        = 0xFFu;
    u->sink_delay        = 1500u; /* 150 ms until the sink's owner says otherwise */
}

extern "C" void btc_upper_reset(btc_upper_t *u)
{
    if (!u) {
        return;
    }
    btc_upper_ops_t saved_ops = u->ops;
    uint8_t bp = u->preferred_bitpool;
    bool p44   = u->prefer_44k1;
    uint8_t v7 = u->current_vol_7bit;
    /* Local change: the settings of the roles are kept too. */
    const uint8_t  role = u->role, sink_bp = u->sink_bitpool_max;
    const bool     scms = u->offer_scms_t, delay = u->delay_reporting;
    const uint16_t sink_delay = u->sink_delay;
    const uint16_t voice = voice_recs(u);
    const bool     only = u->voice_only;
    const uint8_t  battery = u->ct_battery;
#if SOFTBR_WITH_BROWSING
    btc_browse_closed(u); /* a request without an answer yet gets one */
#endif
#if SOFTBR_WITH_COVER_ART
    btc_cover_stop(u); /* and a picture that has begun its end */
    btc_cover_closed(u);
#endif
    /* Everything but the trace, which is read after the link has ended and is the struct's tail. prefer_32k is the
     * caller's to set again (btc_upper_set_prefer_32k). */
    memset(u, 0, offsetof(btc_upper_t, trace));
    u->ops               = saved_ops;
    u->preferred_bitpool = bp;
    u->prefer_44k1       = p44;
    u->rtp_ssrc          = 0x43594252u;
    u->current_vol_7bit  = v7;
    u->role              = role;
    u->sink_bitpool_max  = sink_bp;
    u->offer_scms_t      = scms;
    u->delay_reporting   = delay;
    u->sink_delay        = sink_delay;
    u->voice_recs        = voice;
    u->voice_only        = only;
    u->ct_battery        = battery;
}

extern "C" void btc_upper_set_prefer_32k(btc_upper_t *u, bool on)
{
    if (u) {
        u->prefer_32k = on;
    }
}

extern "C" void btc_upper_trace_clear(btc_upper_t *u)
{
    if (!u) {
        return;
    }
    memset(u->trace, 0, sizeof(u->trace));
    u->trace_n    = 0u;
    u->trace_tick = 0u;
}

static void volume_out(btc_upper_t *u);
static bool avctp_ready(btc_upper_t *u);

extern "C" void btc_upper_on_tick(btc_upper_t *u)
{
    if (!u) {
        return;
    }
    if (u->trace_tick < 0xFFu) {
        u->trace_tick++;
    }
    if (u->audio_retry_in != 0u && --u->audio_retry_in == 0u && !find_chan_by_role(u, BTC_CHAN_ROLE_AVDTP_SIG)) {
        open_outgoing_chan(u, BTC_L2CAP_PSM_AVDTP, BTC_CHAN_ROLE_AVDTP_SIG);
    }
    /* Local change: an AVDTP command without an answer in time is given up; an acceptor whose peer did not set up the
     * stream, or open AVRCP, does so itself. */
    if (kA2dp && u->cmd_sig != 0u && u->cmd_ticks != 0u && --u->cmd_ticks == 0u) {
        const uint8_t sig = u->cmd_sig;
        u->cmd_sig = 0u;
        avdtp_result(u, sig, BTC_AVDTP_ERR_TIMEOUT);
        (void)sw_rejected(u, sig, BTC_AVDTP_ERR_TIMEOUT);
    }
    sw_on_tick(u);
    if (kA2dp) {
        avdtp_cmd_next(u);
    }
    if (kAvrcp && u->vol_due && psm_allowed(u, BTC_L2CAP_PSM_AVCTP)) {
        volume_out(u);
    }
    if (kA2dp && u->acp_wait != 0u && --u->acp_wait == 0u && u->sep_state == BTC_SEP_IDLE && u->cmd_sig == 0u &&
        avdtp_sig_chan(u)) {
        avdtp_begin_setup(u);
    }
    if (kAvrcp && u->avrcp_wait != 0u && --u->avrcp_wait == 0u && !find_chan_by_role(u, BTC_CHAN_ROLE_AVCTP)) {
        u->avrcp_opened_once = true;
        open_outgoing_chan(u, BTC_L2CAP_PSM_AVCTP, BTC_CHAN_ROLE_AVCTP);
    }
    if (kAvrcp && avctp_ready(u)) {
        btc_avrcp_tick(u);
    }
#if SOFTBR_WITH_BROWSING
    if (!btc_browse_tick(u)) {
        ertm_end(u, find_chan_by_role(u, BTC_CHAN_ROLE_BROWSE));
    }
#endif
#if SOFTBR_WITH_COVER_ART
    if (!btc_cover_tick(u)) {
        ertm_end(u, find_chan_by_role(u, BTC_CHAN_ROLE_SDP_COVER));
        ertm_end(u, find_chan_by_role(u, BTC_CHAN_ROLE_COVER));
        btc_cover_closed(u); /* also without either: they could not be opened */
    }
#endif
}

#if SOFTBR_WITH_ERTM
bool btc_upper_ertm_send(void *ctx, const uint8_t *pdu, uint16_t len)
{
    btc_upper_t *u = static_cast<btc_upper_t *>(ctx);
    /* Not while encryption is off for a moment (link_paused): the ticks try again */
    return psm_allowed(u, BTC_L2CAP_PSM_AVCTP) && u->ops.send_l2cap_pdu && u->ops.send_l2cap_pdu(u->ops.ctx, pdu, len);
}

bool btc_upper_ertm_may_send(void *ctx)
{
    const btc_upper_t *u = static_cast<const btc_upper_t *>(ctx);
    return !u->ops.gap_may_send || u->ops.gap_may_send(u->ops.ctx);
}

void btc_upper_ertm_sent(void *ctx)
{
    const btc_upper_t *u = static_cast<const btc_upper_t *>(ctx);
    if (u->ops.gap_sent) {
        u->ops.gap_sent(u->ops.ctx);
    }
}
#endif

#if SOFTBR_WITH_COVER_ART
bool btc_upper_cover_lookup(btc_upper_t *u)
{
    const btc_l2cap_chan_t *c = find_chan_by_role(u, BTC_CHAN_ROLE_SDP_COVER);
    /* One question at a time: the other client's comes first */
    return avctp_ready(u) && !c && !find_chan_by_role(u, BTC_CHAN_ROLE_SDP_CLIENT) &&
           open_outgoing_chan(u, BTC_L2CAP_PSM_SDP, BTC_CHAN_ROLE_SDP_COVER) != nullptr;
}

bool btc_upper_cover_open(btc_upper_t *u, uint16_t psm)
{
    return avctp_ready(u) && !find_chan_by_role(u, BTC_CHAN_ROLE_COVER) &&
           open_outgoing_chan(u, psm, BTC_CHAN_ROLE_COVER) != nullptr;
}
#endif

#if SOFTBR_WITH_BROWSING
bool btc_upper_browse_ready(btc_upper_t *u)
{
    return avctp_ready(u);
}

bool btc_upper_browse_open(btc_upper_t *u)
{
    const btc_l2cap_chan_t *c = find_chan_by_role(u, BTC_CHAN_ROLE_BROWSE);
    return avctp_ready(u) && (!c || c->state != BTC_CHAN_WAIT_DISCONN_RSP) &&
           open_outgoing_chan(u, BTC_L2CAP_PSM_BROWSE, BTC_CHAN_ROLE_BROWSE) != nullptr;
}

bool btc_upper_browse_features(btc_upper_t *u)
{
    const uint8_t what[2] = { 0x02u, 0x00u }; /* the extended features */
    if (!avctp_ready(u)) {
        return false;
    }
    send_l2cap_sig(u, L2CAP_INFO_REQ, next_sig_ident(u), what, sizeof(what));
    return true;
}
#endif

extern "C" uint16_t btc_upper_audio_refusal(const btc_upper_t *u)
{
    return u ? u->audio_refusal : 0u;
}

extern "C" uint8_t btc_upper_trace_read(const btc_upper_t *u, btc_upper_rec_t *out, uint8_t max_out)
{
    if (!u || !out) {
        return 0u;
    }
    const uint16_t kept  = u->trace_n < BTC_UPPER_TRACE ? u->trace_n : (uint16_t)BTC_UPPER_TRACE;
    const uint16_t first = (uint16_t)(u->trace_n - kept);
    const uint8_t  n     = kept < max_out ? (uint8_t)kept : max_out;
    for (uint8_t i = 0; i < n; i++) {
        out[i] = u->trace[(first + i) % BTC_UPPER_TRACE];
    }
    return n;
}

extern "C" void btc_upper_start_initiator(btc_upper_t *u)
{
    if (!u) {
        return;
    }
    u->initiator = true; /* Local change: this side sets up the stream and opens AVRCP */
    if (!find_chan_by_role(u, BTC_CHAN_ROLE_AVDTP_SIG) && !find_chan_by_role(u, BTC_CHAN_ROLE_SDP_CLIENT)) {
        open_outgoing_chan(u, BTC_L2CAP_PSM_SDP, BTC_CHAN_ROLE_SDP_CLIENT);
    }
}

extern "C" void btc_upper_on_l2cap_pdu(btc_upper_t *u, const uint8_t *sdu, uint16_t sdu_len)
{
    if (!u || !sdu || sdu_len < 4u) {
        return;
    }
    uint16_t plen = rd_le16(&sdu[0]);
    uint16_t lcid = rd_le16(&sdu[2]);
    if (4u + plen > sdu_len) {
        trace_put(u, 2u, lcid, plen, &sdu[4], (uint16_t)(sdu_len - 4u));
        return;
    }
    const uint8_t *payload = &sdu[4];
    /* Local change: received media packets are left out of the trace, as sent ones are. */
    btc_l2cap_chan_t *c = (lcid == L2CAP_CID_SIGNALING) ? nullptr : find_chan_by_local_cid(u, lcid);
    if (!c || c->role != BTC_CHAN_ROLE_AVDTP_MEDIA) {
        trace_put(u, 1u, lcid, plen, payload, plen);
    }

    if (lcid == L2CAP_CID_SIGNALING) {
        handle_l2cap_signaling(u, payload, plen);
        return;
    }

    if (!c || c->state != BTC_CHAN_OPEN || !psm_allowed(u, c->psm)) {
        return; /* local change: nor on a channel opened before encryption went off */
    }

    switch (c->role) {
    case BTC_CHAN_ROLE_SDP_CLIENT:
    case BTC_CHAN_ROLE_SDP_SERVER:
        handle_sdp_pdu(u, c, payload, plen);
        break;
    case BTC_CHAN_ROLE_AVDTP_SIG:
        if (kA2dp) {
            handle_avdtp_sig_pdu(u, c, payload, plen);
        }
        break;
    case BTC_CHAN_ROLE_AVCTP:
        if (kAvrcp) {
            btc_avrcp_on_pdu(u, payload, plen); /* Local change: both roles' AVRCP */
        }
        break;
#if SOFTBR_WITH_BROWSING
    case BTC_CHAN_ROLE_BROWSE:
        if (!btc_browse_on_pdu(u, payload, plen)) {
            ertm_end(u, c);
        }
        break;
#endif
#if SOFTBR_WITH_COVER_ART
    case BTC_CHAN_ROLE_SDP_COVER:
        sdp_cover_answer(u, c, payload, plen);
        break;
    case BTC_CHAN_ROLE_COVER:
        if (!btc_cover_on_pdu(u, payload, plen)) {
            ertm_end(u, c);
        }
        break;
#endif
    case BTC_CHAN_ROLE_RFCOMM:
        if (SOFTBR_WITH_VOICE != 0 && u->ops.on_rfcomm_pdu) {
            u->ops.on_rfcomm_pdu(u->ops.ctx, payload, plen); /* Local change: voice */
        }
        break;
    case BTC_CHAN_ROLE_AVDTP_MEDIA:
        /* Local change: a sink's media packets, while the stream is started. */
        if (local_is_sink(u) && u->avdtp_streaming && u->ops.on_media_rx) {
            u->ops.on_media_rx(u->ops.ctx, payload, plen);
        }
        break;
    default:
        break;
    }
}

extern "C" bool btc_upper_request_start(btc_upper_t *u)
{
    if (!u) {
        return false;
    }
    u->start_requested = true;
#if SOFTBR_WITH_AAC
    if (u->sw.step >= SW_SUSPEND && u->avdtp_streaming) {
        return true; /* local change: the change of codec suspends it, and starts it again */
    }
#endif
    /* local change: also with our SUSPEND on its way, which only `avdtp_streaming` does not tell: stop and start at once
     * left the stream suspended */
    if (stream_will_run(u) || avdtp_cmd_withdraw(u, AVDTP_SUSPEND)) {
        return true;
    }
    btc_l2cap_chan_t *med = find_chan_by_role(u, BTC_CHAN_ROLE_AVDTP_MEDIA);
    if (u->avdtp_opened && med && med->state == BTC_CHAN_OPEN) {
        uint8_t p[1] = { (uint8_t)(u->chosen_acp_seid << 2) };
        send_avdtp_cmd(u, AVDTP_START, p, 1u);
        return true;
    }
    return false;
}

extern "C" bool btc_upper_request_suspend(btc_upper_t *u)
{
    if (!u) {
        return false;
    }
    u->start_requested = false;
    /* local change: also with our START on its way, whose answer would start it (a call that comes in just then) */
    if (!stream_will_run(u) || avdtp_cmd_withdraw(u, AVDTP_START)) {
        return true;
    }
    uint8_t p[1] = { (uint8_t)(u->chosen_acp_seid << 2) };
    send_avdtp_cmd(u, AVDTP_SUSPEND, p, 1u);
    return true;
}

extern "C" bool btc_upper_stream_wanted(const btc_upper_t *u)
{
    return u && (u->start_requested || stream_will_run(u));
}

extern "C" bool btc_upper_can_send_media(const btc_upper_t *u)
{
    if (!u || !u->avdtp_streaming) {
        return false;
    }
    const btc_l2cap_chan_t *med = find_chan_by_role_const(u, BTC_CHAN_ROLE_AVDTP_MEDIA);
    return med && med->state == BTC_CHAN_OPEN &&
           (psm_allowed(u, med->psm) || (u->ops.link_paused && u->ops.link_paused(u->ops.ctx)));
}

extern "C" bool btc_upper_send_media_packet(btc_upper_t *u, const uint8_t *sbc_frames, uint16_t sbc_bytes,
                                            uint8_t num_frames, uint16_t pcm_samples_per_frame)
{
    if (!u || !sbc_frames || sbc_bytes == 0u || num_frames == 0u || num_frames > 15u || local_is_sink(u)) {
        return false; /* Local change: not from a sink */
    }
    btc_l2cap_chan_t *med = find_chan_by_role(u, BTC_CHAN_ROLE_AVDTP_MEDIA);
    if (!med || med->state != BTC_CHAN_OPEN || !u->avdtp_streaming || !psm_allowed(u, med->psm)) {
        return false;
    }

    uint16_t plen = (uint16_t)(12u + 1u + sbc_bytes);
    if (plen > med->remote_mtu || plen > BTC_L2CAP_LOCAL_MTU) {
        return false;
    }

    uint8_t pkt[BTC_L2CAP_LOCAL_MTU];
    pkt[0] = 0x80u; /* RTP v2 */
    pkt[1] = 0x60u; /* PT = 96 */
    wr_be16(&pkt[2], u->rtp_seq);
    wr_be32(&pkt[4], u->rtp_timestamp);
    wr_be32(&pkt[8], u->rtp_ssrc);
    pkt[12] = (uint8_t)(num_frames & 0x0Fu); /* A2DP SBC Media Payload Header */
    memcpy(&pkt[13], sbc_frames, sbc_bytes);

    /* The numbers move on only with a packet that went out: one that found no room is offered again
     * (btc_media_queue.h) and must not look like several lost packets to the receiver. */
    if (!send_l2cap_untraced(u, med->remote_cid, pkt, plen)) {
        return false;
    }
    u->rtp_seq++;
    u->rtp_timestamp += (uint32_t)num_frames * (uint32_t)pcm_samples_per_frame;
    return true;
}

extern "C" void btc_upper_bitpool_range(const btc_upper_t *u, uint8_t *min_bitpool, uint8_t *max_bitpool)
{
    if (!u || !min_bitpool || !max_bitpool) {
        return;
    }
    *min_bitpool = u->negotiated_bitpool_min;
    *max_bitpool = u->negotiated_bitpool_max;
}

extern "C" void btc_upper_skip_media_packet(btc_upper_t *u, uint8_t num_frames, uint16_t pcm_samples_per_frame)
{
    if (!u) {
        return;
    }
    u->rtp_seq++;
    u->rtp_timestamp += (uint32_t)num_frames * (uint32_t)pcm_samples_per_frame;
}

extern "C" void btc_upper_set_volume(btc_upper_t *u, uint8_t vol_0_255)
{
    if (!u) {
        return;
    }
    uint8_t v7 = (uint8_t)(((uint16_t)vol_0_255 * 127u + 127u) / 255u);
    if (v7 > 0x7Fu) v7 = 0x7Fu;
    u->current_vol_7bit = v7;
    if (kAvrcp) {
        volume_out(u);
    }
}

/* Local change: btc_upper_set_volume's second half, also for a volume set while encryption was off. */
static void volume_out(btc_upper_t *u)
{
    btc_l2cap_chan_t *c = find_open_chan(u, BTC_CHAN_ROLE_AVCTP); /* Local change: the open one of two */
    u->vol_due = c != nullptr && !psm_allowed(u, c->psm);
    if (!c || u->vol_due) {
        return;
    }
    /* A controller that registered for the volume is told; a source also sets it on a speaker that follows it. */
    const bool told = btc_avrcp_volume_changed(u);
    const bool set  = local_is_sink(u) || btc_avrcp_set_absolute_volume(u);
    u->vol_due = !told || !set;
}

extern "C" bool btc_upper_peer_sets_volume(const btc_upper_t *u)
{
    return kAvrcp && u != nullptr && u->peer_abs_volume;
}

/* ==== Local change: the sink role and the rest of AVDTP and AVRCP ==== */

extern "C" bool btc_upper_is_media(const btc_upper_t *u, uint16_t remote_cid)
{
    const btc_l2cap_chan_t *m = kA2dp ? media_chan(u) : nullptr;
    return m != nullptr && m->remote_cid == remote_cid;
}

/* A frame longer than the peer takes, in AVCTP fragments. */
static __attribute__((noinline)) bool avctp_fragments(btc_upper_t *u, const btc_l2cap_chan_t *c, const uint8_t *p,
                                                      uint16_t len)
{
    uint8_t        f[512];
    const uint16_t first = (uint16_t)(c->remote_mtu - 4u); /* header, count and PID; then the header alone */
    const uint16_t each  = (uint16_t)(c->remote_mtu - 1u);
    if (len > sizeof(f)) {
        return false;
    }
    const uint16_t rest = (uint16_t)(len - 3u - first);
    f[0] = (uint8_t)((p[0] & 0xF3u) | 0x04u);
    f[1] = (uint8_t)(1u + (rest + each - 1u) / each);
    memcpy(&f[2], &p[1], 2u + first);
    if (!send_l2cap_frame(u, c->remote_cid, f, c->remote_mtu)) {
        return false;
    }
    for (uint16_t at = (uint16_t)(3u + first); at < len;) {
        const uint16_t n = (uint16_t)(len - at < each ? len - at : each);
        f[0] = (uint8_t)((p[0] & 0xF3u) | (at + n < len ? 0x08u : 0x0Cu));
        memcpy(&f[1], &p[at], n);
        if (!send_l2cap_frame(u, c->remote_cid, f, (uint16_t)(1u + n))) {
            return false;
        }
        at = (uint16_t)(at + n);
    }
    return true;
}

bool btc_upper_avctp_send(btc_upper_t *u, const uint8_t *p, uint16_t len)
{
    const btc_l2cap_chan_t *c = find_open_chan(u, BTC_CHAN_ROLE_AVCTP);
    if (c == nullptr || !psm_allowed(u, c->psm)) {
        return false;
    }
    return len <= c->remote_mtu ? send_l2cap_frame(u, c->remote_cid, p, len) : avctp_fragments(u, c, p, len);
}

/* The AVCTP channel can carry something now. */
static bool avctp_ready(btc_upper_t *u)
{
    const btc_l2cap_chan_t *c = kAvrcp ? find_open_chan(u, BTC_CHAN_ROLE_AVCTP) : nullptr;
    return c != nullptr && psm_allowed(u, c->psm);
}

extern "C" void btc_upper_player_changed(btc_upper_t *u)
{
    if (u && avctp_ready(u)) {
        btc_avrcp_player_changed(u);
    }
}

extern "C" void btc_upper_set_role(btc_upper_t *u, btc_upper_role_t role)
{
    if (u) {
        u->role            = (uint8_t)role;
        u->delay_reporting = role == BTC_UPPER_SINK;
    }
}

extern "C" void btc_upper_set_sink_bitpool_max(btc_upper_t *u, uint8_t max_bitpool)
{
    if (u) {
        u->sink_bitpool_max = (max_bitpool >= 53u && max_bitpool <= 250u) ? max_bitpool : 53u;
    }
}

extern "C" void btc_upper_set_scms_t(btc_upper_t *u, bool on)
{
    if (u) {
        u->offer_scms_t = on;
    }
}

extern "C" void btc_upper_set_delay_reporting(btc_upper_t *u, bool on)
{
    if (u) {
        u->delay_reporting = on;
    }
}

extern "C" btc_sep_state_t btc_upper_sep_state(const btc_upper_t *u)
{
    return u ? (btc_sep_state_t)u->sep_state : BTC_SEP_IDLE;
}

extern "C" bool btc_upper_stream_config(const btc_upper_t *u, btc_stream_cfg_t *out)
{
    if (!u || !out || u->sep_state == BTC_SEP_IDLE) {
        return false;
    }
    *out = u->cfg;
    return true;
}

extern "C" uint16_t btc_upper_peer_delay(const btc_upper_t *u)
{
    return u ? u->peer_delay : 0u;
}

extern "C" bool btc_upper_setup_stream(btc_upper_t *u)
{
    if (!u || !avdtp_sig_chan(u) || u->sep_state != BTC_SEP_IDLE) {
        return false;
    }
    avdtp_begin_setup(u);
    return true;
}

/* A command to the remote end point of the stream, in the states given (bit n: btc_sep_state_t n). */
static bool request_cmd(btc_upper_t *u, uint8_t sig, unsigned states, const uint8_t *more, uint8_t more_len)
{
    if (!u || !avdtp_sig_chan(u) || !(states & (1u << u->sep_state)) || 1u + more_len > BTC_AVDTP_CMD_PARAMS) {
        return false;
    }
    uint8_t p[BTC_AVDTP_CMD_PARAMS];
    p[0] = (uint8_t)(u->cfg.remote_seid << 2);
    if (more_len > 0u) {
        memcpy(&p[1], more, more_len);
    }
    send_avdtp_cmd(u, sig, p, (uint16_t)(1u + more_len));
    return true;
}

#define ST(s) (1u << (s))

/* Closing or aborting the stream withdraws our request to start it (btc_upper_request_start), which would otherwise
 * start it again as soon as a media channel opens. */
extern "C" bool btc_upper_request_close(btc_upper_t *u)
{
    if (!request_cmd(u, AVDTP_CLOSE, ST(BTC_SEP_OPEN) | ST(BTC_SEP_STREAMING), nullptr, 0u)) {
        return false;
    }
    u->start_requested = false;
    return true;
}

extern "C" bool btc_upper_request_abort(btc_upper_t *u)
{
    if (!u || u->sep_state == BTC_SEP_IDLE) {
        return false;
    }
    const btc_l2cap_chan_t *c = avdtp_sig_chan(u);
    if (!c) {
        return false;
    }
    /* Ahead of whatever waits: the waiting command's answer, if it comes, is no longer looked for. */
    const uint8_t p[1] = { (uint8_t)(u->cfg.remote_seid << 2) };
    u->cmd_sig         = 0u;
    u->cmd_n           = 0u;
    u->cmd_held        = false;
    u->start_requested = false;
    send_avdtp_cmd(u, AVDTP_ABORT, p, 1u);
    return true;
}

extern "C" bool btc_upper_request_reconfigure(btc_upper_t *u, const uint8_t codec_ie[4])
{
    if (!u || !codec_ie || stream_is_aac(u) || check_sbc(u, codec_ie) != 0u) {
        return false;
    }
    uint8_t caps[8];
    put_codec(caps, codec_ie);
    if (!request_cmd(u, AVDTP_RECONFIGURE, ST(BTC_SEP_OPEN), caps, sizeof(caps))) {
        return false;
    }
    memcpy(u->cfg_next, codec_ie, 4u);
    return true;
}

extern "C" bool btc_upper_request_get_configuration(btc_upper_t *u)
{
    return request_cmd(u, AVDTP_GET_CONFIGURATION,
                       ST(BTC_SEP_CONFIGURED) | ST(BTC_SEP_OPEN) | ST(BTC_SEP_STREAMING), nullptr, 0u);
}

extern "C" bool btc_upper_request_security_control(btc_upper_t *u, const uint8_t *data, uint8_t len)
{
    return (data != nullptr || len == 0u) &&
           request_cmd(u, AVDTP_SECURITY_CONTROL, ST(BTC_SEP_CONFIGURED) | ST(BTC_SEP_OPEN) | ST(BTC_SEP_STREAMING),
                       data, len);
}

extern "C" bool btc_upper_send_delay_report(btc_upper_t *u, uint16_t delay_100us)
{
    if (!u || !local_is_sink(u)) {
        return false;
    }
    u->sink_delay = delay_100us;
    const uint8_t d[2] = { (uint8_t)(delay_100us >> 8), (uint8_t)delay_100us };
    return u->cfg.delay_reporting &&
           request_cmd(u, AVDTP_DELAYREPORT, ST(BTC_SEP_CONFIGURED) | ST(BTC_SEP_OPEN) | ST(BTC_SEP_STREAMING), d, 2u);
}

/* ==== Local change: voice (HFP and HSP over RFCOMM) ==== */

extern "C" void btc_upper_set_voice(btc_upper_t *u, uint16_t records, bool only)
{
    if (u) {
        u->voice_recs = records;
        u->voice_only = only && records != 0u;
    }
}

extern "C" bool btc_upper_sdp_query(btc_upper_t *u, uint16_t uuid)
{
    if (!u || uuid == 0u || voice_asks(u) != 0u) {
        return false;
    }
#if SOFTBR_WITH_COVER_ART
    if (find_chan_by_role(u, BTC_CHAN_ROLE_SDP_COVER)) {
        return false; /* the cover art's question first: some peers take one SDP channel only (btc_upper_cover_lookup) */
    }
#endif
    btc_l2cap_chan_t *c = find_chan_by_role(u, BTC_CHAN_ROLE_SDP_CLIENT);
    if (c) {
        if (c->state != BTC_CHAN_OPEN || !u->sdp_voice) { /* not yet, or the question of the music's side */
            return false;
        }
        u->sdp_uuid = uuid; /* asked from the answer to the last question: the same channel */
        sdp_voice_query(u, c, nullptr, 0u);
        return true;
    }
    u->sdp_uuid    = uuid;
    u->sdp_ans_len = 0u;
    if (!open_outgoing_chan(u, BTC_L2CAP_PSM_SDP, BTC_CHAN_ROLE_SDP_CLIENT)) {
        u->sdp_uuid = 0u;
        return false;
    }
    u->sdp_voice = true;
    return true;
}

extern "C" bool btc_upper_rfcomm_open(btc_upper_t *u)
{
    if (!u || voice_recs(u) == 0u || find_chan_by_role(u, BTC_CHAN_ROLE_RFCOMM)) {
        return false;
    }
    return open_outgoing_chan(u, BTC_L2CAP_PSM_RFCOMM, BTC_CHAN_ROLE_RFCOMM) != nullptr;
}

extern "C" bool btc_upper_rfcomm_send(btc_upper_t *u, const uint8_t *p, uint16_t len)
{
    const btc_l2cap_chan_t *c = u ? find_open_chan(u, BTC_CHAN_ROLE_RFCOMM) : nullptr;
    return c != nullptr && len <= c->remote_mtu && psm_allowed(u, c->psm) && send_l2cap_frame(u, c->remote_cid, p, len);
}

extern "C" bool btc_upper_echo(btc_upper_t *u, uint8_t len)
{
    if (!u || len > 120u) {
        return false;
    }
    uint8_t d[120];
    for (uint8_t i = 0; i < len; i++) {
        d[i] = (uint8_t)(i * 7u + u->echo_tx);
    }
    u->echo_tx++;
    send_l2cap_sig(u, L2CAP_ECHO_REQ, next_sig_ident(u), d, len);
    return true;
}

extern "C" void btc_upper_rfcomm_close(btc_upper_t *u)
{
    btc_l2cap_chan_t *c = u ? find_chan_by_role(u, BTC_CHAN_ROLE_RFCOMM) : nullptr;
    if (c) {
        close_chan(u, c);
    }
}

#if SOFTBR_WITH_AAC
/* ==== Local change: AAC pass-through (btc_aac.h) ==== */

extern "C" uint8_t btc_upper_request_codec(btc_upper_t *u, uint8_t codec, uint32_t sample_rate, uint8_t channels,
                                           uint32_t peak_bitrate)
{
    if (!u || local_is_sink(u) || u->sw.step != SW_NONE || !avdtp_sig_chan(u) ||
        (u->sep_state != BTC_SEP_OPEN && u->sep_state != BTC_SEP_STREAMING) ||
        (codec != BTC_CODEC_SBC && codec != BTC_CODEC_AAC)) {
        return BTC_SWITCH_FAILED;
    }
    u->sw.codec    = codec;
    u->sw.rate     = sample_rate;
    u->sw.channels = channels;
    u->sw.bitrate  = peak_bitrate;
    u->sw.refused  = false;
    u->sw.ticks    = 0u;
    if (!stream_is_aac(u)) {
        u->sw.sbc_seid  = u->cfg.remote_seid;
        u->sw.sbc_delay = u->cfg.delay_reporting;
        memcpy(u->sw.sbc_ie, u->cfg.codec_ie, 4u);
    }
    uint8_t r;
    if (codec == BTC_CODEC_SBC || u->sw.asked) {
        r = sw_go(u);
    } else if (u->sep_count != 0u) {
        u->sw.idx = 0u;
        r = sw_ask(u);
    } else {
        u->sw.idx  = 0u;
        u->sw.step = SW_LIST;
        send_avdtp_cmd(u, AVDTP_DISCOVER, nullptr, 0u);
        r = BTC_SWITCH_PENDING;
    }
    if (r != BTC_SWITCH_PENDING) {
        u->sw.step = SW_NONE;
    }
    return r;
}

extern "C" bool btc_upper_aac_caps(const btc_upper_t *u, uint8_t caps[BTC_AAC_IE_LEN], bool *asked)
{
    if (asked) {
        *asked = u && u->sw.asked;
    }
    if (!u || u->sw.seid == 0u) {
        return false;
    }
    if (caps) {
        memcpy(caps, u->sw.caps, BTC_AAC_IE_LEN);
    }
    return true;
}

extern "C" bool btc_upper_send_rtp(btc_upper_t *u, const uint8_t *pkt, uint16_t len)
{
    if (!u || !pkt || len <= BTC_AAC_RTP_HDR || !stream_is_aac(u)) {
        return false;
    }
    const btc_l2cap_chan_t *med = find_chan_by_role(u, BTC_CHAN_ROLE_AVDTP_MEDIA);
    if (!med || med->state != BTC_CHAN_OPEN || !u->avdtp_streaming || !psm_allowed(u, med->psm) ||
        len > med->remote_mtu || len > BTC_L2CAP_LOCAL_MTU) {
        return false;
    }
    return send_l2cap_untraced(u, med->remote_cid, pkt, len);
}
#endif /* SOFTBR_WITH_AAC */
