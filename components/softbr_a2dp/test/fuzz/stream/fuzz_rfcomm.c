/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for src/rfcomm.c (RFCOMM 1.2 over TS 07.10 basic option).
 *
 * Caller contract (from voice_link.c and btc_l2cap_avdtp.cpp):
 * - Single-threaded: rfcomm_init is called first, then any sequence of rfcomm_l2cap_open,
 *   rfcomm_l2cap_closed, rfcomm_input, rfcomm_tick, rfcomm_connect, rfcomm_write,
 *   rfcomm_disconnect, rfcomm_close_session.
 * - rfcomm_input receives one L2CAP PDU from PSM 0x0003. On the baseband link the reassembly
 *   ceiling is BR_ACL_RX_REASM_MAX (1024 bytes) minus the 4-byte L2CAP header (1020 bytes).
 * - rfcomm_l2cap_open receives initiator (bool) and peer_mtu (L2CAP negotiated MTU, >= 48 in
 *   Core Spec; any uint16_t is tolerated by our_n1).
 * - rfcomm_connect receives a server channel in 1..30 (out-of-range values return false).
 * - Each peer frame is copied into a heap buffer of exact length before rfcomm_input so ASan
 *   catches any read past the end.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "rfcomm.h"

#define RFCOMM_MAX_L2CAP_PDU 1020u
#define MAX_STEPS            256u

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
    bool     tx_blocked;
    uint8_t  accept_mask;
    uint8_t  last_open_dlci;
    uint32_t tx_frames;
    uint32_t rx_bytes;
} rf_ctx_t;

static bool cb_send(void *ctx, const uint8_t *frame, uint16_t len)
{
    rf_ctx_t *c = (rf_ctx_t *)ctx;
    if (c->tx_blocked) {
        return false;
    }
    if (len > 0u && frame != NULL) {
        /* Read first and last byte so ASan verifies the frame buffer is valid. */
        volatile uint8_t touch = (uint8_t)(frame[0] ^ frame[len - 1u]);
        (void)touch;
    }
    c->tx_frames++;
    return true;
}

static bool cb_accept(void *ctx, uint8_t server_channel)
{
    rf_ctx_t *c = (rf_ctx_t *)ctx;
    if (server_channel == 0u || server_channel > 30u) {
        return false;
    }
    if (c->accept_mask == 0u) {
        return true;
    }
    return ((c->accept_mask >> ((server_channel - 1u) & 7u)) & 1u) != 0u;
}

static void cb_open(void *ctx, uint8_t dlci, bool ok)
{
    rf_ctx_t *c = (rf_ctx_t *)ctx;
    if (ok) {
        c->last_open_dlci = dlci;
    }
}

static void cb_close(void *ctx, uint8_t dlci)
{
    rf_ctx_t *c = (rf_ctx_t *)ctx;
    if (c->last_open_dlci == dlci) {
        c->last_open_dlci = 0u;
    }
}

static void cb_data(void *ctx, uint8_t dlci, const uint8_t *p, uint16_t len)
{
    rf_ctx_t *c = (rf_ctx_t *)ctx;
    (void)dlci;
    if (len > 0u && p != NULL) {
        volatile uint8_t touch = (uint8_t)(p[0] ^ p[len - 1u]);
        (void)touch;
    }
    c->rx_bytes += len;
}

static void cb_session(void *ctx, bool up)
{
    (void)ctx;
    (void)up;
}

static void feed_exact(rfcomm_t *rf, const uint8_t *buf, uint16_t len)
{
    if (len == 0u) {
        uint8_t *z = (uint8_t *)malloc(1u);
        if (z) {
            rfcomm_input(rf, z, 0u);
            free(z);
        }
        return;
    }
    uint8_t *heap = (uint8_t *)malloc(len);
    if (!heap) {
        return;
    }
    memcpy(heap, buf, len);
    rfcomm_input(rf, heap, len);
    free(heap);
}

/* Build a valid TS 07.10 frame with exact length encoding and computed FCS. */
static void feed_built_frame(rfcomm_t *rf, uint8_t addr, uint8_t ctl, bool has_credits, uint8_t credits,
                             bool force_len2, const uint8_t *info, uint16_t info_len)
{
    if (info_len > RFCOMM_MAX_L2CAP_PDU - 6u) {
        info_len = (uint16_t)(RFCOMM_MAX_L2CAP_PDU - 6u);
    }
    const bool two_len = force_len2 || info_len > 127u;
    const uint16_t total = (uint16_t)(2u + (two_len ? 2u : 1u) + (has_credits ? 1u : 0u) + info_len + 1u);
    uint8_t *heap = (uint8_t *)malloc(total);
    if (!heap) {
        return;
    }
    uint16_t at = 0u;
    heap[at++] = addr;
    heap[at++] = ctl;
    if (!two_len) {
        heap[at++] = (uint8_t)((info_len << 1) | 1u);
    } else {
        heap[at++] = (uint8_t)((info_len << 1) & 0xFEu);
        heap[at++] = (uint8_t)(info_len >> 7);
    }
    const uint16_t fcs_n = ((ctl & 0xEFu) == 0xEFu) ? 2u : at;
    if (has_credits) {
        heap[at++] = credits;
    }
    if (info_len > 0u && info != NULL) {
        memcpy(&heap[at], info, info_len);
        at = (uint16_t)(at + info_len);
    }
    heap[at++] = rfcomm_fcs(heap, fcs_n);
    rfcomm_input(rf, heap, at);
    free(heap);
}

static void setup_state(rfcomm_t *rf, rf_ctx_t *ctx, uint8_t mode)
{
    const rfcomm_ops_t ops = { ctx, cb_send, cb_accept, cb_open, cb_close, cb_data, cb_session };
    rfcomm_init(rf, &ops);
    const uint8_t st = (uint8_t)(mode % 6u);
    if (st == 0u) {
        return; /* idle, L2CAP closed */
    }
    if (st == 1u) {
        rfcomm_l2cap_open(rf, false, 672u);
        return; /* L2CAP open as responder */
    }
    if (st == 2u) {
        rfcomm_l2cap_open(rf, true, 672u);
        (void)rfcomm_connect(rf, 1u);
        return; /* initiator, SABM on DLCI 0 sent */
    }
    if (st == 3u) {
        rfcomm_l2cap_open(rf, false, 672u);
        feed_built_frame(rf, 0x03u, 0x3Fu, false, 0u, false, NULL, 0u); /* SABM DLCI 0 */
        return; /* multiplexer up */
    }
    if (st == 4u) {
        /* Responder, mux up, PN with credits, SABM DLCI 2, MSC -> DLC open with credit flow. */
        rfcomm_l2cap_open(rf, false, 672u);
        feed_built_frame(rf, 0x03u, 0x3Fu, false, 0u, false, NULL, 0u);
        const uint8_t pn[] = { 0x83u, 0x11u, 0x02u, 0xF0u, 0x00u, 0x00u, 0x7Fu, 0x00u, 0x00u, 0x04u };
        feed_built_frame(rf, 0x03u, 0xEFu, false, 0u, false, pn, (uint16_t)sizeof(pn));
        feed_built_frame(rf, 0x0Bu, 0x3Fu, false, 0u, false, NULL, 0u);
        const uint8_t msc[] = { 0xE3u, 0x05u, 0x0Bu, 0x8Du };
        feed_built_frame(rf, 0x03u, 0xEFu, false, 0u, false, msc, (uint16_t)sizeof(msc));
        return;
    }
    /* st == 5: small MTU (48), DLC 2 open without PN/credits. */
    rfcomm_l2cap_open(rf, false, 48u);
    feed_built_frame(rf, 0x03u, 0x3Fu, false, 0u, false, NULL, 0u);
    feed_built_frame(rf, 0x0Bu, 0x3Fu, false, 0u, false, NULL, 0u);
    const uint8_t msc[] = { 0xE3u, 0x05u, 0x0Bu, 0x8Du };
    feed_built_frame(rf, 0x03u, 0xEFu, false, 0u, false, msc, (uint16_t)sizeof(msc));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!data || size < 1u) {
        return 0;
    }
    reader_t rd = { data, size, 0u };
    uint8_t mode = 0u;
    (void)rd_u8(&rd, &mode);

    rfcomm_t rf;
    rf_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.accept_mask = (uint8_t)((mode & 0x80u) ? 0x0Fu : 0x00u);
    setup_state(&rf, &ctx, mode);

    for (unsigned step = 0u; step < MAX_STEPS && rd.off < rd.n; step++) {
        uint8_t op = 0u;
        if (!rd_u8(&rd, &op)) {
            break;
        }
        switch (op % 12u) {
        case 0u: {
            /* Raw peer frame (may have wrong FCS, bad length, short header). */
            uint16_t len = 0u;
            if (!rd_u16(&rd, &len)) {
                return 0;
            }
            if (len > RFCOMM_MAX_L2CAP_PDU) {
                len = RFCOMM_MAX_L2CAP_PDU;
            }
            if (rd.off + len > rd.n) {
                len = (uint16_t)(rd.n - rd.off);
            }
            uint8_t tmp[RFCOMM_MAX_L2CAP_PDU];
            if (!rd_bytes(&rd, tmp, len)) {
                return 0;
            }
            feed_exact(&rf, tmp, len);
            break;
        }
        case 1u: {
            /* Raw peer frame with valid FCS computed by the target. */
            uint16_t len = 0u;
            if (!rd_u16(&rd, &len)) {
                return 0;
            }
            if (len > RFCOMM_MAX_L2CAP_PDU) {
                len = RFCOMM_MAX_L2CAP_PDU;
            }
            if (rd.off + len > rd.n) {
                len = (uint16_t)(rd.n - rd.off);
            }
            uint8_t tmp[RFCOMM_MAX_L2CAP_PDU];
            if (!rd_bytes(&rd, tmp, len)) {
                return 0;
            }
            if (len >= 4u) {
                const bool uih = (tmp[1] & 0xEFu) == 0xEFu;
                const uint16_t fcs_n = uih ? 2u : ((tmp[2] & 1u) ? 3u : (len >= 5u ? 4u : 3u));
                tmp[len - 1u] = rfcomm_fcs(tmp, fcs_n);
            }
            feed_exact(&rf, tmp, len);
            break;
        }
        case 2u: {
            /* Framed peer packet with exact length field and valid FCS. */
            uint8_t addr = 0u, ctl = 0u, flags = 0u, cred = 0u;
            uint16_t info_len = 0u;
            if (!rd_u8(&rd, &addr) || !rd_u8(&rd, &ctl) || !rd_u8(&rd, &flags)) {
                return 0;
            }
            const bool has_cred = (flags & 1u) != 0u;
            const bool force2 = (flags & 2u) != 0u;
            if (has_cred && !rd_u8(&rd, &cred)) {
                return 0;
            }
            if ((flags & 4u) != 0u) {
                if (!rd_u16(&rd, &info_len)) {
                    return 0;
                }
            } else {
                uint8_t l8 = 0u;
                if (!rd_u8(&rd, &l8)) {
                    return 0;
                }
                info_len = l8;
            }
            if (info_len > RFCOMM_MAX_L2CAP_PDU - 6u) {
                info_len = (uint16_t)(RFCOMM_MAX_L2CAP_PDU - 6u);
            }
            if (rd.off + info_len > rd.n) {
                info_len = (uint16_t)(rd.n - rd.off);
            }
            uint8_t info[RFCOMM_MAX_L2CAP_PDU];
            if (!rd_bytes(&rd, info, info_len)) {
                return 0;
            }
            feed_built_frame(&rf, (uint8_t)(addr | 1u), ctl, has_cred, cred, force2, info, info_len);
            break;
        }
        case 3u: {
            /* Multiplexer control frame (DLCI 0 UIH with valid FCS) carrying fuzzed MCC bytes. */
            uint8_t flags = 0u, n8 = 0u;
            if (!rd_u8(&rd, &flags) || !rd_u8(&rd, &n8)) {
                return 0;
            }
            uint16_t n = n8;
            if (rd.off + n > rd.n) {
                n = (uint16_t)(rd.n - rd.off);
            }
            uint8_t mcc[256];
            if (!rd_bytes(&rd, mcc, n)) {
                return 0;
            }
            const uint8_t addr = (flags & 1u) ? 0x03u : 0x01u;
            feed_built_frame(&rf, addr, 0xEFu, false, 0u, (flags & 2u) != 0u, mcc, n);
            break;
        }
        case 4u: {
            /* Advance timer ticks. */
            uint8_t ticks = 0u;
            if (!rd_u8(&rd, &ticks)) {
                return 0;
            }
            const unsigned n = (unsigned)(ticks % 45u) + 1u;
            for (unsigned i = 0u; i < n; i++) {
                rfcomm_tick(&rf);
            }
            break;
        }
        case 5u: {
            /* Local open DLC. */
            uint8_t ch = 0u;
            if (!rd_u8(&rd, &ch)) {
                return 0;
            }
            (void)rfcomm_connect(&rf, (uint8_t)(ch % 32u));
            break;
        }
        case 6u: {
            /* Local write on a DLC. */
            uint8_t dlci = 0u, n8 = 0u;
            if (!rd_u8(&rd, &dlci) || !rd_u8(&rd, &n8)) {
                return 0;
            }
            uint16_t n = n8;
            if (rd.off + n > rd.n) {
                n = (uint16_t)(rd.n - rd.off);
            }
            uint8_t buf[256];
            if (!rd_bytes(&rd, buf, n)) {
                return 0;
            }
            const uint8_t target = (dlci == 0u && ctx.last_open_dlci != 0u) ? ctx.last_open_dlci : (uint8_t)(dlci & 0x3Fu);
            (void)rfcomm_write(&rf, target, buf, n);
            (void)rfcomm_is_open(&rf, target);
            break;
        }
        case 7u: {
            /* Local disconnect DLC. */
            uint8_t dlci = 0u;
            if (!rd_u8(&rd, &dlci)) {
                return 0;
            }
            const uint8_t target = (dlci == 0u && ctx.last_open_dlci != 0u) ? ctx.last_open_dlci : (uint8_t)(dlci & 0x3Fu);
            rfcomm_disconnect(&rf, target);
            break;
        }
        case 8u:
            rfcomm_close_session(&rf);
            break;
        case 9u: {
            uint8_t init = 0u;
            uint16_t mtu = 0u;
            if (!rd_u8(&rd, &init) || !rd_u16(&rd, &mtu)) {
                return 0;
            }
            rfcomm_l2cap_open(&rf, (init & 1u) != 0u, mtu);
            break;
        }
        case 10u:
            rfcomm_l2cap_closed(&rf);
            break;
        case 11u: {
            uint8_t cfg = 0u;
            if (!rd_u8(&rd, &cfg)) {
                return 0;
            }
            ctx.tx_blocked  = (cfg & 1u) != 0u;
            ctx.accept_mask = (uint8_t)(cfg >> 1);
            break;
        }
        default:
            break;
        }
    }
    return 0;
}
