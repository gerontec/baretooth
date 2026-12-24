/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * L2CAP's enhanced retransmission mode (see btc_ertm.h).
 */
#include "btc_ertm.h"

#include <string.h>

#include "softbr_features.h"

#if SOFTBR_WITH_ERTM

namespace {

constexpr uint8_t kTicksRetransmission = 5u;  /* 2 to 2.5 s */
constexpr uint8_t kTicksMonitor        = 25u; /* 12 to 12.5 s */

/* The control field: bit 0 supervisory; an information frame has its number in 1..6 and the SAR bits in 14 and 15, a
 * supervisory one its kind in 2 and 3 and P in 4; both F in 7 and the number expected next in 8..13. */
constexpr uint16_t kSupervisory = 0x0001u;
constexpr uint16_t kPoll        = 0x0010u;
constexpr uint16_t kFinal       = 0x0080u;
enum : uint8_t { RR = 0u, REJ = 1u, RNR = 2u, SREJ = 3u };
enum : uint8_t { WHOLE = 0u, START = 1u, END = 2u, MIDDLE = 3u };

uint8_t seq(uint32_t n)
{
    return (uint8_t)(n & 0x3Fu);
}

void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

constexpr uint16_t kHead = 6u; /* the L2CAP header and the control field */

/* f has room for the head, holds n bytes behind it and has room for the checksum, which covers all of it. */
bool out(btc_ertm_t *e, uint8_t *f, uint16_t n, uint16_t control)
{
    put16(&f[0], (uint16_t)(n + 4u));
    put16(&f[2], e->cfg.remote_cid);
    put16(&f[4], (uint16_t)(control | ((uint16_t)e->rx_next << 8)));
    n = (uint16_t)(n + kHead);
    put16(&f[n], btc_ertm_crc(0u, f, n));
    if (!e->ops.send(e->ops.ctx, f, (uint16_t)(n + 2u))) {
        return false;
    }
    e->ack_due = false;
    return true;
}

bool supervisory(btc_ertm_t *e, uint8_t kind, uint16_t bits)
{
    uint8_t f[kHead + 2u];
    return out(e, f, 0u, (uint16_t)(kSupervisory | (kind << 2) | bits));
}

/* Frame n of the SDU: where it starts and how long it is. The first of several has the SDU's length in it. */
uint16_t part(const btc_ertm_t *e, uint8_t n, uint16_t *at)
{
    const uint16_t first = (uint16_t)(e->cfg.mps - 2u);
    if (e->tx_frames == 1u) {
        *at = 0u;
        return e->tx_len;
    }
    *at = n == 0u ? (uint16_t)0u : (uint16_t)(first + (n - 1u) * e->cfg.mps);
    const uint16_t most = n == 0u ? first : e->cfg.mps;
    const uint16_t left = (uint16_t)(e->tx_len - *at);
    return left < most ? left : most;
}

bool information(btc_ertm_t *e, uint8_t n, uint16_t bits)
{
    uint8_t        f[BTC_ERTM_FRAME + 4u];
    uint16_t       at;
    const uint16_t len = part(e, n, &at);
    const uint8_t  sar = e->tx_frames == 1u ? WHOLE : n == 0u ? START : n + 1u == e->tx_frames ? END : MIDDLE;
    const uint16_t h   = sar == START ? 2u : 0u;
    if (sar == START) {
        put16(&f[kHead], e->tx_len);
    }
    memcpy(&f[kHead + h], &e->tx[at], len);
    return out(e, f, (uint16_t)(h + len), (uint16_t)((sar << 14) | (seq((uint32_t)e->tx_base + n) << 1) | bits));
}

/* The same when the music leaves room for it */
bool paced(btc_ertm_t *e, uint8_t n, uint16_t bits)
{
    if ((e->ops.may_send && !e->ops.may_send(e->ops.ctx)) || !information(e, n, bits)) {
        return false;
    }
    if (e->ops.sent) {
        e->ops.sent(e->ops.ctx);
    }
    return true;
}

/* The next part of the SDU could go: the peer waits for it and has room. */
bool data_due(const btc_ertm_t *e)
{
    return !e->polling && !e->peer_busy && e->tx_next < e->tx_frames && e->tx_next - e->tx_acked < e->cfg.window;
}

void send_due(btc_ertm_t *e)
{
    if (e->final_due) {
        /* The peer goes on from the number in this one, so another gap is worth another REJ. */
        e->final_due = !supervisory(e, RR, kFinal);
        if (e->final_due) {
            return;
        }
        e->reject_due = e->rx_rejected = false;
    }
    if (e->reject_due) {
        e->reject_due = !supervisory(e, REJ, 0u);
        if (e->reject_due) {
            return;
        }
    }
    while (data_due(e)) {
        if (!paced(e, e->tx_next, 0u)) {
            return;
        }
        e->tx_next++;
        e->tx_high = e->tx_next > e->tx_high ? e->tx_next : e->tx_high;
        if (e->timer == 0u) {
            e->timer = kTicksRetransmission;
        }
    }
    if (e->ack_due) {
        (void)supervisory(e, RR, 0u);
    }
}

/* Everything that may go out now. What finds no room or is held back stays due, for btc_ertm_resume or the next tick;
 * our acknowledgement stays with it, since the frame will have it too. */
void flush(btc_ertm_t *e)
{
    send_due(e);
    if (e->peer_busy && !e->polling && e->tx_frames > 0u && e->timer == 0u) {
        e->timer = kTicksRetransmission; /* it says when it is ready; asked for it as well, since that may get lost */
    }
}

/* The peer expects `next`: everything before it has arrived. False: it cannot expect that. */
bool acknowledged(btc_ertm_t *e, uint8_t next)
{
    const uint8_t n = seq((uint32_t)next - e->tx_base);
    if (n < e->tx_acked || n > e->tx_high) {
        return false;
    }
    if (n == e->tx_acked) {
        return true;
    }
    e->tx_acked = n;
    e->tx_next  = e->tx_next < n ? n : e->tx_next;
    e->tx_again = 0u;
    if (!e->polling) {
        e->timer = n < e->tx_high ? kTicksRetransmission : (uint8_t)0u;
    }
    if (n == e->tx_frames) {
        e->tx_base   = next;
        e->tx_frames = e->tx_acked = e->tx_next = e->tx_high = 0u;
    }
    return true;
}

/* One more time for frames that went out before. False: the peer does not want them that often. */
bool again(btc_ertm_t *e)
{
    return e->cfg.tries == 0u || ++e->tx_again < e->cfg.tries;
}

bool go_back(btc_ertm_t *e)
{
    if (e->tx_next > e->tx_acked) {
        if (!again(e)) {
            return false;
        }
        e->tx_next = e->tx_acked;
        e->timer   = 0u;
    }
    return true;
}

/* The answer to our poll came. */
void answered(btc_ertm_t *e)
{
    e->polling = false;
    e->polls   = 0u;
    e->timer   = 0u;
}

bool on_supervisory(btc_ertm_t *e, uint16_t control)
{
    const uint8_t kind  = (uint8_t)((control >> 2) & 3u);
    const uint8_t next  = seq(control >> 8);
    bool          poll  = (control & kPoll) != 0u;
    const bool    final = (control & kFinal) != 0u && e->polling;

    if (kind == SREJ) { /* frame `next` alone is missing; with P those before it have arrived */
        const uint8_t n = seq((uint32_t)next - e->tx_base);
        if (n < e->tx_acked || n >= e->tx_high || (poll && !acknowledged(e, next))) {
            return false;
        }
        e->peer_busy = false;
        if (final) {
            answered(e);
        }
        if (!e->polling) {
            if (!again(e)) {
                return false;
            }
            const bool sent = paced(e, n, poll ? kFinal : (uint16_t)0u); /* no room: the timer asks */
            e->timer = kTicksRetransmission;
            poll     = poll && !sent;
        }
        e->final_due = e->final_due || poll;
        return true;
    }

    if (!acknowledged(e, next)) {
        return false;
    }
    e->peer_busy = kind == RNR;
    e->final_due = e->final_due || poll;
    if (final) {
        answered(e);
    }
    if (kind == RNR) {
        e->timer = e->polling ? e->timer : (uint8_t)0u; /* flush starts it */
        return true;
    }
    return (kind == REJ && !e->polling) || final ? go_back(e) : true;
}

/* The next part of an SDU. False: the peer breaks the rules. */
bool assemble(btc_ertm_t *e, uint8_t sar, const uint8_t *p, uint16_t n)
{
    if (sar == WHOLE || sar == START) {
        if (e->rx_len != 0u) {
            return false;
        }
        if (sar == WHOLE) {
            if (n > 0u) {
                e->ops.deliver(e->ops.ctx, p, n);
            }
            return true;
        }
        if (n < 2u || get16(p) == 0u || get16(p) > BTC_ERTM_SDU) {
            return false;
        }
        e->rx_len  = get16(p);
        e->rx_have = 0u;
        p += 2;
        n = (uint16_t)(n - 2u);
    } else if (e->rx_len == 0u) {
        return false;
    }
    if ((uint32_t)e->rx_have + n > e->rx_len) {
        return false;
    }
    memcpy(&e->rx[e->rx_have], p, n);
    e->rx_have = (uint16_t)(e->rx_have + n);
    if (sar != END) {
        return true;
    }
    const uint16_t len = e->rx_len;
    e->rx_len = 0u;
    if (e->rx_have != len) {
        return false;
    }
    e->ops.deliver(e->ops.ctx, e->rx, len);
    return true;
}

bool on_information(btc_ertm_t *e, uint16_t control, const uint8_t *p, uint16_t n)
{
    const bool final = (control & kFinal) != 0u && e->polling;
    if (!acknowledged(e, seq(control >> 8))) {
        return false;
    }
    if (final) {
        answered(e);
        if (!go_back(e)) {
            return false;
        }
    }
    const uint8_t ahead = seq((control >> 1) - (uint32_t)e->rx_next);
    if (ahead != 0u) {
        if (ahead < BTC_ERTM_WINDOW) { /* some are missing before it: asked for once */
            e->reject_due  = !e->rx_rejected;
            e->rx_rejected = true;
        } else {
            e->ack_due = true; /* it has been here before */
        }
        return true;
    }
    const uint8_t  sar  = (uint8_t)(control >> 14);
    const uint16_t head = sar == START ? 2u : 0u;
    if (n > BTC_ERTM_MPS + head) {
        return false;
    }
    e->rx_next     = seq(e->rx_next + 1u);
    e->rx_rejected = e->reject_due = false;
    e->ack_due     = true;
    return assemble(e, sar, p, n);
}

} /* namespace */

uint16_t btc_ertm_crc(uint16_t crc, const uint8_t *p, uint16_t len)
{
    while (len-- > 0u) {
        crc = (uint16_t)(crc ^ *p++);
        for (uint8_t i = 0u; i < 8u; i++) {
            crc = (uint16_t)((crc & 1u) ? (crc >> 1) ^ 0xA001u : crc >> 1);
        }
    }
    return crc;
}

void btc_ertm_open(btc_ertm_t *e, const btc_ertm_cfg_t *cfg, const btc_ertm_ops_t *ops)
{
    memset(e, 0, sizeof(*e));
    e->ops        = *ops;
    e->cfg        = *cfg;
    e->cfg.mps    = cfg->mps > BTC_ERTM_MPS ? BTC_ERTM_MPS : cfg->mps < BTC_ERTM_MPS_MIN ? BTC_ERTM_MPS_MIN : cfg->mps;
    e->cfg.window = cfg->window > 63u ? 63u : cfg->window < 1u ? 1u : cfg->window;
    e->open       = true;
}

void btc_ertm_close(btc_ertm_t *e)
{
    e->open = false;
}

bool btc_ertm_idle(const btc_ertm_t *e)
{
    return e->open && e->tx_frames == 0u;
}

bool btc_ertm_send(btc_ertm_t *e, const uint8_t *sdu, uint16_t len)
{
    if (!btc_ertm_idle(e) || len == 0u || len > BTC_ERTM_SDU) {
        return false;
    }
    if (sdu != e->tx) {
        memcpy(e->tx, sdu, len);
    }
    e->tx_len    = len;
    e->tx_frames = 1u;
    if (len > e->cfg.mps) {
        e->tx_frames = (uint8_t)(1u + (len + 2u - e->cfg.mps + e->cfg.mps - 1u) / e->cfg.mps);
    }
    flush(e);
    return true;
}

bool btc_ertm_on_pdu(btc_ertm_t *e, const uint8_t *p, uint16_t len)
{
    uint8_t head[4];
    put16(&head[0], len);
    put16(&head[2], e->cfg.local_cid);
    if (!e->open || len < 4u ||
        get16(&p[len - 2u]) != btc_ertm_crc(btc_ertm_crc(0u, head, sizeof(head)), p, (uint16_t)(len - 2u))) {
        return true; /* lost, as if it had not come */
    }
    const uint16_t control = get16(p);
    const bool ok = (control & kSupervisory) ? on_supervisory(e, control)
                                             : on_information(e, control, &p[2], (uint16_t)(len - 4u));
    if (ok && e->open) {
        flush(e);
    }
    return ok;
}

bool btc_ertm_tick(btc_ertm_t *e)
{
    if (!e->open) {
        return true;
    }
    if (e->timer != 0u && --e->timer == 0u) {
        if (e->polling && e->cfg.tries != 0u && e->polls >= e->cfg.tries) {
            return false;
        }
        e->polling = true;
        if (supervisory(e, RR, kPoll)) {
            e->polls = (uint8_t)(e->polls < 255u ? e->polls + 1u : 255u);
            e->timer = kTicksMonitor;
        } else {
            e->timer = 1u; /* no room: at the next tick */
        }
    }
    flush(e);
    return true;
}

bool btc_ertm_due(const btc_ertm_t *e)
{
    return e->open && (e->final_due || e->reject_due || e->ack_due || data_due(e));
}

void btc_ertm_resume(btc_ertm_t *e)
{
    if (btc_ertm_due(e)) {
        flush(e);
    }
}

#endif /* SOFTBR_WITH_ERTM */
