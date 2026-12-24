/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * RFCOMM 1.2 over TS 07.10 basic option (see rfcomm.h).
 */
#include "rfcomm.h"

#include <string.h>

/* Frame types (control field, P/F bit clear) and the P/F bit (TS 07.10 5.2.1.3). */
enum {
    CTL_SABM = 0x2Fu,
    CTL_UA   = 0x63u,
    CTL_DM   = 0x0Fu,
    CTL_DISC = 0x43u,
    CTL_UIH  = 0xEFu,
    CTL_PF   = 0x10u,
};

/* Multiplexer control command types (TS 07.10 5.4.6.3, RFCOMM 1.2 5.5). */
enum {
    MCC_PN    = 0x20u,
    MCC_TEST  = 0x08u,
    MCC_FCON  = 0x28u,
    MCC_FCOFF = 0x18u,
    MCC_MSC   = 0x38u,
    MCC_NSC   = 0x04u,
    MCC_RPN   = 0x24u,
    MCC_RLS   = 0x14u,
};

enum { MUX_DOWN = 0, MUX_SABM, MUX_UP, MUX_DISC };

/* MSC signals we send: EA, RTC, RTR, DV (ready, no flow control, data valid). */
#define MSC_SIGNALS 0x8Du

uint8_t rfcomm_fcs(const uint8_t *p, size_t n)
{
    uint8_t crc = 0xFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1u) ? (uint8_t)((crc >> 1) ^ 0xE0u) : (uint8_t)(crc >> 1);
        }
    }
    return (uint8_t)(0xFFu - crc);
}

uint8_t rfcomm_server_channel(uint8_t dlci)
{
    return (uint8_t)(dlci >> 1);
}

static uint8_t cr_cmd(const rfcomm_t *r)
{
    return r->initiator ? 1u : 0u;
}

static uint8_t cr_rsp(const rfcomm_t *r)
{
    return r->initiator ? 0u : 1u;
}

/* One frame: address, control, length, the credit byte when credits >= 0, the information field and the FCS (over
 * address and control for UIH, over address, control and length for the others). */
static bool put_frame(rfcomm_t *r, uint8_t dlci, uint8_t cr, uint8_t ctl, int credits, const uint8_t *info,
                      uint16_t n)
{
    uint8_t  f[RFCOMM_FRAME_MAX];
    uint16_t at = 0u;
    if (n > RFCOMM_N1_MAX || !r->ops.send || !r->l2cap_up) {
        return false;
    }
    f[at++] = (uint8_t)((dlci << 2) | (cr << 1) | 1u);
    f[at++] = (uint8_t)(ctl | (credits >= 0 ? CTL_PF : 0u));
    if (n <= 127u) {
        f[at++] = (uint8_t)((n << 1) | 1u);
    } else {
        f[at++] = (uint8_t)((n << 1) & 0xFEu);
        f[at++] = (uint8_t)(n >> 7);
    }
    const uint16_t fcs_n = ((ctl & ~CTL_PF) == CTL_UIH) ? 2u : at;
    if (credits >= 0) {
        f[at++] = (uint8_t)credits;
    }
    if (n > 0u) {
        memcpy(&f[at], info, n);
        at = (uint16_t)(at + n);
    }
    f[at] = rfcomm_fcs(f, fcs_n);
    at++;
    if (!r->ops.send(r->ops.ctx, f, at)) {
        r->tx_blocked++;
        return false;
    }
    r->frames_tx++;
    return true;
}

/* SABM, DISC (poll set), UA and DM (final set) carry no information. */
static bool put_cmd(rfcomm_t *r, uint8_t dlci, uint8_t ctl)
{
    return put_frame(r, dlci, cr_cmd(r), (uint8_t)(ctl | CTL_PF), -1, NULL, 0u);
}

static bool put_rsp(rfcomm_t *r, uint8_t dlci, uint8_t ctl)
{
    return put_frame(r, dlci, cr_rsp(r), (uint8_t)(ctl | CTL_PF), -1, NULL, 0u);
}

/* A multiplexer control message on DLCI 0: type with its C/R bit (1 command), length, value. */
static bool put_mcc(rfcomm_t *r, uint8_t type, bool command, const uint8_t *v, uint8_t n)
{
    uint8_t m[2u + 16u];
    if (n > 16u) {
        return false;
    }
    m[0] = (uint8_t)((type << 2) | (command ? 2u : 0u) | 1u);
    m[1] = (uint8_t)((n << 1) | 1u);
    if (n > 0u) {
        memcpy(&m[2], v, n);
    }
    return put_frame(r, 0u, cr_cmd(r), CTL_UIH, -1, m, (uint16_t)(2u + n));
}

static rfcomm_dlc_t *find_dlc(rfcomm_t *r, uint8_t dlci)
{
    for (unsigned i = 0; i < RFCOMM_MAX_DLC; i++) {
        if (r->dlc[i].state != RFCOMM_DLC_CLOSED && r->dlc[i].dlci == dlci) {
            return &r->dlc[i];
        }
    }
    return NULL;
}

/* A DLC entry for dlci: the existing one, or a free one set to the defaults (no PN: N1 127, no credits). */
static rfcomm_dlc_t *get_dlc(rfcomm_t *r, uint8_t dlci)
{
    rfcomm_dlc_t *d = find_dlc(r, dlci);
    if (d) {
        return d;
    }
    /* the PN parameters kept for a DLC not yet opened */
    for (unsigned i = 0; i < RFCOMM_MAX_DLC; i++) {
        if (r->dlc[i].state == RFCOMM_DLC_CLOSED && r->dlc[i].pn_done && r->dlc[i].dlci == dlci) {
            return &r->dlc[i];
        }
    }
    /* a free entry; the parameters of a PN that led nowhere go when none is left */
    for (int pass = 0; pass < 2; pass++) {
        for (unsigned i = 0; i < RFCOMM_MAX_DLC; i++) {
            if (r->dlc[i].state == RFCOMM_DLC_CLOSED && (pass == 1 || !r->dlc[i].pn_done)) {
                d = &r->dlc[i];
                memset(d, 0, sizeof(*d));
                d->dlci = dlci;
                d->n1   = 127u;
                return d;
            }
        }
    }
    return NULL;
}

static uint16_t our_n1(const rfcomm_t *r)
{
    uint16_t n1 = RFCOMM_N1_MAX;
    if (r->l2cap_mtu > 6u && (uint16_t)(r->l2cap_mtu - 6u) < n1) {
        n1 = (uint16_t)(r->l2cap_mtu - 6u);
    }
    return n1;
}

static void dlc_gone(rfcomm_t *r, rfcomm_dlc_t *d, bool was_open, bool open_failed)
{
    const uint8_t dlci = d->dlci;
    memset(d, 0, sizeof(*d));
    if (open_failed && r->ops.on_open) {
        r->ops.on_open(r->ops.ctx, dlci, false);
    } else if (was_open && r->ops.on_close) {
        r->ops.on_close(r->ops.ctx, dlci);
    }
}

static void mux_down(rfcomm_t *r)
{
    for (unsigned i = 0; i < RFCOMM_MAX_DLC; i++) {
        rfcomm_dlc_t *d = &r->dlc[i];
        if (d->state != RFCOMM_DLC_CLOSED) {
            const bool opening = d->state == RFCOMM_DLC_PN || d->state == RFCOMM_DLC_SABM;
            dlc_gone(r, d, !opening, opening);
        } else {
            memset(d, 0, sizeof(*d));
        }
    }
    const bool was = r->mux == MUX_UP || r->mux == MUX_DISC;
    if (r->pending_open != 0u && r->ops.on_open) {
        const uint8_t ch = r->pending_open;
        r->pending_open = 0u;
        r->ops.on_open(r->ops.ctx, (uint8_t)(ch << 1), false);
    }
    r->mux       = MUX_DOWN;
    r->mux_timer = 0u;
    r->peer_fcoff = false;
    if (was && r->ops.on_session) {
        r->ops.on_session(r->ops.ctx, false);
    }
}

static void send_pn(rfcomm_t *r, rfcomm_dlc_t *d)
{
    const uint16_t n1 = our_n1(r);
    const uint8_t v[8] = { d->dlci, 0xF0u, 7u, 0u, (uint8_t)n1, (uint8_t)(n1 >> 8), 0u, RFCOMM_CREDITS };
    d->state  = RFCOMM_DLC_PN;
    d->n1     = n1;
    d->timer  = RFCOMM_T1_TICKS;
    (void)put_mcc(r, MCC_PN, true, v, sizeof(v));
}

static void send_msc(rfcomm_t *r, rfcomm_dlc_t *d)
{
    const uint8_t v[2] = { (uint8_t)((d->dlci << 2) | 0x03u), MSC_SIGNALS };
    if (put_mcc(r, MCC_MSC, true, v, sizeof(v))) {
        d->msc_sent = true;
    }
}

static void maybe_open(rfcomm_t *r, rfcomm_dlc_t *d, bool forced)
{
    if (d->state != RFCOMM_DLC_MSC || !d->msc_sent || (!d->peer_msc && !forced)) {
        return;
    }
    d->state = RFCOMM_DLC_OPEN;
    d->timer = 0u;
    if (r->ops.on_open) {
        r->ops.on_open(r->ops.ctx, d->dlci, true);
    }
}

/* A connected DLC (UA sent or received): modem status next. */
static void dlc_connected(rfcomm_t *r, rfcomm_dlc_t *d)
{
    d->state = RFCOMM_DLC_MSC;
    d->timer = RFCOMM_MSC_TICKS;
    if (!d->pn_done) {
        d->n1 = 127u < our_n1(r) ? 127u : our_n1(r); /* the defaults of TS 07.10, no credits */
    }
    send_msc(r, d);
    maybe_open(r, d, false);
}

/* Data waiting, credits to give back: as much as the peer lets us send. */
static void flush_dlc(rfcomm_t *r, rfcomm_dlc_t *d)
{
    if (d->state != RFCOMM_DLC_OPEN && d->state != RFCOMM_DLC_MSC) {
        return;
    }
    while (d->q_len > 0u && d->state == RFCOMM_DLC_OPEN && !r->peer_fcoff &&
           (d->credit_flow ? d->tx_credits > 0u : !d->peer_fc)) {
        uint8_t  chunk[RFCOMM_N1_MAX];
        uint16_t n = d->q_len < d->n1 ? d->q_len : d->n1;
        if (n > RFCOMM_N1_MAX) {
            n = RFCOMM_N1_MAX;
        }
        for (uint16_t i = 0; i < n; i++) {
            chunk[i] = d->q[(d->q_head + i) % RFCOMM_TXQ];
        }
        const int give = (d->credit_flow && d->rx_credits < RFCOMM_CREDITS) ? (int)(RFCOMM_CREDITS - d->rx_credits) : -1;
        if (!put_frame(r, d->dlci, cr_cmd(r), CTL_UIH, give, chunk, n)) {
            return;
        }
        if (give > 0) {
            d->rx_credits = RFCOMM_CREDITS;
        }
        if (d->credit_flow) {
            d->tx_credits--;
        }
        d->q_head = (uint16_t)((d->q_head + n) % RFCOMM_TXQ);
        d->q_len  = (uint16_t)(d->q_len - n);
    }
    /* credits alone, once half of them are used */
    if (d->credit_flow && d->rx_credits <= RFCOMM_CREDITS / 2u) {
        const int give = (int)(RFCOMM_CREDITS - d->rx_credits);
        if (put_frame(r, d->dlci, cr_cmd(r), CTL_UIH, give, NULL, 0u)) {
            d->rx_credits = RFCOMM_CREDITS;
        }
    }
}

static void flush_all(rfcomm_t *r)
{
    for (unsigned i = 0; i < RFCOMM_MAX_DLC; i++) {
        flush_dlc(r, &r->dlc[i]);
    }
}

static void start_pending(rfcomm_t *r)
{
    if (r->pending_open == 0u || r->mux != MUX_UP) {
        return;
    }
    const uint8_t ch   = r->pending_open;
    const uint8_t dlci = (uint8_t)((ch << 1) | (r->initiator ? 0u : 1u));
    r->pending_open    = 0u;
    rfcomm_dlc_t *d    = find_dlc(r, dlci);
    if (d) {
        if (d->state == RFCOMM_DLC_OPEN && r->ops.on_open) {
            r->ops.on_open(r->ops.ctx, dlci, true);
        }
        return; /* already open or opening */
    }
    d = get_dlc(r, dlci);
    if (!d) {
        if (r->ops.on_open) {
            r->ops.on_open(r->ops.ctx, dlci, false);
        }
        return;
    }
    send_pn(r, d);
}

/* ==== Multiplexer control (DLCI 0) ==== */

static void on_pn(rfcomm_t *r, bool command, const uint8_t *v, uint8_t n)
{
    if (n < 8u) {
        return;
    }
    const uint8_t dlci = (uint8_t)(v[0] & 0x3Fu);
    if (dlci == 0u) {
        return;
    }
    const uint16_t peer_n1 = (uint16_t)(v[4] | (v[5] << 8));
    if (command) {
        rfcomm_dlc_t *d = get_dlc(r, dlci);
        if (!d) {
            (void)put_rsp(r, dlci, CTL_DM);
            return;
        }
        if (d->state == RFCOMM_DLC_CLOSED) {
            const bool credits = (v[1] >> 4) == 0x0Fu;
            uint16_t n1 = our_n1(r);
            if (peer_n1 != 0u && peer_n1 < n1) {
                n1 = peer_n1;
            }
            d->n1          = n1;
            d->credit_flow = credits;
            d->tx_credits  = credits ? (uint8_t)(v[7] & 0x07u) : 0u;
            d->rx_credits  = credits ? RFCOMM_CREDITS : 0u;
            d->pn_done     = true;
        } /* else: one that we open or that is open already; the answer says what holds, and ours goes on */
        const uint8_t rsp[8] = { dlci, d->credit_flow ? 0xE0u : 0x00u, (uint8_t)(v[2] & 0x3Fu), 0u, (uint8_t)d->n1,
                                 (uint8_t)(d->n1 >> 8), 0u, d->credit_flow ? RFCOMM_CREDITS : 0u };
        (void)put_mcc(r, MCC_PN, false, rsp, sizeof(rsp));
        return;
    }
    rfcomm_dlc_t *d = find_dlc(r, dlci);
    if (!d || d->state != RFCOMM_DLC_PN) {
        return;
    }
    d->credit_flow = (v[1] >> 4) == 0x0Eu;
    d->tx_credits  = d->credit_flow ? (uint8_t)(v[7] & 0x07u) : 0u;
    d->rx_credits  = d->credit_flow ? RFCOMM_CREDITS : 0u;
    if (peer_n1 != 0u && peer_n1 < d->n1) {
        d->n1 = peer_n1;
    }
    d->pn_done = true;
    d->state   = RFCOMM_DLC_SABM;
    d->timer   = RFCOMM_T1_TICKS;
    (void)put_cmd(r, dlci, CTL_SABM);
}

static void on_msc(rfcomm_t *r, bool command, const uint8_t *v, uint8_t n)
{
    if (n < 2u) {
        return;
    }
    rfcomm_dlc_t *d = find_dlc(r, (uint8_t)(v[0] >> 2));
    if (command) {
        (void)put_mcc(r, MCC_MSC, false, v, n); /* the same value back */
    }
    if (!d) {
        return;
    }
    if (command) {
        d->peer_msc = true;
        d->peer_fc  = (v[1] & 0x02u) != 0u;
    } else {
        d->msc_acked = true;
    }
    maybe_open(r, d, false);
}

static void on_mcc(rfcomm_t *r, const uint8_t *p, uint16_t n)
{
    uint16_t at = 0u;
    while (at + 2u <= n) {
        const uint8_t t = p[at];
        if ((t & 1u) == 0u) {
            return; /* types longer than a byte do not exist */
        }
        const bool    command = (t & 2u) != 0u;
        const uint8_t type    = (uint8_t)(t >> 2);
        uint16_t len = 0u, hl = 0u;
        if (p[at + 1u] & 1u) {
            len = (uint16_t)(p[at + 1u] >> 1);
            hl  = 2u;
        } else if (at + 3u <= n) {
            len = (uint16_t)((p[at + 1u] >> 1) | ((uint16_t)p[at + 2u] << 7));
            hl  = 3u;
        } else {
            return;
        }
        if ((uint32_t)at + hl + len > n || len > 64u) {
            r->bad_frames++;
            return;
        }
        const uint8_t *v  = &p[at + hl];
        const uint8_t  vn = (uint8_t)len;
        switch (type) {
        case MCC_PN:
            on_pn(r, command, v, vn);
            break;
        case MCC_MSC:
            on_msc(r, command, v, vn);
            break;
        case MCC_RPN:
            if (command) {
                if (vn == 1u) {
                    /* a request: 9600 bit/s, 8 data bits, 1 stop bit, no parity, no flow control, XON/XOFF */
                    const uint8_t rsp[8] = { v[0], 0x03u, 0x03u, 0x00u, 0x11u, 0x13u, 0x7Fu, 0x3Fu };
                    (void)put_mcc(r, MCC_RPN, false, rsp, sizeof(rsp));
                } else {
                    (void)put_mcc(r, MCC_RPN, false, v, vn); /* every setting accepted: nothing here uses them */
                }
            }
            break;
        case MCC_RLS:
        case MCC_TEST:
            if (command) {
                (void)put_mcc(r, type, false, v, vn);
            }
            break;
        case MCC_FCON:
        case MCC_FCOFF:
            if (command) {
                r->peer_fcoff = (type == MCC_FCOFF);
                (void)put_mcc(r, type, false, NULL, 0u);
            }
            break;
        case MCC_NSC:
            break;
        default:
            if (command) {
                (void)put_mcc(r, MCC_NSC, false, &t, 1u);
            }
            break;
        }
        at = (uint16_t)(at + hl + len);
    }
}

/* ==== Frames ==== */

void rfcomm_input(rfcomm_t *r, const uint8_t *p, uint16_t len)
{
    if (!r || !p || len < 4u || (p[0] & 1u) == 0u) {
        if (r) {
            r->bad_frames++;
        }
        return;
    }
    const uint8_t dlci = (uint8_t)(p[0] >> 2);
    const uint8_t ctl  = p[1];
    const uint8_t type = (uint8_t)(ctl & ~CTL_PF);
    const bool    pf   = (ctl & CTL_PF) != 0u;
    uint16_t n = 0u, hdr = 0u;
    if (p[2] & 1u) {
        n   = (uint16_t)(p[2] >> 1);
        hdr = 3u;
    } else {
        if (len < 5u) {
            r->bad_frames++;
            return;
        }
        n   = (uint16_t)((p[2] >> 1) | ((uint16_t)p[3] << 7));
        hdr = 4u;
    }
    const uint16_t fcs_n = (type == CTL_UIH) ? 2u : hdr;
    rfcomm_dlc_t *d = (dlci != 0u) ? find_dlc(r, dlci) : NULL;
    int credits = -1;
    if (type == CTL_UIH && pf && dlci != 0u) {
        /* a credit byte comes first when credit-based flow control is on; without it P/F set on UIH means nothing */
        if (!d || d->credit_flow) {
            if (hdr >= len) {
                r->bad_frames++;
                return;
            }
            credits = p[hdr];
            hdr++;
        }
    }
    if ((uint32_t)hdr + n + 1u != len) {
        r->bad_frames++;
        return;
    }
    if (rfcomm_fcs(p, fcs_n) != p[len - 1u]) {
        r->fcs_errors++;
        return;
    }
    r->frames_rx++;
    const uint8_t *info = &p[hdr];

    switch (type) {
    case CTL_SABM:
        if (dlci == 0u) {
            if (r->mux == MUX_SABM) {
                /* both sides started the multiplexer: the side that opened the L2CAP channel is the initiator, on
                 * both sides alike */
                r->initiator = r->l2cap_ours;
            } else if (r->mux == MUX_DOWN) {
                r->initiator = false;
            }
            (void)put_rsp(r, 0u, CTL_UA);
            if (r->mux != MUX_UP) {
                r->mux       = MUX_UP;
                r->mux_timer = 0u;
                if (r->ops.on_session) {
                    r->ops.on_session(r->ops.ctx, true);
                }
                start_pending(r);
            }
            break;
        }
        if (r->mux != MUX_UP) {
            (void)put_rsp(r, dlci, CTL_DM);
            break;
        }
        if (d && d->state != RFCOMM_DLC_CLOSED) {
            if (d->state == RFCOMM_DLC_OPEN || d->state == RFCOMM_DLC_MSC) {
                (void)put_rsp(r, dlci, CTL_UA); /* our UA was lost: the same again */
            } else {
                (void)put_rsp(r, dlci, CTL_DM);
            }
            break;
        }
        d = get_dlc(r, dlci);
        if (!d || !r->ops.accept || !r->ops.accept(r->ops.ctx, rfcomm_server_channel(dlci))) {
            if (d && d->state == RFCOMM_DLC_CLOSED) {
                memset(d, 0, sizeof(*d));
            }
            (void)put_rsp(r, dlci, CTL_DM);
            break;
        }
        (void)put_rsp(r, dlci, CTL_UA);
        dlc_connected(r, d);
        break;

    case CTL_UA:
        if (dlci == 0u) {
            if (r->mux == MUX_SABM) {
                r->mux       = MUX_UP;
                r->mux_timer = 0u;
                if (r->ops.on_session) {
                    r->ops.on_session(r->ops.ctx, true);
                }
                start_pending(r);
            } else if (r->mux == MUX_DISC) {
                mux_down(r);
            }
            break;
        }
        if (d && d->state == RFCOMM_DLC_SABM) {
            dlc_connected(r, d);
        } else if (d && d->state == RFCOMM_DLC_DISC) {
            dlc_gone(r, d, true, false);
        }
        break;

    case CTL_DM:
        if (dlci == 0u) {
            if (r->mux == MUX_SABM || r->mux == MUX_DISC) {
                mux_down(r);
            }
            break;
        }
        if (d) {
            const bool opening = d->state == RFCOMM_DLC_PN || d->state == RFCOMM_DLC_SABM;
            dlc_gone(r, d, !opening, opening);
        }
        break;

    case CTL_DISC:
        if (dlci == 0u) {
            (void)put_rsp(r, 0u, CTL_UA);
            mux_down(r);
            break;
        }
        if (d && d->state != RFCOMM_DLC_CLOSED) {
            (void)put_rsp(r, dlci, CTL_UA);
            const bool opening = d->state == RFCOMM_DLC_PN || d->state == RFCOMM_DLC_SABM;
            dlc_gone(r, d, !opening, opening);
        } else {
            (void)put_rsp(r, dlci, CTL_DM);
        }
        break;

    case CTL_UIH:
        if (dlci == 0u) {
            on_mcc(r, info, n);
            break;
        }
        if (!d || (d->state != RFCOMM_DLC_OPEN && d->state != RFCOMM_DLC_MSC)) {
            (void)put_frame(r, dlci, cr_rsp(r), CTL_DM, -1, NULL, 0u);
            break;
        }
        if (credits > 0) {
            const unsigned c = (unsigned)d->tx_credits + (unsigned)credits;
            d->tx_credits = (uint8_t)(c > 255u ? 255u : c);
        }
        if (n > 0u) {
            if (d->credit_flow && d->rx_credits > 0u) {
                d->rx_credits--;
            }
            if (d->state == RFCOMM_DLC_MSC) {
                maybe_open(r, d, true); /* data before the peer's MSC: it is open for the peer */
            }
            if (r->ops.on_data) {
                r->ops.on_data(r->ops.ctx, dlci, info, n);
            }
        }
        break;

    default:
        r->bad_frames++;
        break;
    }
    flush_all(r);
}

/* ==== Calls ==== */

void rfcomm_init(rfcomm_t *r, const rfcomm_ops_t *ops)
{
    memset(r, 0, sizeof(*r));
    if (ops) {
        r->ops = *ops;
    }
}

void rfcomm_l2cap_open(rfcomm_t *r, bool initiator, uint16_t peer_mtu)
{
    r->l2cap_up   = true;
    r->initiator  = initiator;
    r->l2cap_ours = initiator;
    r->l2cap_mtu = peer_mtu;
    if (initiator && r->pending_open != 0u && r->mux == MUX_DOWN) {
        r->mux       = MUX_SABM;
        r->mux_timer = RFCOMM_T1_TICKS;
        (void)put_cmd(r, 0u, CTL_SABM);
    }
}

void rfcomm_l2cap_closed(rfcomm_t *r)
{
    mux_down(r);
    r->l2cap_up = false;
}

bool rfcomm_connect(rfcomm_t *r, uint8_t server_channel)
{
    if (!r || server_channel == 0u || server_channel > 30u) {
        return false;
    }
    r->pending_open = server_channel;
    if (!r->l2cap_up) {
        return true; /* when the channel opens (rfcomm_l2cap_open) */
    }
    if (r->mux == MUX_DOWN) {
        r->initiator = true;
        r->mux       = MUX_SABM;
        r->mux_timer = RFCOMM_T1_TICKS;
        (void)put_cmd(r, 0u, CTL_SABM);
    } else if (r->mux == MUX_UP) {
        start_pending(r);
    }
    return true;
}

size_t rfcomm_room(rfcomm_t *r, uint8_t dlci)
{
    const rfcomm_dlc_t *d = find_dlc(r, dlci);
    return d && d->state == RFCOMM_DLC_OPEN ? RFCOMM_TXQ - d->q_len : 0u;
}

size_t rfcomm_write(rfcomm_t *r, uint8_t dlci, const uint8_t *p, size_t len)
{
    rfcomm_dlc_t *d = find_dlc(r, dlci);
    size_t n = rfcomm_room(r, dlci);
    if (!d || !p) {
        return 0u;
    }
    if (n > len) {
        n = len;
    }
    for (size_t i = 0; i < n; i++) {
        d->q[(d->q_head + d->q_len + i) % RFCOMM_TXQ] = p[i];
    }
    d->q_len = (uint16_t)(d->q_len + n);
    flush_dlc(r, d);
    return n;
}

void rfcomm_disconnect(rfcomm_t *r, uint8_t dlci)
{
    rfcomm_dlc_t *d = find_dlc(r, dlci);
    if (!d) {
        return;
    }
    if (d->state == RFCOMM_DLC_PN) {
        dlc_gone(r, d, false, true);
        return;
    }
    d->state = RFCOMM_DLC_DISC;
    d->timer = RFCOMM_T1_TICKS;
    (void)put_cmd(r, dlci, CTL_DISC);
}

void rfcomm_close_session(rfcomm_t *r)
{
    if (r->mux == MUX_UP) {
        r->mux       = MUX_DISC;
        r->mux_timer = RFCOMM_T1_TICKS;
        if (!put_cmd(r, 0u, CTL_DISC)) {
            mux_down(r);
        }
    } else if (r->mux == MUX_SABM) {
        mux_down(r);
    }
}

bool rfcomm_is_open(const rfcomm_t *r, uint8_t dlci)
{
    for (unsigned i = 0; i < RFCOMM_MAX_DLC; i++) {
        if (r->dlc[i].state == RFCOMM_DLC_OPEN && r->dlc[i].dlci == dlci) {
            return true;
        }
    }
    return false;
}

void rfcomm_tick(rfcomm_t *r)
{
    if (r->mux_timer != 0u && --r->mux_timer == 0u) {
        mux_down(r); /* no answer to our SABM or DISC on DLCI 0 */
        return;
    }
    for (unsigned i = 0; i < RFCOMM_MAX_DLC; i++) {
        rfcomm_dlc_t *d = &r->dlc[i];
        if (d->state == RFCOMM_DLC_CLOSED || d->timer == 0u || --d->timer != 0u) {
            continue;
        }
        switch (d->state) {
        case RFCOMM_DLC_PN:
        case RFCOMM_DLC_SABM:
            dlc_gone(r, d, false, true);
            break;
        case RFCOMM_DLC_DISC:
            dlc_gone(r, d, true, false);
            break;
        case RFCOMM_DLC_MSC:
            if (!d->msc_sent) {
                send_msc(r, d);
            }
            maybe_open(r, d, true); /* a peer that sends no MSC: open all the same */
            break;
        default:
            break;
        }
    }
    flush_all(r);
}
