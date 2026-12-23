/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AVRCP of an A2DP sink (see btc_avrcp.h).
 */
#include "btc_avrcp.h"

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
    PDU_GET_ELEMENT_ATTRIBUTES = 0x20u,
    PDU_REGISTER_NOTIFICATION  = 0x31u,
    PDU_ABORT_CONTINUING       = 0x41u,
    PDU_SET_ABSOLUTE_VOLUME    = 0x50u,

    CAP_COMPANY_ID = 0x02u,
    CAP_EVENTS     = 0x03u,

    EVT_PLAYBACK_STATUS = 0x01u,
    EVT_TRACK_CHANGED   = 0x02u,
    EVT_PLAYBACK_POS    = 0x05u,
    EVT_VOLUME_CHANGED  = 0x0Du,

    ERR_INVALID_COMMAND   = 0x00u,
    ERR_INVALID_PARAMETER = 0x01u,

    KEY_VOL_UP   = 0x41u,
    KEY_VOL_DOWN = 0x42u,
};

/* The events the controller follows. */
const uint8_t kFollowed[3] = { EVT_PLAYBACK_STATUS, EVT_TRACK_CHANGED, EVT_PLAYBACK_POS };

/* PASS THROUGH operation IDs of the keys, by bt_classic_media_cmd_t. */
const uint8_t kKeyOp[8] = { 0x00u, 0x44u /* play */, 0x46u /* pause */, 0x45u /* stop */, 0x4Bu /* forward */,
                            0x4Cu /* backward */, KEY_VOL_UP, KEY_VOL_DOWN };

uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)rd16(p) << 16) | rd16(&p[2]);
}

uint8_t next_label(btc_upper_t *u)
{
    const uint8_t l = (uint8_t)(u->avctp_tx_label & 0x0Fu);
    u->avctp_tx_label = (uint8_t)((l + 1u) & 0x0Fu);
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

/* A VENDOR DEPENDENT frame of the Bluetooth SIG (company 0x001958), one packet. */
bool send_vendor(btc_upper_t *u, uint8_t label, bool response, uint8_t ctype, uint8_t pdu, const uint8_t *params,
                 uint16_t n)
{
    uint8_t f[13u + 40u];
    if (n > 40u) {
        return false;
    }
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
    f[11] = (uint8_t)(n >> 8);
    f[12] = (uint8_t)n;
    if (n > 0u) {
        memcpy(&f[13], params, n);
    }
    return btc_upper_avctp_send(u, f, (uint16_t)(13u + n));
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

bool ct_register(btc_upper_t *u, uint8_t event)
{
    /* The playback interval (seconds) counts for the position only. */
    const uint8_t p[5] = { event, 0u, 0u, 0u, (uint8_t)(event == EVT_PLAYBACK_POS ? 1u : 0u) };
    if (!send_vendor(u, next_label(u), false, CTYPE_NOTIFY, PDU_REGISTER_NOTIFICATION, p, sizeof(p))) {
        return false;
    }
    u->avrcp_regs = (uint16_t)(u->avrcp_regs | (1u << event));
    return true;
}

bool ct_get_track(btc_upper_t *u)
{
    /* Identifier 0: the track playing; attributes 1 (title) to 7 (playing time). */
    uint8_t p[9u + 7u * 4u];
    memset(p, 0, sizeof(p));
    p[8] = 7u;
    for (uint8_t i = 0u; i < 7u; i++) {
        p[9u + 4u * i + 3u] = (uint8_t)(i + 1u);
    }
    return send_vendor(u, next_label(u), false, CTYPE_STATUS, PDU_GET_ELEMENT_ATTRIBUTES, p, sizeof(p));
}

/* ---- Responses of the target to the controller ---- */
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
    if (p[5] != OP_VENDOR || len < 13u || p[6] != 0x00u || p[7] != 0x19u || p[8] != 0x58u) {
        return;
    }
    const uint8_t  pdu    = p[9];
    const uint8_t  packet = (uint8_t)(p[10] & 0x03u);
    const uint8_t *q      = &p[13];
    uint16_t       n      = rd16(&p[11]);
    if (n > len - 13u) {
        n = (uint16_t)(len - 13u);
    }

    if (pdu == PDU_GET_CAPABILITIES) {
        if (ctype != RSP_STABLE || n < 2u || q[0] != CAP_EVENTS) {
            return;
        }
        uint16_t mask = 0u;
        for (uint16_t i = 0u; i < q[1] && 2u + i < n; i++) {
            if (q[2u + i] < 16u) {
                mask = (uint16_t)(mask | (1u << q[2u + i]));
            }
        }
        u->avrcp_events = mask;
        emit(u, BTC_AVRCP_EVT_EVENTS, mask);
        for (uint8_t ev : kFollowed) {
            if (mask & (1u << ev)) {
                ct_register(u, ev);
            }
        }
    } else if (pdu == PDU_REGISTER_NOTIFICATION) {
        if (n < 1u || q[0] >= 16u) {
            return;
        }
        const uint8_t  ev  = q[0];
        const uint16_t bit = (uint16_t)(1u << ev);
        if (ctype != RSP_INTERIM && ctype != RSP_CHANGED) {
            u->avrcp_regs = (uint16_t)(u->avrcp_regs & ~bit); /* rejected or not implemented */
            return;
        }
        if (ev == EVT_PLAYBACK_STATUS && n >= 2u) {
            emit(u, BTC_AVRCP_EVT_PLAY_STATUS, q[1]);
        } else if (ev == EVT_TRACK_CHANGED && n >= 9u) {
            const uint64_t uid = ((uint64_t)rd32(&q[1]) << 32) | rd32(&q[5]);
            emit(u, BTC_AVRCP_EVT_TRACK, uid);
            if (uid != ~(uint64_t)0u) {
                ct_get_track(u);
            }
        } else if (ev == EVT_PLAYBACK_POS && n >= 5u) {
            emit(u, BTC_AVRCP_EVT_POSITION, rd32(&q[1]));
        }
        /* A registration is good for one change. */
        if (ctype == RSP_CHANGED && (u->avrcp_regs & bit)) {
            ct_register(u, ev);
        }
    } else if (pdu == PDU_GET_ELEMENT_ATTRIBUTES) {
        if (ctype != RSP_STABLE || n < 1u) {
            return;
        }
        uint32_t pos = 1u;
        for (uint8_t i = 0u; i < q[0] && pos + 8u <= n; i++) {
            const uint32_t id      = rd32(&q[pos]);
            const uint16_t charset = rd16(&q[pos + 4u]);
            const uint16_t vlen    = rd16(&q[pos + 6u]);
            const uint32_t have    = n - pos - 8u;
            emit(u, BTC_AVRCP_EVT_ATTRIBUTE, 0u, id, &q[pos + 8u], (uint16_t)(vlen < have ? vlen : have), charset);
            pos += 8u + vlen;
        }
        if (packet == 1u || packet == 2u) {
            /* The rest would come in more parts; what came holds the title and the artist. */
            const uint8_t what = PDU_GET_ELEMENT_ATTRIBUTES;
            send_vendor(u, next_label(u), false, CTYPE_CONTROL, PDU_ABORT_CONTINUING, &what, 1u);
        }
    }
}

/* ---- Commands of a controller to the sink's volume target ---- */
void tg_command(btc_upper_t *u, uint8_t label, const uint8_t *p, uint16_t len)
{
    const uint8_t ctype = (uint8_t)(p[3] & 0x0Fu);
    const uint8_t op    = p[5];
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
        const uint8_t key = (uint8_t)(p[6] & 0x7Fu);
        const bool    vol = key == KEY_VOL_UP || key == KEY_VOL_DOWN;
        echo(u, label, p, len, vol ? RSP_ACCEPTED : RSP_NOT_IMPLEMENTED);
        if (vol && (p[6] & 0x80u) == 0u && ctype == CTYPE_CONTROL && u->ops.on_media_cmd) {
            u->ops.on_media_cmd(u->ops.ctx, key == KEY_VOL_UP ? BTC_MEDIA_CMD_VOL_UP : BTC_MEDIA_CMD_VOL_DOWN);
        }
        return;
    }
    if (op != OP_VENDOR || len < 13u || p[6] != 0x00u || p[7] != 0x19u || p[8] != 0x58u) {
        echo(u, label, p, len, RSP_NOT_IMPLEMENTED);
        return;
    }
    const uint8_t  pdu = p[9];
    const uint16_t n   = rd16(&p[11]);
    const uint8_t *q   = &p[13];
    if (13u + (uint32_t)n > len) {
        reject(u, label, pdu, ERR_INVALID_PARAMETER);
        return;
    }
    switch (pdu) {
    case PDU_GET_CAPABILITIES:
        if (n >= 1u && q[0] == CAP_COMPANY_ID) {
            const uint8_t r[5] = { CAP_COMPANY_ID, 1u, 0x00u, 0x19u, 0x58u };
            send_vendor(u, label, true, RSP_STABLE, pdu, r, sizeof(r));
        } else if (n >= 1u && q[0] == CAP_EVENTS) {
            const uint8_t r[3] = { CAP_EVENTS, 1u, EVT_VOLUME_CHANGED };
            send_vendor(u, label, true, RSP_STABLE, pdu, r, sizeof(r));
        } else {
            reject(u, label, pdu, ERR_INVALID_PARAMETER);
        }
        return;
    case PDU_REGISTER_NOTIFICATION:
        if (n >= 1u && q[0] == EVT_VOLUME_CHANGED) {
            u->vol_notify_pending = true;
            u->vol_notify_label   = label;
            const uint8_t r[2] = { EVT_VOLUME_CHANGED, u->current_vol_7bit };
            send_vendor(u, label, true, RSP_INTERIM, pdu, r, sizeof(r));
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
    default:
        reject(u, label, pdu, ERR_INVALID_COMMAND);
        return;
    }
}

} /* namespace */

void btc_avrcp_sink_opened(btc_upper_t *u)
{
    u->avrcp_events = 0u;
    u->avrcp_regs   = 0u;
    const uint8_t p[1] = { CAP_EVENTS };
    send_vendor(u, next_label(u), false, CTYPE_STATUS, PDU_GET_CAPABILITIES, p, 1u);
}

void btc_avrcp_sink_on_pdu(btc_upper_t *u, const uint8_t *p, uint16_t len)
{
    if (len < 3u) {
        return;
    }
    const uint8_t label  = (uint8_t)(p[0] >> 4);
    const bool    single = ((p[0] >> 2) & 0x03u) == 0u;
    const bool    rsp    = (p[0] & 0x02u) != 0u;
    if (!single) {
        return; /* AVCTP fragments: not taken */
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

void btc_avrcp_sink_volume_changed(btc_upper_t *u)
{
    if (!u->vol_notify_pending) {
        return;
    }
    u->vol_notify_pending = false;
    const uint8_t r[2] = { EVT_VOLUME_CHANGED, u->current_vol_7bit };
    send_vendor(u, u->vol_notify_label, true, RSP_CHANGED, PDU_REGISTER_NOTIFICATION, r, sizeof(r));
}

extern "C" bool btc_upper_avrcp_key(btc_upper_t *u, bt_classic_media_cmd_t key)
{
    if (!u || (unsigned)key == 0u || (unsigned)key >= sizeof(kKeyOp)) {
        return false;
    }
    uint8_t f[8] = { (uint8_t)(next_label(u) << 4), 0x11u, 0x0Eu, CTYPE_CONTROL, SUBUNIT_PANEL, OP_PASSTHROUGH,
                     kKeyOp[key], 0x00u };
    if (!btc_upper_avctp_send(u, f, sizeof(f))) {
        return false;
    }
    f[0] = (uint8_t)(next_label(u) << 4);
    f[6] = (uint8_t)(kKeyOp[key] | 0x80u); /* released */
    return btc_upper_avctp_send(u, f, sizeof(f));
}

extern "C" bool btc_upper_avrcp_get_track(btc_upper_t *u)
{
    return u != nullptr && u->role == BTC_UPPER_SINK && ct_get_track(u);
}
