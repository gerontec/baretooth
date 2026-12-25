/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AVRCP of an A2DP source and sink (see btc_avrcp.h).
 */
#include "btc_avrcp.h"

#include <stdio.h>
#include <string.h>

namespace {

enum : uint8_t {
    CTYPE_CONTROL       = 0x00u,
    CTYPE_STATUS        = 0x01u,
    CTYPE_NOTIFY        = 0x03u,
    RSP_NOT_IMPLEMENTED = 0x08u,
    RSP_ACCEPTED        = 0x09u,
    RSP_REJECTED        = 0x0Au,
    RSP_STABLE          = 0x0Cu,
    RSP_CHANGED         = 0x0Du,
    RSP_INTERIM         = 0x0Fu,

    SUBUNIT_PANEL = 0x48u, /* panel, ID 0 */

    OP_VENDOR       = 0x00u,
    OP_UNIT_INFO    = 0x30u,
    OP_SUBUNIT_INFO = 0x31u,
    OP_PASSTHROUGH  = 0x7Cu,

    PDU_GET_CAPABILITIES       = 0x10u,
    PDU_LIST_MODES             = 0x11u, /* ListPlayerApplicationSettingAttributes, and so on */
    PDU_LIST_MODE_VALUES       = 0x12u,
    PDU_GET_MODES              = 0x13u,
    PDU_SET_MODES              = 0x14u,
    PDU_MODE_TEXTS             = 0x15u, /* GetPlayerApplicationSettingAttributeText, and the same of the values */
    PDU_MODE_VALUE_TEXTS       = 0x16u,
    PDU_INFORM_CHARSET         = 0x17u,
    PDU_INFORM_BATTERY         = 0x18u,
    PDU_GET_ELEMENT_ATTRIBUTES = 0x20u,
    PDU_GET_PLAY_STATUS        = 0x30u,
    PDU_REGISTER_NOTIFICATION  = 0x31u,
    PDU_REQUEST_CONTINUING     = 0x40u,
    PDU_ABORT_CONTINUING       = 0x41u,
    PDU_SET_ABSOLUTE_VOLUME    = 0x50u,
    PDU_SET_ADDRESSED_PLAYER   = 0x60u,
    PDU_PLAY_ITEM              = 0x74u,
    PDU_ADD_TO_NOW_PLAYING     = 0x90u,

    CAP_COMPANY_ID = 0x02u,
    CAP_EVENTS     = 0x03u,

    EVT_PLAYBACK_STATUS = 0x01u,
    EVT_TRACK_CHANGED   = 0x02u,
    EVT_TRACK_END       = 0x03u,
    EVT_TRACK_START     = 0x04u,
    EVT_PLAYBACK_POS    = 0x05u,
    EVT_BATTERY         = 0x06u,
    EVT_MODES           = 0x08u,
    EVT_NOW_PLAYING     = 0x09u, /* the list that plays, the players, the one in charge, the library: with browsing */
    EVT_PLAYERS         = 0x0Au,
    EVT_PLAYER          = 0x0Bu,
    EVT_UIDS            = 0x0Cu,
    EVT_VOLUME_CHANGED  = 0x0Du,

    ERR_INVALID_COMMAND   = 0x00u,
    ERR_INVALID_PARAMETER = 0x01u,
    ERR_PLAYER_CHANGED    = 0x16u, /* another player is in charge: all registrations end */

    PLAY_PLAYING = 0x01u,
    PLAY_PAUSED  = 0x02u,
};

/* The controller's questions (ct_want). */
constexpr uint8_t kAskCaps = 0x01u, kAskTrack = 0x02u, kAskStatus = 0x04u, kAskBattery = 0x08u, kAskNone = 0u;

constexpr uint32_t kNoPosition = 0xFFFFFFFFu;
constexpr uint16_t kUtf8       = 0x006Au;
/* Title, artist, album, number, tracks, genre, playing time; the picture's handle */
constexpr uint8_t  kAttrs      = SOFTBR_WITH_COVER_ART ? 8u : 7u;
#if SOFTBR_WITH_COVER_ART
constexpr uint8_t  ATTR_COVER  = 8u;
#endif
constexpr uint8_t  kHeldTicks  = 4u;  /* a held key not pressed again for 2 s is released */
constexpr uint8_t  kAnswerTicks = 4u; /* two seconds for an answer, and how often a question is asked again */
constexpr uint8_t  kAnswerTries = 5u;
constexpr uint8_t  kUnsent      = 0xFFu; /* ct_wait: a question found our own queue full */
constexpr uint8_t  kPartsMax   = 32u; /* parts of one answer we ask for */
constexpr uint16_t kHead       = 13u; /* AVCTP header to parameter length of a VENDOR DEPENDENT frame */
constexpr uint16_t kFrameMax   = kHead + 1u + 8u * kAttrs + 3u * (BTC_TRACK_TEXT - 1u) + BTC_TRACK_GENRE - 1u + 3u * 10u +
                                  (kAttrs - 7u) * 7u;
static_assert(kFrameMax <= 512u, "the track's attributes fit one frame");

constexpr bool kTrackInfo = SOFTBR_WITH_TRACK_INFO != 0;
constexpr bool kBrowsing  = SOFTBR_WITH_BROWSING != 0;

constexpr uint16_t bit(uint8_t event) { return (uint16_t)(1u << event); }

/* The events the controller follows: a sink the player's, a source the volume. */
constexpr uint16_t kSinkFollows = (uint16_t)(bit(EVT_PLAYBACK_STATUS) |
    (kTrackInfo ? bit(EVT_TRACK_CHANGED) | bit(EVT_PLAYBACK_POS) | bit(EVT_BATTERY) | bit(EVT_MODES) : 0u) |
    (kBrowsing ? bit(EVT_NOW_PLAYING) | bit(EVT_PLAYER) | bit(EVT_UIDS) : 0u));
constexpr uint16_t kSourceFollows = bit(EVT_VOLUME_CHANGED);

/* PASS THROUGH operation IDs of the keys, by bt_classic_media_cmd_t. */
const uint8_t kKeyOp[] = { 0x00u, 0x44u /* play */, 0x46u /* pause */, 0x45u /* stop */, 0x4Bu /* forward */,
                           0x4Cu /* backward */, 0x41u /* volume up */, 0x42u /* volume down */,
                           0x49u /* fast forward */, 0x48u /* rewind */, 0x43u /* mute */ };

inline __attribute__((always_inline)) bool is_sink(const btc_upper_t *u)
{
    return SOFTBR_WITH_SINK != 0 && (SOFTBR_WITH_SOURCE == 0 || u->role == BTC_UPPER_SINK);
}

bool key_is_held(uint32_t key)
{
    return key == BTC_MEDIA_CMD_FAST_FORWARD || key == BTC_MEDIA_CMD_REWIND;
}

uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)rd16(p) << 16) | rd16(&p[2]);
}

void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

void wr32(uint8_t *p, uint32_t v)
{
    wr16(p, (uint16_t)(v >> 16));
    wr16(&p[2], (uint16_t)v);
}

/* The labels in turn, but for those of the open registrations, which are answered much later. */
uint8_t next_label(btc_upper_t *u)
{
    uint8_t l;
    static_assert(sizeof(u->ct_label) < 16u, "some labels are free");
    do {
        l = (uint8_t)(u->avctp_tx_label & 0x0Fu);
        u->avctp_tx_label = (uint8_t)((l + 1u) & 0x0Fu);
    } while (memchr(u->ct_label, l, sizeof(u->ct_label)) != nullptr);
    return l;
}

void emit(btc_upper_t *u, btc_avrcp_event_id_t id, uint64_t value, uint32_t attr = 0u, const uint8_t *text = nullptr,
          uint16_t len = 0u, uint16_t charset = 0u)
{
    if (u->ops.on_avrcp_event) {
        const btc_avrcp_event_t ev = { id, attr, value, text, len, charset };
        u->ops.on_avrcp_event(u->ops.ctx, &ev);
    }
}

/* A VENDOR DEPENDENT frame of the Bluetooth SIG (company 0x001958) whose n parameters stand at f + kHead. */
bool send_params(btc_upper_t *u, uint8_t *f, uint8_t label, bool response, uint8_t ctype, uint8_t pdu, uint16_t n)
{
    f[0]  = (uint8_t)((label << 4) | (response ? 0x02u : 0x00u));
    f[1]  = 0x11u; /* PID: A/V Remote Control */
    f[2]  = 0x0Eu;
    f[3]  = ctype;
    f[4]  = SUBUNIT_PANEL;
    f[5]  = OP_VENDOR;
    f[6]  = 0x00u;
    f[7]  = 0x19u;
    f[8]  = 0x58u;
    f[9]  = pdu;
    f[10] = 0x00u; /* single packet */
    wr16(&f[11], n);
    return btc_upper_avctp_send(u, f, (uint16_t)(kHead + n));
}

constexpr uint16_t kVendorMax = 44u;
static_assert(9u + 4u * kAttrs <= kVendorMax, "the question for the track's attributes, the longest one");

bool send_vendor(btc_upper_t *u, uint8_t label, bool response, uint8_t ctype, uint8_t pdu, const uint8_t *params,
                 uint16_t n)
{
    uint8_t f[kHead + kVendorMax];
    if (n > kVendorMax) {
        return false;
    }
    if (n > 0u) {
        memcpy(&f[kHead], params, n);
    }
    return send_params(u, f, label, response, ctype, pdu, n);
}

void reject(btc_upper_t *u, uint8_t label, uint8_t pdu, uint8_t err)
{
    send_vendor(u, label, true, RSP_REJECTED, pdu, &err, 1u);
}

/* A response that repeats the command with another response code (UNIT INFO style frames, PASS THROUGH). */
void echo(btc_upper_t *u, uint8_t label, const uint8_t *p, uint16_t len, uint8_t rsp)
{
    uint8_t f[16];
    const uint16_t n = len > sizeof(f) ? (uint16_t)sizeof(f) : len;
    memcpy(f, p, n);
    f[0] = (uint8_t)((label << 4) | 0x02u);
    f[3] = rsp;
    btc_upper_avctp_send(u, f, n);
}

/* ==== Controller ==== */

/* The events to be registered for: ours that the target notifies. */
uint16_t ct_follows(const btc_upper_t *u)
{
    return (uint16_t)(u->avrcp_events & (is_sink(u) ? kSinkFollows : kSourceFollows));
}

/* Registered with the INTERIM answer; without one ct_tick asks again. */
void ct_register(btc_upper_t *u, uint8_t event)
{
    /* The playback interval (seconds) counts for the position only. */
    const uint8_t p[5] = { event, 0u, 0u, 0u, (uint8_t)(event == EVT_PLAYBACK_POS ? 1u : 0u) };
    u->avrcp_regs = (uint16_t)(u->avrcp_regs & ~bit(event));
    const uint8_t label = next_label(u);
    u->ct_label[event] = label;
    if (!send_vendor(u, label, false, CTYPE_NOTIFY, PDU_REGISTER_NOTIFICATION, p, sizeof(p))) {
        u->ct_wait = kUnsent;
    }
}

bool ct_get_track(btc_upper_t *u)
{
    /* Identifier 0: the track playing; attributes 1 (title) to 7 (playing time), and the picture's handle from a target
     * that knows it: one that has given us a channel for pictures. */
    uint8_t p[9u + kAttrs * 4u];
    uint8_t n = 7u;
    memset(p, 0, sizeof(p));
#if SOFTBR_WITH_COVER_ART
    n = btc_cover_wanted(u) ? ATTR_COVER : n;
#endif
    p[8] = n;
    for (uint8_t i = 0u; i < n; i++) {
        p[9u + 4u * i + 3u] = (uint8_t)(i + 1u);
    }
    u->ct_text.parts = 0u;
    return send_vendor(u, next_label(u), false, CTYPE_STATUS, PDU_GET_ELEMENT_ATTRIBUTES, p, (uint16_t)(9u + 4u * n));
}

/* The questions of `what` (kAsk...): true if all of them went out. Each stays in ct_want until it is answered. */
bool ct_ask(btc_upper_t *u, uint8_t what)
{
    bool ok = true;
    u->ct_want = (uint8_t)(u->ct_want | what);
    if (what & kAskCaps) {
        const uint8_t p[1] = { CAP_EVENTS };
        ok = send_vendor(u, next_label(u), false, CTYPE_STATUS, PDU_GET_CAPABILITIES, p, 1u);
    }
    if (kTrackInfo && (what & kAskTrack)) {
        ok = ct_get_track(u) && ok;
    }
    if (kTrackInfo && (what & kAskStatus)) {
        ok = send_vendor(u, next_label(u), false, CTYPE_STATUS, PDU_GET_PLAY_STATUS, nullptr, 0u) && ok;
    }
    if (kTrackInfo && (what & kAskBattery)) {
        ok = send_vendor(u, next_label(u), false, CTYPE_CONTROL, PDU_INFORM_BATTERY, &u->ct_battery, 1u) && ok;
    }
    if (!ok) {
        u->ct_wait = kUnsent;
    }
    return ok;
}

/* A frame that finds the queue full, on either side, is lost: what the target has not answered is asked again, now if
 * it was our queue, else after two seconds. After five times it is left at that, but for an event the target has
 * notified before. */
void ct_tick(btc_upper_t *u)
{
    uint16_t missing = (uint16_t)(ct_follows(u) & ~u->avrcp_regs);
    if (missing == 0u && u->ct_want == 0u) {
        u->ct_wait = u->ct_tries = 0u;
        return;
    }
    const bool unsent = u->ct_wait == kUnsent;
    if (!unsent && ++u->ct_wait < kAnswerTicks) {
        return;
    }
    u->ct_wait = 0u;
    if (!unsent && ++u->ct_tries > kAnswerTries) {
        missing         = (uint16_t)(missing & u->ct_seen);
        u->avrcp_events = (uint16_t)(u->avrcp_events & (~ct_follows(u) | u->avrcp_regs | missing));
        u->ct_want = u->ct_tries = 0u;
    }
    for (uint8_t ev = 1u; ev < 16u; ev++) {
        if (missing & bit(ev)) {
            ct_register(u, ev);
        }
    }
    ct_ask(u, (uint8_t)(u->ct_want | (u->ct_track_told ? kAskTrack : kAskNone)));
}

bool ct_press(btc_upper_t *u, uint8_t key, bool released)
{
    uint8_t f[8] = { (uint8_t)(next_label(u) << 4), 0x11u, 0x0Eu, CTYPE_CONTROL, SUBUNIT_PANEL, OP_PASSTHROUGH,
                     (uint8_t)(kKeyOp[key] | (released ? 0x80u : 0x00u)), 0x00u };
    return btc_upper_avctp_send(u, f, sizeof(f));
}

/* The next bytes of the attributes: an attribute or its text may go on in the next part. */
void ct_text_feed(btc_upper_t *u, const uint8_t *q, uint32_t n)
{
    auto &t = u->ct_text;
    while (t.left > 0u) {
        while (t.head_n < sizeof(t.head) && n > 0u) {
            t.head[t.head_n++] = *q++;
            n--;
            if (t.head_n == sizeof(t.head)) {
                t.rest = rd16(&t.head[6]);
                t.have = 0u;
            }
        }
        if (t.head_n < sizeof(t.head)) {
            return;
        }
        const uint32_t take = n < t.rest ? n : t.rest;
        const uint32_t room = sizeof(t.text) - t.have;
        const uint32_t keep = take < room ? take : room;
        memcpy(&t.text[t.have], q, keep);
        t.have = (uint16_t)(t.have + keep);
        t.rest = (uint16_t)(t.rest - take);
        q += take;
        n -= take;
        if (t.rest > 0u) {
            return;
        }
#if SOFTBR_WITH_COVER_ART
        if (rd32(t.head) == ATTR_COVER) {
            btc_cover_track(u, t.text, t.have);
        } else
#endif
        {
            emit(u, BTC_AVRCP_EVT_ATTRIBUTE, 0u, rd32(t.head), t.text, t.have, rd16(&t.head[4]));
        }
        t.left--;
        t.head_n = 0u;
    }
#if SOFTBR_WITH_COVER_ART
    btc_cover_track_end(u);
#endif
}

void ct_modes(btc_upper_t *u, const uint8_t *q, uint32_t n)
{
    for (uint32_t i = 0u; n >= 1u && i < q[0] && 1u + 2u * i + 1u < n; i++) {
        const uint8_t mode = q[1u + 2u * i];
        if (mode >= 1u && mode <= BTC_PLAYER_MODES) {
            emit(u, BTC_AVRCP_EVT_MODE, q[2u + 2u * i], mode);
        }
    }
}

/* A registration came to nothing, or ended. A rejection has an error code instead of the event: its label tells. */
void ct_not_notified(btc_upper_t *u, uint8_t label, uint8_t ctype, const uint8_t *q, uint16_t n)
{
    const uint8_t *at = (const uint8_t *)memchr(u->ct_label, label, sizeof(u->ct_label));
    if (at == nullptr) {
        return;
    }
    const uint8_t ev = (uint8_t)(at - u->ct_label);
    u->ct_label[ev]  = 0xFFu;
    u->avrcp_regs    = (uint16_t)(u->avrcp_regs & ~bit(ev));
    if (ctype == RSP_REJECTED && n >= 1u && q[0] == ERR_PLAYER_CHANGED) {
        u->ct_wait = kUnsent; /* the new one is asked at the next tick */
        return;
    }
    u->avrcp_events = (uint16_t)(u->avrcp_events & ~bit(ev));
    if (ev == EVT_TRACK_CHANGED && u->ct_track_told) {
        u->ct_track_told = false;
        ct_ask(u, kAskTrack);
    }
}

/* The first answer to a registration (INTERIM), or a change. */
void ct_notified(btc_upper_t *u, uint8_t label, uint8_t ctype, const uint8_t *q, uint16_t n)
{
    if (ctype != RSP_INTERIM && ctype != RSP_CHANGED) {
        ct_not_notified(u, label, ctype, q, n);
        return;
    }
    if (n < 1u || q[0] >= BTC_AVRCP_EVENTS) {
        return;
    }
    const uint8_t ev = q[0];
    if (ctype == RSP_CHANGED) {
        u->ct_label[ev] = 0xFFu;
    } else {
        u->avrcp_regs = (uint16_t)(u->avrcp_regs | bit(ev));
        u->ct_seen    = (uint16_t)(u->ct_seen | bit(ev));
    }
    if (ev == EVT_VOLUME_CHANGED && n >= 2u) {
        /* The first answer to a source has the volume from before the source set its own. */
        const uint8_t v7 = (uint8_t)(q[1] & 0x7Fu);
        if (!is_sink(u) && (ctype == RSP_CHANGED || !(u->ct_volume_set || u->vol_due))) {
            u->current_vol_7bit = v7;
            if (u->ops.on_peer_volume) {
                u->ops.on_peer_volume(u->ops.ctx, (uint8_t)(((uint16_t)v7 * 255u) / 127u));
            }
        }
    } else if (ev == EVT_PLAYBACK_STATUS && n >= 2u) {
        emit(u, BTC_AVRCP_EVT_PLAY_STATUS, q[1]);
    } else if (kTrackInfo && ev == EVT_TRACK_CHANGED && n >= 9u) {
        /* Its attributes are asked for once the registration stands again: a change after that is told. */
        const uint64_t uid = ((uint64_t)rd32(&q[1]) << 32) | rd32(&q[5]);
        if (ctype == RSP_CHANGED || !u->ct_track_told) {
            emit(u, BTC_AVRCP_EVT_TRACK, uid);
        }
        u->ct_track_told = ctype == RSP_CHANGED;
        if (uid == ~(uint64_t)0u) { /* none is there, and so no picture */
#if SOFTBR_WITH_COVER_ART
            btc_cover_track(u, nullptr, 0u);
#endif
        } else if (ctype == RSP_INTERIM) {
            ct_ask(u, kAskTrack);
        }
    } else if (kTrackInfo && ev == EVT_PLAYBACK_POS && n >= 5u) {
        emit(u, BTC_AVRCP_EVT_POSITION, rd32(&q[1]));
    } else if (kTrackInfo && ev == EVT_BATTERY && n >= 2u) {
        emit(u, BTC_AVRCP_EVT_BATTERY, q[1]);
    } else if (kTrackInfo && ev == EVT_MODES) {
        ct_modes(u, &q[1], (uint32_t)(n - 1u));
#if SOFTBR_WITH_BROWSING
    } else if (ctype == RSP_CHANGED && (ev == EVT_NOW_PLAYING || ev == EVT_PLAYER || ev == EVT_UIDS)) {
        btc_browse_changed(u, ev == EVT_NOW_PLAYING);
#endif
    }
    /* A registration is good for one change. */
    if (ctype == RSP_CHANGED && (ct_follows(u) & bit(ev))) {
        ct_register(u, ev);
    }
}

/* The answers of the target. */
void ct_response(btc_upper_t *u, const uint8_t *p, uint16_t len)
{
    const uint8_t ctype = (uint8_t)(p[3] & 0x0Fu);
    if (p[5] == OP_PASSTHROUGH) {
        if (len >= 7u && (p[6] & 0x80u) == 0u) { /* the press; the release's answer says nothing more */
            for (uint32_t k = 1u; k < sizeof(kKeyOp); k++) {
                if (kKeyOp[k] == (p[6] & 0x7Fu)) {
                    emit(u, BTC_AVRCP_EVT_KEY, ctype == RSP_ACCEPTED ? 1u : 0u, k);
                }
            }
        }
        return;
    }
    if (p[5] != OP_VENDOR || len < 10u) {
        return;
    }
    const uint8_t pdu = p[9];
    if (pdu == PDU_SET_ABSOLUTE_VOLUME && !is_sink(u)) {
        /* ACCEPTED from a speaker that sets the level itself, anything else (NOT IMPLEMENTED, REJECTED) from one that
         * leaves it to the source. */
        u->peer_abs_volume = ctype == RSP_ACCEPTED;
        return;
    }
    if (len < kHead || p[6] != 0x00u || p[7] != 0x19u || p[8] != 0x58u) {
        return;
    }
    const uint8_t  packet = (uint8_t)(p[10] & 0x03u);
    const uint8_t *q      = &p[kHead];
    uint16_t       n      = rd16(&p[11]);
    if (n > len - kHead) {
        n = (uint16_t)(len - kHead);
    }

    /* The attributes may come in parts: the last one answers the question. */
    const bool part = pdu == PDU_GET_ELEMENT_ATTRIBUTES && ctype != RSP_REJECTED && (packet == 1u || packet == 2u);
    const uint8_t answered = pdu == PDU_GET_CAPABILITIES                  ? kAskCaps
                             : pdu == PDU_GET_ELEMENT_ATTRIBUTES && !part ? kAskTrack
                             : pdu == PDU_GET_PLAY_STATUS                 ? kAskStatus
                             : pdu == PDU_INFORM_BATTERY                  ? kAskBattery
                                                                          : kAskNone;
    u->ct_want = (uint8_t)(u->ct_want & ~answered);
    if (part) {
        u->ct_wait = 0u;
    }

    if (pdu == PDU_GET_CAPABILITIES) {
        if (ctype != RSP_STABLE || n < 2u || q[0] != CAP_EVENTS) {
            return;
        }
        uint16_t mask = 0u;
        for (uint16_t i = 0u; i < q[1] && 2u + i < n; i++) {
            if (q[2u + i] < 16u) {
                mask = (uint16_t)(mask | bit(q[2u + i]));
            }
        }
        u->avrcp_events = mask;
        emit(u, BTC_AVRCP_EVT_EVENTS, mask);
        const uint16_t follow = ct_follows(u);
        for (uint8_t ev = 1u; ev < 16u; ev++) {
            if (follow & bit(ev)) {
                ct_register(u, ev);
            }
        }
        if (kTrackInfo && is_sink(u)) {
            /* What a target without those events has to be asked for. */
            ct_ask(u, (uint8_t)((follow & bit(EVT_TRACK_CHANGED) ? kAskNone : kAskTrack) |
                                (follow & bit(EVT_PLAYBACK_POS) ? kAskNone : kAskStatus) |
                                (u->ct_battery != 0xFFu ? kAskBattery : kAskNone)));
        }
#if SOFTBR_WITH_BROWSING
    } else if (pdu == PDU_PLAY_ITEM || pdu == PDU_ADD_TO_NOW_PLAYING || pdu == PDU_SET_ADDRESSED_PLAYER) {
        btc_browse_answer(u, pdu, n < 1u || ctype == RSP_NOT_IMPLEMENTED ? (uint8_t)ERR_INVALID_COMMAND : q[0]);
#endif
    } else if (pdu == PDU_REGISTER_NOTIFICATION) {
        ct_notified(u, (uint8_t)(p[0] >> 4), ctype, q, n);
    } else if (kTrackInfo && pdu == PDU_GET_PLAY_STATUS && ctype == RSP_STABLE && n >= 9u) {
        if (rd32(q) != kNoPosition) {
            emit(u, BTC_AVRCP_EVT_DURATION, rd32(q));
        }
        emit(u, BTC_AVRCP_EVT_POSITION, rd32(&q[4]));
        emit(u, BTC_AVRCP_EVT_PLAY_STATUS, q[8]);
    } else if (kTrackInfo && pdu == PDU_GET_MODES && ctype == RSP_STABLE) {
        ct_modes(u, q, n);
    } else if (kTrackInfo && pdu == PDU_GET_ELEMENT_ATTRIBUTES &&
               (ctype == RSP_STABLE || ctype == RSP_ACCEPTED)) {
        auto &t = u->ct_text;
        if (packet == 0u || packet == 1u) { /* all of it, or the first part */
            if (n < 1u) {
                return;
            }
            t.left   = q[0];
            t.head_n = 0u;
            t.parts  = 0u;
#if SOFTBR_WITH_COVER_ART
            btc_cover_track_begin(u);
#endif
            ct_text_feed(u, &q[1], (uint32_t)(n - 1u));
        } else {
            ct_text_feed(u, q, n);
        }
        if (packet == 1u || packet == 2u) {
            const uint8_t what = PDU_GET_ELEMENT_ATTRIBUTES;
            const bool    more = t.left > 0u && ++t.parts < kPartsMax;
            send_vendor(u, next_label(u), false, CTYPE_CONTROL, more ? PDU_REQUEST_CONTINUING : PDU_ABORT_CONTINUING,
                        &what, 1u);
            t.left = more ? t.left : (uint8_t)0u;
            if (!more) {
                u->ct_want = (uint8_t)(u->ct_want & ~kAskTrack);
            }
        } else {
            t.left = 0u;
        }
    }
}

/* ==== Target ==== */

/* The player, held until player_give; a source without one has a play status only. */
const btc_player_t *player_take(btc_upper_t *u)
{
    static const btc_player_t kNone = { BTC_PLAYER_AUTO, 0xFFu, {}, {}, 0u, 0u, false, kNoPosition, 0u, 0u, 0u, 0u,
                                        {}, {}, {}, {} };
    const btc_player_t *p = kTrackInfo && u->ops.player_take ? u->ops.player_take(u->ops.ctx) : nullptr;
    return p ? p : &kNone;
}

void player_give(btc_upper_t *u)
{
    if (kTrackInfo && u->ops.player_take && u->ops.player_give) {
        u->ops.player_give(u->ops.ctx);
    }
}

/* A copy, for what sends: that may take a while, and the player is held for moments only. */
btc_player_t player_now(btc_upper_t *u)
{
    const btc_player_t p = *player_take(u);
    player_give(u);
    return p;
}

uint8_t play_status(const btc_upper_t *u, const btc_player_t *p)
{
    const uint8_t stream = u->avdtp_streaming ? PLAY_PLAYING : PLAY_PAUSED;
    return p->status == BTC_PLAYER_AUTO ? stream : p->status;
}

uint8_t modes_of(const btc_player_t *p, uint8_t *r)
{
    uint8_t n = 0u;
    for (uint8_t m = 0u; m < BTC_PLAYER_MODES; m++) {
        if (p->allowed[m] != 0u) {
            r[1u + 2u * n]      = (uint8_t)(m + 1u);
            r[1u + 2u * n + 1u] = p->mode[m];
            n++;
        }
    }
    r[0] = n;
    return (uint8_t)(1u + 2u * n);
}

/* The events a source notifies; a sink the volume only. */
uint16_t tg_events(const btc_upper_t *u, const btc_player_t *p)
{
    uint16_t mask = bit(EVT_VOLUME_CHANGED);
    if (!is_sink(u)) {
        mask = (uint16_t)(mask | bit(EVT_PLAYBACK_STATUS));
        if (kTrackInfo) {
            uint8_t r[1u + 2u * BTC_PLAYER_MODES];
            mask = (uint16_t)(mask | bit(EVT_TRACK_CHANGED) | bit(EVT_TRACK_END) | bit(EVT_TRACK_START) |
                              bit(EVT_PLAYBACK_POS) | (p->battery != 0xFFu ? bit(EVT_BATTERY) : 0u) |
                              (modes_of(p, r) > 1u ? bit(EVT_MODES) : 0u));
        }
#if SOFTBR_WITH_BROWSING
        if (btc_browse_served(u)) {
            mask = (uint16_t)(mask | bit(EVT_NOW_PLAYING) | bit(EVT_PLAYERS) | bit(EVT_PLAYER) | bit(EVT_UIDS));
        }
#endif
    }
    return mask;
}

/* An event with its present value, INTERIM or CHANGED. */
bool tg_notify(btc_upper_t *u, const btc_player_t *p, uint8_t ev, uint8_t ctype)
{
    uint8_t  r[2u + 2u * BTC_PLAYER_MODES] = { ev };
    uint16_t n = 1u;
    switch (ev) {
    case EVT_PLAYBACK_STATUS:
        r[n++] = play_status(u, p);
        break;
    case EVT_TRACK_CHANGED: /* all zeros: a track, without a UID, as there is no browsing; all ones: none */
        memset(&r[1], p->has_track ? 0x00 : 0xFF, 8u);
        if (kBrowsing && p->has_track) {
            wr32(&r[1], (uint32_t)(p->uid >> 32));
            wr32(&r[5], (uint32_t)p->uid);
        }
        n = 9u;
        break;
#if SOFTBR_WITH_BROWSING
    case EVT_PLAYER: /* ours is number 1 */
        wr16(&r[1], 1u);
        wr16(&r[3], u->ops.library ? u->ops.library->serial : 0u);
        n = 5u;
        break;
    case EVT_UIDS:
        wr16(&r[1], u->ops.library ? u->ops.library->serial : 0u);
        n = 3u;
        break;
#endif
    case EVT_PLAYBACK_POS:
        wr32(&r[1], p->position_ms);
        n = 5u;
        break;
    case EVT_BATTERY:
        r[n++] = p->battery;
        break;
    case EVT_MODES:
        n = (uint16_t)(n + modes_of(p, &r[1]));
        break;
    default: /* the track's start and end have no parameters */
        break;
    }
    if (!send_vendor(u, u->tg.label[ev], true, ctype, PDU_REGISTER_NOTIFICATION, r, n)) {
        return false;
    }
    if (ev == EVT_PLAYBACK_POS) {
        u->tg.told_ms = p->position_ms;
    }
    return true;
}

/* What changed since the last look goes to a controller that registered for it. */
void tg_poll(btc_upper_t *u, const btc_player_t *p)
{
    auto &t = u->tg;
    const uint8_t  status = play_status(u, p);
    const bool     known  = p->position_ms != kNoPosition;
    const bool     ended  = p->has_track && known && p->duration_ms != 0u && p->position_ms >= p->duration_ms;
    const bool     track  = p->track_serial != t.track_serial;
    uint16_t due = 0u;
    if (status != t.status) {
        due = (uint16_t)(due | bit(EVT_PLAYBACK_STATUS) | bit(EVT_PLAYBACK_POS));
    }
    if (track) {
        due = (uint16_t)(due | bit(EVT_TRACK_CHANGED) | bit(EVT_PLAYBACK_POS) | (p->has_track ? bit(EVT_TRACK_START) : 0u));
    }
    if (p->jump_serial != t.jump_serial) {
        due = (uint16_t)(due | bit(EVT_PLAYBACK_POS));
    }
    if (ended && !(t.ended && !track)) {
        due = (uint16_t)(due | bit(EVT_TRACK_END));
    }
    if (p->battery != t.battery) {
        due = (uint16_t)(due | bit(EVT_BATTERY));
    }
    if (memcmp(p->mode, t.mode, sizeof(t.mode)) != 0) {
        due = (uint16_t)(due | bit(EVT_MODES));
    }
    if (known && status == PLAY_PLAYING &&
        (t.told_ms == kNoPosition || p->position_ms - t.told_ms >= t.interval_s * 1000u)) {
        due = (uint16_t)(due | bit(EVT_PLAYBACK_POS)); /* also when it went back: the difference wraps */
    }
#if SOFTBR_WITH_BROWSING
    if (u->ops.library && u->ops.library->serial != t.library_serial) {
        t.library_serial = u->ops.library->serial;
        due = (uint16_t)(due | bit(EVT_UIDS) | bit(EVT_NOW_PLAYING));
    }
    if (u->ops.library && u->ops.library->list != t.library_list) {
        t.library_list = u->ops.library->list;
        due = (uint16_t)(due | bit(EVT_NOW_PLAYING));
    }
#endif
    t.status       = status;
    t.track_serial = p->track_serial;
    t.jump_serial  = p->jump_serial;
    t.ended        = ended;
    t.battery      = p->battery;
    memcpy(t.mode, p->mode, sizeof(t.mode));
    /* A new track between two registrations is told with the second one: its INTERIM looks like the old track's. What
     * finds the queue full stays for the next look. */
    t.due = (uint16_t)((t.due | due) & (t.regs | (t.seen & bit(EVT_TRACK_CHANGED))));
    for (uint8_t ev = 1u; ev < sizeof(t.label); ev++) {
        if (t.due & t.regs & bit(ev)) {
            if (!tg_notify(u, p, ev, RSP_CHANGED)) {
                return;
            }
            t.due  = (uint16_t)(t.due & ~bit(ev));
            t.regs = (uint16_t)(t.regs & ~bit(ev));
        }
    }
}

void tg_register(btc_upper_t *u, uint8_t label, const uint8_t *q, uint16_t n)
{
    const uint8_t ev = q[0];
    if (ev == EVT_VOLUME_CHANGED) {
        u->vol_notify_pending = true;
        u->vol_notify_label   = label;
        const uint8_t r[2] = { EVT_VOLUME_CHANGED, u->current_vol_7bit };
        send_vendor(u, label, true, RSP_INTERIM, PDU_REGISTER_NOTIFICATION, r, sizeof(r));
        return;
    }
    const btc_player_t now = player_now(u), *p = &now;
    if (ev < sizeof(u->tg.label) && (tg_events(u, p) & bit(ev))) {
        tg_poll(u, p); /* a change since the last look goes with the registration it was for */
        if (ev == EVT_PLAYBACK_POS) {
            const uint32_t s = n >= 5u ? rd32(&q[1]) : 1u;
            u->tg.interval_s = (uint16_t)(s == 0u ? 1u : s > 3600u ? 3600u : s);
        }
        u->tg.label[ev] = label;
        if (tg_notify(u, p, ev, RSP_INTERIM)) {
            u->tg.regs = (uint16_t)(u->tg.regs | bit(ev));
            u->tg.seen = (uint16_t)(u->tg.seen | bit(ev));
            u->tg.due  = (uint16_t)(u->tg.due & (~bit(ev) | bit(EVT_TRACK_CHANGED)));
        }
    } else {
        reject(u, label, PDU_REGISTER_NOTIFICATION, ERR_INVALID_PARAMETER);
    }
}

uint16_t put_attr(uint8_t *r, uint8_t id, const char *text)
{
    const size_t n = strlen(text);
    wr32(r, id);
    wr16(&r[4], kUtf8);
    wr16(&r[6], (uint16_t)n);
    memcpy(&r[8], text, n);
    return (uint16_t)(8u + n);
}

/* GetElementAttributes: those asked for that we know, an empty text for one the track does not have; asked for all of
 * them, those it has. */
void tg_attributes(btc_upper_t *u, uint8_t label, const uint8_t *q, uint16_t n)
{
    if (n < 9u || (rd32(q) | rd32(&q[4])) != 0u || n < 9u + 4u * (uint32_t)q[8]) {
        reject(u, label, PDU_GET_ELEMENT_ATTRIBUTES, ERR_INVALID_PARAMETER);
        return;
    }
    uint32_t want = 0u;
    for (uint8_t i = 0u; i < q[8]; i++) {
        const uint32_t id = rd32(&q[9u + 4u * i]);
        want |= id >= 1u && id <= kAttrs ? 1u << id : 0u;
    }
    uint8_t  f[kFrameMax];
    uint8_t *r   = &f[kHead];
    uint16_t at  = 1u;
    uint8_t  cnt = 0u;
    const btc_player_t *p = player_take(u);
    for (uint8_t id = 1u; id <= kAttrs; id++) {
        char        num[11] = "";
#if SOFTBR_WITH_COVER_ART
        char        cover[8];
#endif
        const char *text    = num;
        uint32_t    value   = 0u;
        switch (id) {
        case 1u: text = p->title; break;
        case 2u: text = p->artist; break;
        case 3u: text = p->album; break;
        case 4u: value = p->track; break;
        case 5u: value = p->tracks; break;
        case 6u: text = p->genre; break;
        case 7u: value = p->duration_ms; break;
        default:
#if SOFTBR_WITH_COVER_ART
            btc_cover_handle(u, cover);
            text = cover;
#endif
            break;
        }
        if (value != 0u) {
            snprintf(num, sizeof(num), "%lu", (unsigned long)value);
        }
        if (q[8] == 0u ? text[0] != '\0' : (want & (1u << id)) != 0u) {
            at = (uint16_t)(at + put_attr(&r[at], id, text));
            cnt++;
        }
    }
    player_give(u);
    r[0] = cnt;
    send_params(u, f, label, true, RSP_STABLE, PDU_GET_ELEMENT_ATTRIBUTES, at);
}

/* The player's modes: PDUs 0x11 to 0x14. */
void tg_modes(btc_upper_t *u, uint8_t label, uint8_t pdu, const uint8_t *q, uint16_t n)
{
    uint8_t  r[2u + 8u + 2u * BTC_PLAYER_MODES] = {};
    uint16_t at = 1u;
    bool     ok = false;
    const btc_player_t *p = player_take(u);
    auto allowed = [p](uint8_t mode) {
        return mode >= 1u && mode <= BTC_PLAYER_MODES ? p->allowed[mode - 1u] : (uint8_t)0u;
    };
    if (pdu == PDU_LIST_MODES) {
        ok = true;
        for (uint8_t m = 1u; m <= BTC_PLAYER_MODES; m++) {
            if (allowed(m) != 0u) {
                r[at++] = m;
                r[0]++;
            }
        }
    } else if (pdu == PDU_LIST_MODE_VALUES) {
        ok = n >= 1u && allowed(q[0]) != 0u;
        for (uint8_t v = 1u; ok && v < 8u; v++) {
            if (allowed(q[0]) & (1u << v)) {
                r[at++] = v;
                r[0]++;
            }
        }
    } else if (pdu == PDU_GET_MODES) {
        ok = n >= 1u && q[0] >= 1u && n >= 1u + (uint32_t)q[0] && q[0] <= BTC_PLAYER_MODES;
        for (uint8_t i = 0u; ok && i < q[0]; i++) {
            const uint8_t m = q[1u + i];
            ok = allowed(m) != 0u;
            if (ok) {
                r[at++] = m;
                r[at++] = p->mode[m - 1u];
                r[0]++;
            }
        }
    } else {
        ok = n >= 1u && q[0] >= 1u && n >= 1u + 2u * (uint32_t)q[0];
        for (uint8_t i = 0u; ok && i < q[0]; i++) {
            const uint8_t v = q[2u + 2u * i];
            ok = v < 8u && (allowed(q[1u + 2u * i]) & (1u << v)) != 0u;
        }
        at = 0u;
    }
    player_give(u);
    if (!ok) {
        reject(u, label, pdu, ERR_INVALID_PARAMETER);
        return;
    }
    send_vendor(u, label, true, pdu == PDU_SET_MODES ? RSP_ACCEPTED : RSP_STABLE, pdu, r, at);
    if (pdu == PDU_SET_MODES && u->ops.on_media_cmd) {
        /* The player changes them and says so (btc_player_t.mode). */
        for (uint8_t i = 0u; i < q[0]; i++) {
            u->ops.on_media_cmd(u->ops.ctx, BTC_MEDIA_CMD_MODE(q[1u + 2u * i], q[2u + 2u * i]));
        }
    }
}

/* What the modes and their values are called, for a controller with a display: PDUs 0x15 and 0x16. */
void tg_mode_texts(btc_upper_t *u, uint8_t label, uint8_t pdu, const uint8_t *q, uint16_t n)
{
    static const char *const kTexts[1u + BTC_PLAYER_MODES][4] = {
        { "Equalizer", "Repeat", "Shuffle", "Scan" },
        { "Off", "On" }, { "Off", "One", "All", "Folder" }, { "Off", "All", "Folder" }, { "Off", "All", "Folder" },
    };
    const uint8_t mode = pdu == PDU_MODE_TEXTS || n == 0u ? (uint8_t)0u : q[0]; /* 0: the modes themselves */
    bool ok = pdu == PDU_MODE_TEXTS || (mode >= 1u && mode <= BTC_PLAYER_MODES);
    if (ok && mode != 0u) {
        q++;
        n--;
    }
    ok = ok && n >= 1u && q[0] >= 1u && n >= 1u + (uint32_t)q[0];
    uint8_t  r[1u + 4u * (4u + 9u)] = {};
    uint16_t at   = 1u;
    uint8_t  seen = 0u;
    const btc_player_t *p = player_take(u);
    for (uint8_t i = 0u; ok && i < q[0]; i++) {
        const uint8_t id   = q[1u + i];
        const char   *text = id >= 1u && id <= 4u ? kTexts[mode][id - 1u] : nullptr;
        if (text == nullptr || (seen & (1u << id)) != 0u ||
            (mode == 0u ? p->allowed[id - 1u] == 0u : (p->allowed[mode - 1u] & (1u << id)) == 0u)) {
            continue; /* the others are answered */
        }
        const size_t len = strlen(text);
        seen  = (uint8_t)(seen | (1u << id));
        r[at] = id;
        wr16(&r[at + 1u], kUtf8);
        r[at + 3u] = (uint8_t)len;
        memcpy(&r[at + 4u], text, len);
        at = (uint16_t)(at + 4u + len);
        r[0]++;
    }
    player_give(u);
    if (r[0] == 0u) {
        reject(u, label, pdu, ERR_INVALID_PARAMETER);
        return;
    }
    send_vendor(u, label, true, RSP_STABLE, pdu, r, at);
}

/* The key that the controller holds is up. */
void tg_release(btc_upper_t *u)
{
    const uint8_t key = u->tg.held;
    u->tg.held       = 0u;
    u->tg.held_ticks = 0u;
    if (key != 0u && u->ops.on_media_cmd) {
        u->ops.on_media_cmd(u->ops.ctx, (bt_classic_media_cmd_t)(key | BTC_MEDIA_CMD_RELEASED));
    }
}

void tg_key(btc_upper_t *u, uint8_t label, const uint8_t *p, uint16_t len)
{
    const uint8_t op       = (uint8_t)(p[6] & 0x7Fu);
    const bool    released = (p[6] & 0x80u) != 0u;
    uint8_t       key      = 0u;
    for (uint8_t k = 1u; k < sizeof(kKeyOp); k++) {
        key = kKeyOp[k] == op ? k : key;
    }
    /* A sink's target is its volume only. */
    if (is_sink(u) && key != BTC_MEDIA_CMD_VOL_UP && key != BTC_MEDIA_CMD_VOL_DOWN) {
        key = 0u;
    }
    echo(u, label, p, len, key != 0u ? RSP_ACCEPTED : RSP_NOT_IMPLEMENTED);
    if (key == 0u || (p[3] & 0x0Fu) != CTYPE_CONTROL || !u->ops.on_media_cmd) {
        return;
    }
    if (key_is_held(key)) {
        /* Pressed again every second or so while it is held: told once, and its release. */
        const bool same = u->tg.held == key;
        if (released && same) {
            tg_release(u);
        } else if (!released) {
            if (!same) {
                tg_release(u); /* the other one, whose release did not come */
                u->tg.held = key;
                u->ops.on_media_cmd(u->ops.ctx, (bt_classic_media_cmd_t)key);
            }
            u->tg.held_ticks = 0u;
        }
    } else if (!released) {
        u->ops.on_media_cmd(u->ops.ctx, (bt_classic_media_cmd_t)key);
    }
}

/* The commands of a controller. */
void tg_command(btc_upper_t *u, uint8_t label, const uint8_t *p, uint16_t len)
{
    const uint8_t op = p[5];
    if (op == OP_UNIT_INFO) {
        const uint8_t r[11] = { (uint8_t)((label << 4) | 0x02u), 0x11u, 0x0Eu, RSP_STABLE, 0xFFu, OP_UNIT_INFO,
                                0x07u, SUBUNIT_PANEL, 0x00u, 0x19u, 0x58u };
        btc_upper_avctp_send(u, r, sizeof(r));
        return;
    }
    if (op == OP_SUBUNIT_INFO) {
        const uint8_t r[11] = { (uint8_t)((label << 4) | 0x02u), 0x11u, 0x0Eu, RSP_STABLE, 0xFFu, OP_SUBUNIT_INFO,
                                0x07u, SUBUNIT_PANEL, 0xFFu, 0xFFu, 0xFFu };
        btc_upper_avctp_send(u, r, sizeof(r));
        return;
    }
    if (op == OP_PASSTHROUGH && len >= 8u) {
        tg_key(u, label, p, len);
        return;
    }
    if (op != OP_VENDOR || len < kHead || p[6] != 0x00u || p[7] != 0x19u || p[8] != 0x58u) {
        echo(u, label, p, len, RSP_NOT_IMPLEMENTED);
        return;
    }
    const uint8_t  pdu = p[9];
    const uint16_t n   = rd16(&p[11]);
    const uint8_t *q   = &p[kHead];
    if (kHead + (uint32_t)n > len) {
        reject(u, label, pdu, ERR_INVALID_PARAMETER);
        return;
    }
    const bool player = kTrackInfo && !is_sink(u);
    switch (pdu) {
    case PDU_GET_CAPABILITIES:
        if (n >= 1u && q[0] == CAP_COMPANY_ID) {
            const uint8_t r[5] = { CAP_COMPANY_ID, 1u, 0x00u, 0x19u, 0x58u };
            send_vendor(u, label, true, RSP_STABLE, pdu, r, sizeof(r));
        } else if (n >= 1u && q[0] == CAP_EVENTS) {
            uint8_t r[2u + 16u] = { CAP_EVENTS, 0u };
            const uint16_t mask = tg_events(u, player_take(u));
            player_give(u);
            for (uint8_t ev = 1u; ev < 16u; ev++) {
                if (mask & bit(ev)) {
                    r[2u + r[1]] = ev;
                    r[1]++;
                }
            }
            send_vendor(u, label, true, RSP_STABLE, pdu, r, (uint16_t)(2u + r[1]));
        } else {
            reject(u, label, pdu, ERR_INVALID_PARAMETER);
        }
        return;
    case PDU_REGISTER_NOTIFICATION:
        if (n >= 1u) {
            tg_register(u, label, q, n);
        } else {
            reject(u, label, pdu, ERR_INVALID_PARAMETER);
        }
        return;
    case PDU_SET_ABSOLUTE_VOLUME:
        if (n >= 1u) {
            const uint8_t v7 = (uint8_t)(q[0] & 0x7Fu);
            u->current_vol_7bit = v7;
            send_vendor(u, label, true, RSP_ACCEPTED, pdu, &v7, 1u);
            if (u->ops.on_peer_volume) {
                u->ops.on_peer_volume(u->ops.ctx, (uint8_t)(((uint16_t)v7 * 255u) / 127u));
            }
        } else {
            reject(u, label, pdu, ERR_INVALID_PARAMETER);
        }
        return;
    case PDU_LIST_MODES:
    case PDU_LIST_MODE_VALUES:
    case PDU_GET_MODES:
    case PDU_SET_MODES:
        if (player) {
            tg_modes(u, label, pdu, q, n);
            return;
        }
        break;
    case PDU_MODE_TEXTS:
    case PDU_MODE_VALUE_TEXTS:
        if (player) {
            tg_mode_texts(u, label, pdu, q, n);
            return;
        }
        break;
    case PDU_INFORM_CHARSET: /* ours is UTF-8, which each controller has to have */
        if (player) {
            send_vendor(u, label, true, RSP_ACCEPTED, pdu, nullptr, 0u);
            return;
        }
        break;
    case PDU_INFORM_BATTERY:
        if (player) {
            if (n < 1u || q[0] > BTC_BATTERY_MAX) {
                reject(u, label, pdu, ERR_INVALID_PARAMETER);
                return;
            }
            send_vendor(u, label, true, RSP_ACCEPTED, pdu, nullptr, 0u);
            if (u->ops.on_media_cmd) {
                u->ops.on_media_cmd(u->ops.ctx, BTC_MEDIA_CMD_BATTERY(q[0]));
            }
            return;
        }
        break;
    case PDU_GET_ELEMENT_ATTRIBUTES:
        if (player) {
            tg_attributes(u, label, q, n);
            return;
        }
        break;
    case PDU_GET_PLAY_STATUS:
        if (player) {
            const btc_player_t *pl = player_take(u);
            uint8_t r[9];
            wr32(r, pl->duration_ms != 0u ? pl->duration_ms : kNoPosition);
            wr32(&r[4], pl->position_ms);
            r[8] = play_status(u, pl);
            player_give(u);
            send_vendor(u, label, true, RSP_STABLE, pdu, r, sizeof(r));
            return;
        }
        break;
#if SOFTBR_WITH_BROWSING
    case PDU_SET_ADDRESSED_PLAYER:
    case PDU_PLAY_ITEM:
    case PDU_ADD_TO_NOW_PLAYING:
        if (player) {
            const uint8_t st = btc_browse_command(u, pdu, q, n);
            if (st == BTC_BROWSE_OK) {
                send_vendor(u, label, true, RSP_ACCEPTED, pdu, &st, 1u);
            } else {
                reject(u, label, pdu, st);
            }
            return;
        }
        break;
#endif
    default: /* our answers never come in parts: also RequestContinuingResponse and its Abort */
        break;
    }
    reject(u, label, pdu, ERR_INVALID_COMMAND);
}

} /* namespace */

void btc_avrcp_opened(btc_upper_t *u)
{
    u->avrcp_events = 0u;
    u->avrcp_regs   = 0u;
    u->ct_held      = 0u;
    u->ct_seen      = 0u;
    u->ct_want = u->ct_wait = u->ct_tries = 0u;
    u->ct_track_told = false;
    memset(&u->ct_text, 0, sizeof(u->ct_text));
    memset(u->ct_label, 0xFF, sizeof(u->ct_label));
    memset(&u->tg, 0, sizeof(u->tg));
    u->tg.told_ms = kNoPosition;
#if SOFTBR_WITH_BROWSING
    u->tg.library_serial = u->ops.library ? u->ops.library->serial : (uint16_t)0u;
#endif
    ct_ask(u, kAskCaps);
#if SOFTBR_WITH_COVER_ART
    btc_cover_start(u);
#endif
}

void btc_avrcp_closed(btc_upper_t *u)
{
    tg_release(u);
    u->ct_held = 0u;
}

void btc_avrcp_on_pdu(btc_upper_t *u, const uint8_t *p, uint16_t len)
{
    if (len < 3u) {
        return;
    }
    const uint8_t label  = (uint8_t)(p[0] >> 4);
    const bool    single = ((p[0] >> 2) & 0x03u) == 0u;
    const bool    rsp    = (p[0] & 0x02u) != 0u;
    if (!single) {
        return; /* AVCTP fragments: nobody needs them with our MTU */
    }
    if (rd16(&p[1]) != 0x110Eu) {
        if (!rsp) {
            const uint8_t r[3] = { (uint8_t)((label << 4) | 0x03u), p[1], p[2] }; /* invalid PID */
            btc_upper_avctp_send(u, r, sizeof(r));
        }
        return;
    }
    if (len < 6u) {
        return;
    }
    if (rsp) {
        ct_response(u, p, len);
    } else {
        tg_command(u, label, p, len);
    }
}

void btc_avrcp_tick(btc_upper_t *u)
{
    if (u->ct_held != 0u && ++u->ct_held_ticks >= 2u) { /* pressed again once a second */
        u->ct_held_ticks = 0u;
        ct_press(u, u->ct_held, false);
    }
    if (u->tg.held != 0u && ++u->tg.held_ticks > kHeldTicks) {
        tg_release(u);
    }
    ct_tick(u);
    btc_avrcp_player_changed(u);
}

void btc_avrcp_player_changed(btc_upper_t *u)
{
    if (u->tg.regs != 0u) {
        const btc_player_t now = player_now(u);
        tg_poll(u, &now);
    }
}

bool btc_avrcp_volume_changed(btc_upper_t *u)
{
    if (!u->vol_notify_pending) {
        return true;
    }
    const uint8_t r[2] = { EVT_VOLUME_CHANGED, u->current_vol_7bit };
    u->vol_notify_pending =
        !send_vendor(u, u->vol_notify_label, true, RSP_CHANGED, PDU_REGISTER_NOTIFICATION, r, sizeof(r));
    return !u->vol_notify_pending;
}

bool btc_avrcp_set_absolute_volume(btc_upper_t *u)
{
    u->ct_volume_set = true;
    return send_vendor(u, next_label(u), false, CTYPE_CONTROL, PDU_SET_ABSOLUTE_VOLUME, &u->current_vol_7bit, 1u);
}

extern "C" bool btc_upper_avrcp_key(btc_upper_t *u, bt_classic_media_cmd_t cmd)
{
    const uint8_t key = (uint8_t)((unsigned)cmd & ~(unsigned)BTC_MEDIA_CMD_RELEASED);
    const bool    up  = ((unsigned)cmd & BTC_MEDIA_CMD_RELEASED) != 0u;
    if (!u || (unsigned)cmd > 0xFFu || key == 0u || key >= sizeof(kKeyOp) || (up && !key_is_held(key))) {
        return false;
    }
    if (key_is_held(key)) {
        u->ct_held       = up ? (uint8_t)0u : key;
        u->ct_held_ticks = 0u;
        return ct_press(u, key, up);
    }
    return ct_press(u, key, false) && ct_press(u, key, true);
}

extern "C" bool btc_upper_avrcp_get_track(btc_upper_t *u)
{
    return kTrackInfo && u != nullptr && is_sink(u) && ct_ask(u, kAskTrack | kAskStatus);
}

extern "C" bool btc_upper_avrcp_set_mode(btc_upper_t *u, uint8_t mode, uint8_t value)
{
    if (!kTrackInfo || !u || !is_sink(u) || mode < 1u || mode > BTC_PLAYER_MODES) {
        return false;
    }
    const uint8_t p[3] = { 1u, mode, value };
    return send_vendor(u, next_label(u), false, CTYPE_CONTROL, PDU_SET_MODES, p, sizeof(p));
}

extern "C" bool btc_upper_avrcp_battery(btc_upper_t *u, uint8_t level)
{
    if (!kTrackInfo || !u || level > BTC_BATTERY_MAX) {
        return false;
    }
    u->ct_battery = level;
    return ct_ask(u, kAskBattery);
}

#if SOFTBR_WITH_BROWSING
bool btc_avrcp_address_player(btc_upper_t *u, uint16_t player)
{
    const uint8_t p[2] = { (uint8_t)(player >> 8), (uint8_t)player };
    return send_vendor(u, next_label(u), false, CTYPE_CONTROL, PDU_SET_ADDRESSED_PLAYER, p, sizeof(p));
}

bool btc_avrcp_item(btc_upper_t *u, bool add, uint8_t scope, uint64_t uid, uint16_t counter)
{
    uint8_t p[11] = { scope };
    wr32(&p[1], (uint32_t)(uid >> 32));
    wr32(&p[5], (uint32_t)uid);
    wr16(&p[9], counter);
    return send_vendor(u, next_label(u), false, CTYPE_CONTROL, add ? PDU_ADD_TO_NOW_PLAYING : PDU_PLAY_ITEM, p, sizeof(p));
}

uint8_t btc_avrcp_play_status(btc_upper_t *u)
{
    const uint8_t s = play_status(u, player_take(u));
    player_give(u);
    return s;
}
#endif
