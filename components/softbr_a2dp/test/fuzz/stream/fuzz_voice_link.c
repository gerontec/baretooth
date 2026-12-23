/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for src/voice_link.c on top of rfcomm.c and hfp.c, driven as softbr_voice.c
 * drives it (including SDP attribute list parsing, RFCOMM setup, HFP/HSP SLC and codec negotiation).
 *
 * Caller contract (from softbr_voice.c and btc_l2cap_avdtp.cpp):
 * - Single-threaded: voice_link_init, optional voice_link_set_codecs / voice_link_set_hsp_only,
 *   then voice_link_connect / _disconnect / _down / _tick / _audio_state and L2CAP/SDP callbacks.
 * - voice_link_on_sdp receives SDP attribute lists of at most BTC_SDP_ANSWER_MAX (512 bytes), or
 *   NULL with len 0 on SDP failure.
 * - voice_link_on_l2cap reports open/close with negotiated MTU (48..672 when open, 0 when closed).
 * - voice_link_on_pdu receives one L2CAP PDU from PSM 0x0003 (at most 1020 bytes).
 * - Event callback matches softbr_voice.c: reacts to HFP_EV_AUDIO_REQ, HFP_EV_ANSWER, HFP_EV_HANGUP,
 *   HFP_EV_BUTTON; audio callback can either accept or report mSBC failure via hfp_ag_codec_failed.
 * - Each peer SDP buffer and RFCOMM PDU is copied into a heap buffer of exact length for ASan.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "voice_link.h"

#define MAX_SDP_LEN  512u
#define MAX_PDU_LEN  1020u
#define MAX_STEPS    256u

typedef struct {
    const uint8_t *p;
    size_t         n;
    size_t         off;
} reader_t;

static bool rd_u8(reader_t *r, uint8_t *out)
{
    if (r->off >= r->n) {
        return false;
    }
    *out = r->p[r->off++];
    return true;
}

static bool rd_u16(reader_t *r, uint16_t *out)
{
    if (r->off + 2u > r->n) {
        return false;
    }
    *out = (uint16_t)((uint16_t)r->p[r->off] | ((uint16_t)r->p[r->off + 1u] << 8));
    r->off += 2u;
    return true;
}

static bool rd_bytes(reader_t *r, uint8_t *dst, size_t len)
{
    if (r->off + len > r->n) {
        return false;
    }
    if (len > 0u) {
        memcpy(dst, &r->p[r->off], len);
        r->off += len;
    }
    return true;
}

typedef struct {
    voice_link_t vl;
    bool         fail_sdp;
    bool         fail_l2cap_open;
    bool         block_l2cap_send;
    bool         fail_msbc;
    bool         audio_up;
    uint16_t     last_sdp_uuid;
    uint8_t      last_codec;
    uint32_t     tx_pdus;
    uint32_t     events;
    unsigned     cb_depth;
} vl_ctx_t;

static bool op_sdp_query(void *ctx, uint16_t uuid)
{
    vl_ctx_t *c = (vl_ctx_t *)ctx;
    c->last_sdp_uuid = uuid;
    return !c->fail_sdp;
}

static bool op_l2cap_open(void *ctx)
{
    vl_ctx_t *c = (vl_ctx_t *)ctx;
    return !c->fail_l2cap_open;
}

static bool op_l2cap_send(void *ctx, const uint8_t *p, uint16_t len)
{
    vl_ctx_t *c = (vl_ctx_t *)ctx;
    if (c->block_l2cap_send) {
        return false;
    }
    if (len > 0u && p != NULL) {
        volatile uint8_t touch = (uint8_t)(p[0] ^ p[len - 1u]);
        (void)touch;
    }
    c->tx_pdus++;
    return true;
}

static void op_l2cap_close(void *ctx)
{
    (void)ctx;
}

static void op_audio(void *ctx, bool up, uint8_t codec)
{
    vl_ctx_t *c = (vl_ctx_t *)ctx;
    if (c->cb_depth >= 4u) {
        return;
    }
    c->cb_depth++;
    if (up) {
        c->last_codec = codec ? codec : HFP_CODEC_CVSD;
        if (c->fail_msbc && c->last_codec == HFP_CODEC_MSBC) {
            /* Mirrors softbr_voice.c sync_failed() on eSCO refusal for mSBC. */
            (void)hfp_ag_codec_failed(&c->vl.hfp, HFP_CODEC_MSBC);
        }
    } else {
        c->audio_up = false;
    }
    c->cb_depth--;
}

static void op_event(void *ctx, hfp_event_t ev, int value, const char *text)
{
    vl_ctx_t *c = (vl_ctx_t *)ctx;
    (void)value;
    if (text != NULL) {
        volatile size_t l = strlen(text);
        (void)l;
    }
    c->events++;
    if (c->cb_depth >= 4u) {
        return;
    }
    c->cb_depth++;
    /* Mirrors softbr_voice.c op_event(). */
    switch (ev) {
    case HFP_EV_AUDIO_REQ:
        (void)hfp_audio_connect(&c->vl.hfp);
        break;
    case HFP_EV_ANSWER:
        (void)hfp_ag_answered(&c->vl.hfp);
        break;
    case HFP_EV_HANGUP:
        (void)hfp_ag_ended(&c->vl.hfp);
        break;
    case HFP_EV_BUTTON:
        if (!c->audio_up) {
            (void)hfp_audio_connect(&c->vl.hfp);
        } else {
            (void)hfp_audio_disconnect(&c->vl.hfp);
        }
        break;
    default:
        break;
    }
    c->cb_depth--;
}

static void feed_pdu_exact(voice_link_t *vl, const uint8_t *buf, uint16_t len)
{
    if (len == 0u) {
        uint8_t *z = (uint8_t *)malloc(1u);
        if (z) {
            voice_link_on_pdu(vl, z, 0u);
            free(z);
        }
        return;
    }
    uint8_t *heap = (uint8_t *)malloc(len);
    if (!heap) {
        return;
    }
    memcpy(heap, buf, len);
    voice_link_on_pdu(vl, heap, len);
    free(heap);
}

static void feed_sdp_exact(voice_link_t *vl, uint16_t uuid, const uint8_t *buf, uint16_t len)
{
    if (len == 0u) {
        voice_link_on_sdp(vl, uuid, NULL, 0u);
        return;
    }
    uint8_t *heap = (uint8_t *)malloc(len);
    if (!heap) {
        return;
    }
    memcpy(heap, buf, len);
    voice_link_on_sdp(vl, uuid, heap, len);
    /* Also probe voice_sdp_find directly on arbitrary SDP lists. */
    uint8_t ch = 0u;
    uint16_t ver = 0u, feat = 0u;
    (void)voice_sdp_find(heap, len, uuid, &ch, &ver, &feat);
    free(heap);
}

static void send_rfcomm_frame(voice_link_t *vl, uint8_t addr, uint8_t ctl, int credits, const uint8_t *info,
                              uint16_t info_len)
{
    if (info_len > RFCOMM_N1_MAX) {
        info_len = RFCOMM_N1_MAX;
    }
    const uint16_t total = (uint16_t)(3u + (credits >= 0 ? 1u : 0u) + info_len + 1u);
    uint8_t *heap = (uint8_t *)malloc(total);
    if (!heap) {
        return;
    }
    uint16_t at = 0u;
    heap[at++] = addr;
    heap[at++] = (uint8_t)(ctl | (credits >= 0 ? 0x10u : 0u));
    heap[at++] = (uint8_t)((info_len << 1) | 1u);
    const uint16_t fcs_n = ((ctl & 0xEFu) == 0xEFu) ? 2u : 3u;
    if (credits >= 0) {
        heap[at++] = (uint8_t)credits;
    }
    if (info_len > 0u && info != NULL) {
        memcpy(&heap[at], info, info_len);
        at = (uint16_t)(at + info_len);
    }
    heap[at++] = rfcomm_fcs(heap, fcs_n);
    voice_link_on_pdu(vl, heap, at);
    free(heap);
}

static void send_at_over_dlc(voice_link_t *vl, const uint8_t *at, uint16_t len)
{
    if (vl->dlci == 0u) {
        return;
    }
    const uint8_t addr = (uint8_t)((vl->dlci << 2) | (vl->rf.initiator ? 0x01u : 0x03u));
    bool credit_flow = false;
    for (unsigned i = 0u; i < RFCOMM_MAX_DLC; i++) {
        if (vl->rf.dlc[i].state != RFCOMM_DLC_CLOSED && vl->rf.dlc[i].dlci == vl->dlci) {
            credit_flow = vl->rf.dlc[i].credit_flow;
            break;
        }
    }
    uint16_t off = 0u;
    while (off < len) {
        uint16_t chunk = (uint16_t)(len - off);
        if (chunk > RFCOMM_N1_MAX) {
            chunk = RFCOMM_N1_MAX;
        }
        send_rfcomm_frame(vl, addr, 0xEFu, credit_flow ? 4 : -1, &at[off], chunk);
        off = (uint16_t)(off + chunk);
    }
}

/* Minimal valid SDP AttributeLists response for uuid and RFCOMM server channel ch. */
static uint16_t build_sdp_record(uint8_t out[64], uint16_t uuid, uint8_t ch)
{
    const uint8_t rec[] = {
        0x35u, 0x26u,                               /* Sequence (record, 38 bytes) */
        0x09u, 0x00u, 0x01u,                        /* Attr 0x0001 ServiceClassIDList */
        0x35u, 0x03u, 0x19u, (uint8_t)(uuid >> 8), (uint8_t)uuid,
        0x09u, 0x00u, 0x04u,                        /* Attr 0x0004 ProtocolDescriptorList */
        0x35u, 0x0Cu,
        0x35u, 0x03u, 0x19u, 0x01u, 0x00u,          /* (L2CAP) */
        0x35u, 0x05u, 0x19u, 0x00u, 0x03u, 0x08u, ch, /* (RFCOMM, ch) */
        0x09u, 0x00u, 0x09u,                        /* Attr 0x0009 ProfileDescriptorList */
        0x35u, 0x08u, 0x35u, 0x06u, 0x19u, (uint8_t)(uuid >> 8), (uint8_t)uuid, 0x09u, 0x01u, 0x08u,
    };
    out[0] = 0x35u;
    out[1] = (uint8_t)sizeof(rec);
    memcpy(&out[2], rec, sizeof(rec));
    return (uint16_t)(2u + sizeof(rec));
}

static void setup_state(vl_ctx_t *c, uint8_t mode)
{
    const voice_side_t side = (mode & 1u) ? VOICE_SIDE_HF : VOICE_SIDE_AG;
    const bool hsp_only = (mode & 2u) != 0u;
    const bool wide_band = (mode & 4u) == 0u;
    const voice_link_ops_t ops = {
        .ctx         = c,
        .sdp_query   = op_sdp_query,
        .l2cap_open  = op_l2cap_open,
        .l2cap_send  = op_l2cap_send,
        .l2cap_close = op_l2cap_close,
        .audio       = op_audio,
        .event       = op_event,
    };
    voice_link_init(&c->vl, side, &ops);
    voice_link_set_codecs(&c->vl, (uint8_t)((1u << HFP_CODEC_CVSD) | (wide_band ? (1u << HFP_CODEC_MSBC) : 0u)));
    voice_link_set_hsp_only(&c->vl, hsp_only);

    const uint8_t st = (uint8_t)((mode >> 3) % 5u);
    if (st == 0u) {
        return; /* IDLE */
    }
    if (st == 1u) {
        (void)voice_link_connect(&c->vl);
        return; /* SDP query out */
    }
    /* Drive through SDP + L2CAP + RFCOMM as initiator. */
    (void)voice_link_connect(&c->vl);
    uint8_t sdp[64];
    const uint8_t peer_ch = (side == VOICE_SIDE_AG) ? (hsp_only ? VOICE_CH_HSP_HS : VOICE_CH_HFP_HF)
                                                    : (hsp_only ? VOICE_CH_HSP_AG : VOICE_CH_HFP_AG);
    const uint16_t sdp_len = build_sdp_record(sdp, c->last_sdp_uuid, peer_ch);
    feed_sdp_exact(&c->vl, c->last_sdp_uuid, sdp, sdp_len);
    voice_link_on_l2cap(&c->vl, true, true, 672u);
    if (st == 2u) {
        return; /* L2CAP up, RFCOMM SABM on DLCI 0 out */
    }
    /* Complete RFCOMM mux + PN + SABM + MSC. */
    const uint8_t dlci = (uint8_t)(peer_ch << 1);
    const uint8_t addr = (uint8_t)((dlci << 2) | 0x03u);
    send_rfcomm_frame(&c->vl, 0x03u, 0x73u, -1, NULL, 0u); /* UA DLCI 0 */
    const uint8_t pn_rsp[] = { 0x81u, 0x11u, dlci, 0xE0u, 0x07u, 0x00u, 0x7Fu, 0x00u, 0x00u, 0x07u };
    send_rfcomm_frame(&c->vl, 0x01u, 0xEFu, -1, pn_rsp, (uint16_t)sizeof(pn_rsp));
    send_rfcomm_frame(&c->vl, addr, 0x73u, -1, NULL, 0u); /* UA DLC */
    const uint8_t msc_cmd[] = { 0xE3u, 0x05u, addr, 0x8Du };
    send_rfcomm_frame(&c->vl, 0x01u, 0xEFu, -1, msc_cmd, (uint16_t)sizeof(msc_cmd));
    if (st == 3u) {
        return; /* DLC open, HFP started, before SLC */
    }
    /* st == 4: establish HFP SLC (HSP is already SLC). */
    if (!hsp_only) {
        if (side == VOICE_SIDE_AG) {
            const char *slc = "AT+BRSF=180\rAT+BAC=1,2\rAT+CIND=?\rAT+CIND?\rAT+CMER=3,0,0,1\r";
            send_at_over_dlc(&c->vl, (const uint8_t *)slc, (uint16_t)strlen(slc));
        } else {
            const char *r1 = "\r\n+BRSF: 864\r\n\r\nOK\r\n";
            const char *r2 = "\r\nOK\r\n";
            const char *r3 = "\r\n+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3))\r\n\r\nOK\r\n";
            const char *r4 = "\r\n+CIND: 1,0,0\r\n\r\nOK\r\n";
            send_at_over_dlc(&c->vl, (const uint8_t *)r1, (uint16_t)strlen(r1));
            send_at_over_dlc(&c->vl, (const uint8_t *)r2, (uint16_t)strlen(r2));
            send_at_over_dlc(&c->vl, (const uint8_t *)r3, (uint16_t)strlen(r3));
            send_at_over_dlc(&c->vl, (const uint8_t *)r4, (uint16_t)strlen(r4));
            send_at_over_dlc(&c->vl, (const uint8_t *)r2, (uint16_t)strlen(r2));
        }
    }
}

static uint16_t pick_uuid(const vl_ctx_t *c, uint8_t sel)
{
    static const uint16_t kUuids[4] = {
        VOICE_UUID_HFP_HF, VOICE_UUID_HSP_HS, VOICE_UUID_HFP_AG, VOICE_UUID_HSP_AG,
    };
    if ((sel & 4u) == 0u && c->last_sdp_uuid != 0u) {
        return c->last_sdp_uuid;
    }
    return kUuids[sel & 3u];
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!data || size < 1u) {
        return 0;
    }
    reader_t rd = { data, size, 0u };
    uint8_t mode = 0u;
    (void)rd_u8(&rd, &mode);

    vl_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    setup_state(&ctx, mode);

    for (unsigned step = 0u; step < MAX_STEPS && rd.off < rd.n; step++) {
        uint8_t op = 0u;
        if (!rd_u8(&rd, &op)) {
            break;
        }
        switch (op % 9u) {
        case 0u: {
            /* Peer SDP result. */
            uint8_t usel = 0u;
            uint16_t len = 0u;
            if (!rd_u8(&rd, &usel) || !rd_u16(&rd, &len)) {
                return 0;
            }
            if (len > MAX_SDP_LEN) {
                len = MAX_SDP_LEN;
            }
            if (rd.off + len > rd.n) {
                len = (uint16_t)(rd.n - rd.off);
            }
            uint8_t buf[MAX_SDP_LEN];
            if (!rd_bytes(&rd, buf, len)) {
                return 0;
            }
            feed_sdp_exact(&ctx.vl, pick_uuid(&ctx, usel), buf, len);
            break;
        }
        case 1u: {
            /* L2CAP channel open/close. */
            uint8_t flags = 0u;
            uint16_t mtu = 0u;
            if (!rd_u8(&rd, &flags) || !rd_u16(&rd, &mtu)) {
                return 0;
            }
            const bool open = (flags & 1u) != 0u;
            const bool ours = (flags & 2u) != 0u;
            const uint16_t m = open ? (uint16_t)(48u + (mtu % 625u)) : 0u;
            voice_link_on_l2cap(&ctx.vl, open, ours, m);
            break;
        }
        case 2u: {
            /* Raw RFCOMM PDU. */
            uint16_t len = 0u;
            if (!rd_u16(&rd, &len)) {
                return 0;
            }
            if (len > MAX_PDU_LEN) {
                len = MAX_PDU_LEN;
            }
            if (rd.off + len > rd.n) {
                len = (uint16_t)(rd.n - rd.off);
            }
            uint8_t buf[MAX_PDU_LEN];
            if (!rd_bytes(&rd, buf, len)) {
                return 0;
            }
            feed_pdu_exact(&ctx.vl, buf, len);
            break;
        }
        case 3u: {
            /* RFCOMM PDU with valid FCS computed by the target. */
            uint16_t len = 0u;
            if (!rd_u16(&rd, &len)) {
                return 0;
            }
            if (len > MAX_PDU_LEN) {
                len = MAX_PDU_LEN;
            }
            if (rd.off + len > rd.n) {
                len = (uint16_t)(rd.n - rd.off);
            }
            uint8_t buf[MAX_PDU_LEN];
            if (!rd_bytes(&rd, buf, len)) {
                return 0;
            }
            if (len >= 4u) {
                const bool uih = (buf[1] & 0xEFu) == 0xEFu;
                const uint16_t fcs_n = uih ? 2u : ((buf[2] & 1u) ? 3u : (len >= 5u ? 4u : 3u));
                buf[len - 1u] = rfcomm_fcs(buf, fcs_n);
            }
            feed_pdu_exact(&ctx.vl, buf, len);
            break;
        }
        case 4u: {
            /* AT bytes encapsulated into valid RFCOMM UIH frame(s) on the active DLC. */
            uint8_t len = 0u;
            if (!rd_u8(&rd, &len)) {
                return 0;
            }
            if (rd.off + len > rd.n) {
                len = (uint8_t)(rd.n - rd.off);
            }
            uint8_t buf[256];
            if (!rd_bytes(&rd, buf, len)) {
                return 0;
            }
            send_at_over_dlc(&ctx.vl, buf, len);
            break;
        }
        case 5u: {
            uint8_t ticks = 0u;
            if (!rd_u8(&rd, &ticks)) {
                return 0;
            }
            const unsigned n = (unsigned)(ticks % 45u) + 1u;
            for (unsigned i = 0u; i < n; i++) {
                voice_link_tick(&ctx.vl);
            }
            break;
        }
        case 6u: {
            uint8_t sub = 0u;
            if (!rd_u8(&rd, &sub)) {
                return 0;
            }
            switch (sub % 3u) {
            case 0u:
                (void)voice_link_connect(&ctx.vl);
                break;
            case 1u:
                voice_link_disconnect(&ctx.vl);
                break;
            default:
                voice_link_down(&ctx.vl);
                ctx.audio_up = false;
                break;
            }
            break;
        }
        case 7u: {
            uint8_t cfg = 0u;
            if (!rd_u8(&rd, &cfg)) {
                return 0;
            }
            ctx.fail_sdp         = (cfg & 0x01u) != 0u;
            ctx.fail_l2cap_open  = (cfg & 0x02u) != 0u;
            ctx.block_l2cap_send = (cfg & 0x04u) != 0u;
            ctx.fail_msbc        = (cfg & 0x08u) != 0u;
            if ((cfg & 0x10u) != 0u) {
                ctx.audio_up = (cfg & 0x20u) != 0u;
                voice_link_audio_state(&ctx.vl, ctx.audio_up);
            }
            if ((cfg & 0x40u) != 0u && ctx.vl.dlci != 0u) {
                (void)hfp_ag_codec_failed(&ctx.vl.hfp, HFP_CODEC_MSBC);
            }
            break;
        }
        case 8u: {
            /* Local HFP actions as softbr_voice.c h_work() calls them. */
            uint8_t sub = 0u;
            if (!rd_u8(&rd, &sub)) {
                return 0;
            }
            if (ctx.vl.dlci == 0u) {
                break;
            }
            hfp_t *h = &ctx.vl.hfp;
            switch (sub % 8u) {
            case 0u:
                (void)hfp_audio_connect(h);
                break;
            case 1u:
                (void)hfp_audio_disconnect(h);
                break;
            case 2u:
                (void)hfp_ag_incoming(h, "5551234");
                break;
            case 3u:
                (void)hfp_ag_outgoing(h);
                break;
            case 4u:
                (void)(hfp_is_ag(h) ? hfp_ag_answered(h) : hfp_hf_answer(h));
                break;
            case 5u:
                (void)(hfp_is_ag(h) ? hfp_ag_ended(h) : hfp_hf_hangup(h));
                break;
            case 6u:
                (void)hfp_set_speaker(h, (uint8_t)(sub >> 4));
                break;
            default:
                (void)hfp_set_mic(h, (uint8_t)(sub >> 4));
                break;
            }
            (void)voice_link_slc(&ctx.vl);
            break;
        }
        default:
            break;
        }
    }
    return 0;
}
