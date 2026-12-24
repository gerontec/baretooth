/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * One voice link (see voice_link.h).
 */
#include "voice_link.h"

#include <string.h>

/* Ticks the L2CAP channel stays after its last DLC went, for the peer's DISC on DLCI 0. */
#define LINGER_TICKS 4u

/* ==== SDP data elements (Core Spec Vol 3 Part B 3) ==== */

typedef struct {
    uint8_t        type; /* 1 uint, 2 int, 3 UUID, 4 text, 5 bool, 6 sequence, 7 alternative, 8 URL */
    const uint8_t *body;
    uint32_t       len;
} de_t;

/* One element at p (before end): its type and body; returns the byte after it, NULL when it does not fit. */
static const uint8_t *de_next(const uint8_t *p, const uint8_t *end, de_t *e)
{
    if (!p || p >= end) {
        return NULL;
    }
    const uint8_t h = *p++;
    e->type = (uint8_t)(h >> 3);
    const uint8_t sz = (uint8_t)(h & 7u);
    uint32_t n = 0u;
    if (e->type == 0u) {
        n = 0u;
    } else if (sz <= 4u) {
        n = 1u << sz;
    } else {
        const unsigned lb = sz == 5u ? 1u : sz == 6u ? 2u : 4u;
        if ((size_t)(end - p) < lb) {
            return NULL;
        }
        for (unsigned i = 0; i < lb; i++) {
            n = (n << 8) | *p++;
        }
    }
    if ((size_t)(end - p) < n) {
        return NULL;
    }
    e->body = p;
    e->len  = n;
    return p + n;
}

static uint32_t de_uint(const de_t *e)
{
    uint32_t v = 0u;
    for (uint32_t i = 0; i < e->len && i < 4u; i++) {
        v = (v << 8) | e->body[i];
    }
    return v;
}

/* A UUID element as a 16-bit UUID: 16 and 32 bits, and 128 bits on the Bluetooth base UUID. 0: another UUID. */
static uint16_t de_uuid16(const de_t *e)
{
    static const uint8_t kBase[12] = { 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB };
    if (e->type != 3u) {
        return 0u;
    }
    if (e->len == 2u || e->len == 4u) {
        const uint32_t v = de_uint(e);
        return v > 0xFFFFu ? 0u : (uint16_t)v;
    }
    if (e->len == 16u && e->body[0] == 0u && e->body[1] == 0u && memcmp(&e->body[4], kBase, sizeof(kBase)) == 0) {
        return (uint16_t)((e->body[2] << 8) | e->body[3]);
    }
    return 0u;
}

static bool class_list_has(const de_t *list, uint16_t uuid)
{
    const uint8_t *p = list->body, *end = list->body + list->len;
    de_t e;
    while ((p = de_next(p, end, &e)) != NULL) {
        if (de_uuid16(&e) == uuid) {
            return true;
        }
        if (p >= end) {
            break;
        }
    }
    return false;
}

/* ProtocolDescriptorList: ( (L2CAP), (RFCOMM, channel) ): the channel, 0 none. */
static uint8_t rfcomm_channel_of(const de_t *list)
{
    const uint8_t *p = list->body, *end = list->body + list->len;
    de_t proto;
    while (p < end && (p = de_next(p, end, &proto)) != NULL) {
        if (proto.type != 6u) {
            continue;
        }
        const uint8_t *q = proto.body, *qe = proto.body + proto.len;
        de_t id, arg;
        q = de_next(q, qe, &id);
        if (!q || de_uuid16(&id) != VOICE_UUID_RFCOMM) {
            continue;
        }
        if (de_next(q, qe, &arg) && arg.type == 1u && arg.len == 1u && arg.body[0] >= 1u && arg.body[0] <= 30u) {
            return arg.body[0];
        }
    }
    return 0u;
}

static uint16_t profile_version_of(const de_t *list)
{
    const uint8_t *p = list->body, *end = list->body + list->len;
    de_t prof;
    while (p < end && (p = de_next(p, end, &prof)) != NULL) {
        if (prof.type != 6u) {
            continue;
        }
        const uint8_t *q = prof.body, *qe = prof.body + prof.len;
        de_t id, ver;
        q = de_next(q, qe, &id);
        if (q && de_next(q, qe, &ver) && ver.type == 1u && ver.len == 2u) {
            return (uint16_t)de_uint(&ver);
        }
    }
    return 0u;
}

bool voice_sdp_find(const uint8_t *lists, uint16_t len, uint16_t uuid, uint8_t *channel, uint16_t *version,
                    uint16_t *features)
{
    if (!lists || len == 0u) {
        return false;
    }
    de_t outer;
    if (!de_next(lists, lists + len, &outer) || outer.type != 6u) {
        return false;
    }
    const uint8_t *r = outer.body, *re = outer.body + outer.len;
    de_t rec;
    while (r < re && (r = de_next(r, re, &rec)) != NULL) {
        if (rec.type != 6u) {
            continue;
        }
        bool    cls_ok = false;
        uint8_t ch     = 0u;
        uint16_t ver = 0u, feat = 0u;
        const uint8_t *a = rec.body, *ae = rec.body + rec.len;
        de_t id, val;
        while (a < ae && (a = de_next(a, ae, &id)) != NULL && (a = de_next(a, ae, &val)) != NULL) {
            if (id.type != 1u || id.len != 2u) {
                continue;
            }
            switch (de_uint(&id)) {
            case 0x0001u:
                cls_ok = val.type == 6u && class_list_has(&val, uuid) &&
                         !(uuid == VOICE_UUID_HSP_HS && class_list_has(&val, VOICE_UUID_HSP_AG));
                break;
            case 0x0004u:
                if (val.type == 6u) {
                    ch = rfcomm_channel_of(&val);
                }
                break;
            case 0x0009u:
                if (val.type == 6u) {
                    ver = profile_version_of(&val);
                }
                break;
            case 0x0311u:
                if (val.type == 1u && val.len == 2u) {
                    feat = (uint16_t)de_uint(&val);
                }
                break;
            default:
                break;
            }
        }
        if (cls_ok && ch != 0u) {
            if (channel) {
                *channel = ch;
            }
            if (version) {
                *version = ver;
            }
            if (features) {
                *features = feat;
            }
            return true;
        }
    }
    return false;
}

/* ==== The link ==== */

static void ev(voice_link_t *v, hfp_event_t e, int value, const char *text)
{
    if (v->ops.event) {
        v->ops.event(v->ops.ctx, e, value, text ? text : "");
    }
}

static bool rf_send(void *ctx, const uint8_t *frame, uint16_t len)
{
    voice_link_t *v = (voice_link_t *)ctx;
    return v->ops.l2cap_send && v->ops.l2cap_send(v->ops.ctx, frame, len);
}

/* Which profile a channel of ours stands for, -1 none. */
static int profile_of_local(const voice_link_t *v, uint8_t ch)
{
    if (v->side == VOICE_SIDE_AG) {
        if (ch == VOICE_CH_HFP_AG && !v->hsp_only) {
            return HFP_ROLE_AG;
        }
        return ch == VOICE_CH_HSP_AG ? HFP_ROLE_HSP_AG : -1;
    }
    if (ch == VOICE_CH_HFP_HF && !v->hsp_only) {
        return HFP_ROLE_HF;
    }
    return ch == VOICE_CH_HSP_HS ? HFP_ROLE_HSP_HS : -1;
}

/* A DLC we opened: its DLCI names a server channel of the peer (RFCOMM 1.2 5.4: the session initiator's servers
 * are on the odd DLCIs). */
static bool dlci_is_ours(const voice_link_t *v, uint8_t dlci)
{
    return (dlci & 1u) == (v->rf.initiator ? 0u : 1u);
}

static bool rf_accept(void *ctx, uint8_t ch)
{
    voice_link_t *v = (voice_link_t *)ctx;
    const int prof = profile_of_local(v, ch);
    if (prof < 0 || v->dlci != 0u) {
        v->refused++;
        return false;
    }
    if (v->opening && v->side == VOICE_SIDE_HF) {
        v->refused++;
        return false; /* both sides connect at once: the hands-free side's DLC is kept (the AG takes it) */
    }
    if (v->opening) {
        /* both sides connect at once: the peer's DLC is taken, ours given up */
        v->opening         = false;
        v->rf.pending_open = 0u;
        for (unsigned i = 0; i < RFCOMM_MAX_DLC; i++) {
            const rfcomm_dlc_t *d = &v->rf.dlc[i];
            if ((d->state == RFCOMM_DLC_PN || d->state == RFCOMM_DLC_SABM) && dlci_is_ours(v, d->dlci)) {
                rfcomm_disconnect(&v->rf, d->dlci);
                break;
            }
        }
    }
    return true;
}

size_t voice_link_room(voice_link_t *v)
{
    return v->dlci != 0u ? rfcomm_room(&v->rf, v->dlci) : 0u;
}

static void hfp_send_cb(void *ctx, const uint8_t *p, size_t len)
{
    voice_link_t *v = (voice_link_t *)ctx;
    if (v->dlci != 0u) {
        (void)rfcomm_write(&v->rf, v->dlci, p, len);
    }
}

static void hfp_event_cb(void *ctx, hfp_event_t e, int value, const char *text)
{
    ev((voice_link_t *)ctx, e, value, text);
}

static void hfp_audio_cb(void *ctx, bool up, uint8_t codec)
{
    voice_link_t *v = (voice_link_t *)ctx;
    if (v->ops.audio) {
        v->ops.audio(v->ops.ctx, up, codec);
    }
}

static void start_hfp(voice_link_t *v, uint8_t dlci)
{
    const hfp_ops_t ops = { v, hfp_send_cb, hfp_event_cb, hfp_audio_cb };
    v->dlci     = dlci;
    v->state    = VOICE_LINK_UP;
    v->retries  = 0u;
    v->retry_in = 0u;
    hfp_init(&v->hfp, (hfp_role_t)v->profile, &ops);
    hfp_set_codecs(&v->hfp, v->codecs);
    if (v->ops.prepare) {
        v->ops.prepare(v->ops.ctx, &v->hfp);
    }
    hfp_connected(&v->hfp);
}

static void rf_on_open(void *ctx, uint8_t dlci, bool ok)
{
    voice_link_t *v = (voice_link_t *)ctx;
    if (v->opening && dlci_is_ours(v, dlci)) {
        v->opening = false;
        if (!ok) {
            if (v->dlci == 0u) {
                v->state  = VOICE_LINK_IDLE;
                v->linger = LINGER_TICKS;
                if (v->retries < VOICE_LINK_RETRIES) {
                    /* the peer was busy (its own attempt crossed ours, say): again a little later, the AG side
                     * later than the HF side */
                    v->retries++;
                    v->retry_in = v->side == VOICE_SIDE_HF ? 2u : 5u;
                    v->linger   = 0u;
                } else {
                    ev(v, HFP_EV_CONNECTED, -1, NULL);
                }
            }
            return;
        }
    }
    if (!ok || v->dlci != 0u) {
        if (ok && dlci != v->dlci) {
            rfcomm_disconnect(&v->rf, dlci); /* a second DLC: not needed */
        }
        return;
    }
    if (!dlci_is_ours(v, dlci)) {
        /* by the channel: a peer may have asked for two of ours at once */
        v->profile = (uint8_t)profile_of_local(v, rfcomm_server_channel(dlci)); /* one there is: rf_accept */
    }
    start_hfp(v, dlci);
}

static void dlc_lost(voice_link_t *v)
{
    if (v->dlci == 0u) {
        return;
    }
    v->dlci = 0u;
    hfp_disconnected(&v->hfp);
    v->state  = VOICE_LINK_IDLE;
    v->linger = LINGER_TICKS;
    ev(v, HFP_EV_CONNECTED, -1, NULL);
}

static void rf_on_close(void *ctx, uint8_t dlci)
{
    voice_link_t *v = (voice_link_t *)ctx;
    if (dlci == v->dlci) {
        dlc_lost(v);
    }
}

static void rf_on_data(void *ctx, uint8_t dlci, const uint8_t *p, uint16_t len)
{
    voice_link_t *v = (voice_link_t *)ctx;
    if (dlci == v->dlci) {
        hfp_input(&v->hfp, p, len);
    }
}

static void rf_on_session(void *ctx, bool up)
{
    voice_link_t *v = (voice_link_t *)ctx;
    if (!up) {
        dlc_lost(v);
        v->linger = LINGER_TICKS;
    }
}

void voice_link_init(voice_link_t *v, voice_side_t side, const voice_link_ops_t *ops)
{
    memset(v, 0, sizeof(*v));
    if (ops) {
        v->ops = *ops;
    }
    v->side   = (uint8_t)side;
    v->codecs = (uint8_t)((1u << HFP_CODEC_CVSD) | (1u << HFP_CODEC_MSBC));
    const rfcomm_ops_t rops = { v, rf_send, rf_accept, rf_on_open, rf_on_close, rf_on_data, rf_on_session };
    rfcomm_init(&v->rf, &rops);
}

void voice_link_set_codecs(voice_link_t *v, uint8_t mask)
{
    v->codecs = (uint8_t)(mask | (1u << HFP_CODEC_CVSD));
}

void voice_link_set_hsp_only(voice_link_t *v, bool hsp_only)
{
    v->hsp_only = hsp_only;
}

static uint16_t first_query(const voice_link_t *v)
{
    if (v->side == VOICE_SIDE_AG) {
        return v->hsp_only ? VOICE_UUID_HSP_HS : VOICE_UUID_HFP_HF;
    }
    return v->hsp_only ? VOICE_UUID_HSP_AG : VOICE_UUID_HFP_AG;
}

static bool link_start(voice_link_t *v)
{
    if (v->state != VOICE_LINK_IDLE || v->dlci != 0u || !v->ops.sdp_query) {
        return false;
    }
    v->query = first_query(v);
    if (!v->ops.sdp_query(v->ops.ctx, v->query)) {
        return false;
    }
    v->state = VOICE_LINK_SDP;
    return true;
}

bool voice_link_connect(voice_link_t *v)
{
    v->retries  = 0u;
    v->retry_in = 0u;
    return link_start(v);
}

static void open_dlc(voice_link_t *v)
{
    if (v->dlci != 0u) {
        return; /* the peer's DLC came first */
    }
    v->state   = VOICE_LINK_RFCOMM;
    v->opening = true;
    (void)rfcomm_connect(&v->rf, v->peer_channel);
}

void voice_link_on_sdp(voice_link_t *v, uint16_t uuid, const uint8_t *lists, uint16_t len)
{
    if (v->state != VOICE_LINK_SDP || uuid != v->query) {
        return;
    }
    uint8_t  ch = 0u;
    uint16_t ver = 0u, feat = 0u;
    if (!voice_sdp_find(lists, len, uuid, &ch, &ver, &feat)) {
        v->sdp_misses++;
        const uint16_t next = (uuid == VOICE_UUID_HFP_HF) ? VOICE_UUID_HSP_HS
                              : (uuid == VOICE_UUID_HFP_AG) ? VOICE_UUID_HSP_AG : 0u;
        if (next != 0u && v->ops.sdp_query && v->ops.sdp_query(v->ops.ctx, next)) {
            v->query = next;
            return;
        }
        v->state = VOICE_LINK_IDLE;
        ev(v, HFP_EV_CONNECTED, -1, NULL);
        return;
    }
    v->peer_channel      = ch;
    v->peer_version      = ver;
    v->peer_sdp_features = feat;
    v->profile           = (uint8_t)((uuid == VOICE_UUID_HFP_HF)   ? HFP_ROLE_AG
                                     : (uuid == VOICE_UUID_HSP_HS) ? HFP_ROLE_HSP_AG
                                     : (uuid == VOICE_UUID_HFP_AG) ? HFP_ROLE_HF
                                                                   : HFP_ROLE_HSP_HS);
    if (v->l2cap_up) {
        open_dlc(v);
        return;
    }
    v->state = VOICE_LINK_L2CAP;
    if (!v->ops.l2cap_open || !v->ops.l2cap_open(v->ops.ctx)) {
        v->state = VOICE_LINK_IDLE;
        ev(v, HFP_EV_CONNECTED, -1, NULL);
    }
}

void voice_link_on_l2cap(voice_link_t *v, bool open, bool ours, uint16_t mtu)
{
    if (!open) {
        const bool was = v->l2cap_up;
        v->l2cap_up = false;
        rfcomm_l2cap_closed(&v->rf);
        dlc_lost(v);
        v->linger = 0u;
        if (v->state != VOICE_LINK_IDLE && v->state != VOICE_LINK_SDP) {
            v->state = VOICE_LINK_IDLE;
            if (!was || v->dlci == 0u) {
                ev(v, HFP_EV_CONNECTED, -1, NULL);
            }
        }
        return;
    }
    v->l2cap_up = true;
    rfcomm_l2cap_open(&v->rf, ours, mtu);
    if (v->state == VOICE_LINK_L2CAP) {
        open_dlc(v);
    }
}

void voice_link_on_pdu(voice_link_t *v, const uint8_t *p, uint16_t len)
{
    rfcomm_input(&v->rf, p, len);
}

void voice_link_down(voice_link_t *v)
{
    const voice_link_ops_t ops = v->ops;
    const uint8_t side = v->side, codecs = v->codecs;
    const bool hsp = v->hsp_only;
    if (v->dlci != 0u) {
        hfp_disconnected(&v->hfp);
    }
    const bool had = v->state != VOICE_LINK_IDLE || v->dlci != 0u;
    voice_link_init(v, (voice_side_t)side, &ops);
    v->codecs   = codecs;
    v->hsp_only = hsp;
    if (had) {
        ev(v, HFP_EV_CONNECTED, -1, NULL);
    }
}

void voice_link_disconnect(voice_link_t *v)
{
    if (v->dlci != 0u) {
        rfcomm_disconnect(&v->rf, v->dlci);
    } else if (v->l2cap_up) {
        rfcomm_close_session(&v->rf);
        v->linger = LINGER_TICKS;
    }
}

void voice_link_tick(voice_link_t *v)
{
    if (v->retry_in != 0u && --v->retry_in == 0u && v->state == VOICE_LINK_IDLE && v->dlci == 0u) {
        if (v->l2cap_up && v->peer_channel != 0u) {
            open_dlc(v);
        } else if (!link_start(v)) {
            ev(v, HFP_EV_CONNECTED, -1, NULL);
        }
    }
    rfcomm_tick(&v->rf);
    if (v->dlci != 0u) {
        hfp_tick(&v->hfp);
    }
    if (v->linger != 0u && --v->linger == 0u && v->dlci == 0u && v->l2cap_up) {
        bool any = false;
        for (unsigned i = 0; i < RFCOMM_MAX_DLC; i++) {
            any = any || v->rf.dlc[i].state != RFCOMM_DLC_CLOSED;
        }
        if (!any) {
            if (v->rf.mux == 2u && v->rf.initiator) {
                rfcomm_close_session(&v->rf); /* the session's initiator closes it (RFCOMM 1.2 5.2) */
                v->linger = LINGER_TICKS;
            } else if (v->rf.mux == 0u && v->ops.l2cap_close) {
                v->ops.l2cap_close(v->ops.ctx);
            }
        }
    }
}

void voice_link_audio_state(voice_link_t *v, bool on)
{
    if (v->dlci != 0u) {
        hfp_audio_state(&v->hfp, on);
    }
}

bool voice_link_slc(const voice_link_t *v)
{
    return v->dlci != 0u && v->hfp.slc;
}
