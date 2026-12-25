/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Voice (local change): a SCO link with HV3 or an eSCO link with EV3 in reserved slots, as the central and as the
 * peripheral (Core Spec Vol 2 Part B 8.6.2, 8.6.3, 7.6.2). The host negotiates the link with LMP and hands its
 * parameters over with BR_VS_SCO_ADD; data goes both ways as H4 type 0x03 on BR_SCO_HANDLE.
 *
 * Reserved slots: the central slot with CLK[27:1] mod Tsco = Dsco (initialization 1; initialization 2 inverts CLK27
 * first), the peripheral's slot after it, and for eSCO a retransmission window of Wesco slots after those.
 *
 * The radios take a few items at a time (br_radio_caps_t.max_pipelined_slots, two per pair) and the ESP32-C3 takes
 * them in time order only. So the central queues the voice slots of an instance first, then an ACL pair in the first
 * free central slot after them (after the window's slots for eSCO), and only then the next instance: br_sco_fill
 * holds the next instance back while that slot can still be reached and the ACL has something to do, and
 * br_sco_fill_after_acl queues it once the ACL had its turn. The peripheral listens for the ACL in the same place,
 * worked out from the reservation alone (br_sco_periph_acl_room), not from what it has queued: its radio (the
 * ESP32-C6) takes items in any order, and a central of another make need not queue as we do. The ACL never takes
 * the slots of an eSCO window, used or not: a peripheral that listens there for a retransmission does not answer an
 * ACL packet.
 *
 * The report of the reserved pair comes too late to decide about the window (the central's packet in the window has
 * to be queued before the peripheral's answer in the reserved slot has ended), so the central sends its packet again
 * in every window it queues, with ARQN NAK; the peripheral sends again unless the central acknowledged its packet.
 * Within an instance the first good packet counts, a later one is a retransmission and is dropped. A window is
 * queued only when the radio has room for it and an ACL pair besides (when the ACL has something to do).
 *
 * One packet goes to the host for every instance, good or not (packet status flag 2 for nothing received, 1 for an
 * EV3 whose CRC failed), so that the host can pace what it sends by what it gets and conceal what was lost.
 *
 * A central whose radio cannot start anything in the slot after a reception (br_radio_caps_t rx_holds_next_slot: the
 * ESP32-C3 and S3) has no free slot in an instance of Tsco 6 that is not next to one: the voice pair takes slots 0
 * and 1, an ACL pair in 2 and 3 would follow the voice reception, one in 4 and 5 would come right before the next
 * instance. So it queues no windows and gives the ACL a whole instance when it has something to do: that instance's
 * voice slots stay empty (the host gets a lost packet), the ACL pair takes the slots after them, and the slots
 * before the next instance stay free. At most one instance in BR_SCO_YIELD_WORK while the ACL has work, one in
 * BR_SCO_YIELD_IDLE for its polls otherwise (the voice packets keep the link supervised). Every second one while the
 * peripheral is not heard on the voice link: at the end of a call it leaves first, and its LMP_accepted_ext, for which
 * we have to poll, took up to 3.6 s (sim_duplex --voice-end). Local change (voice2): our
 * own packet still goes out in such an instance, alone (no reception in slot 1, so slot 2 may start): only the peer's
 * packet of it is lost.
 */
#include "br_engine_int.h"
#include <string.h>

#if SOFTBR_WITH_VOICE

#define CLK_MASK      0x0FFFFFFFu
#define SCO_GUARD_US  3000u   /* a report this long after its window's end is taken as lost */
#define SCO_RX_DUR_US 500u    /* central: the RX window of the peripheral's answer, as for ACL pairs */
#define BR_SCO_YIELD_WORK 4u    /* instances: at most a quarter of them lost while the ACL has work */
#define BR_SCO_YIELD_IDLE 128u  /* 480 ms between polls otherwise */
#define SCO_QUIET         32u   /* instances without the other side: more for the ACL (sco_given, central_fill) */

static inline int32_t cdiff(uint32_t a, uint32_t b)
{
	return (int32_t)(((a - b) & CLK_MASK) << 4) >> 4;
}

static uint32_t slotnum(const br_sco_t *s, uint32_t clk)
{
	uint32_t v = (clk >> 1) & 0x07FFFFFFu; /* CLK[27:1] */
	if (s->init2) {
		v ^= 0x04000000u; /* CLK27 inverted */
	}
	return v;
}

/* The first reserved central slot at or after clk. */
static uint32_t next_reserved(const br_sco_t *s, uint32_t clk)
{
	const uint32_t t = s->t_ticks / 2u, d = s->d_ticks / 2u;
	clk = (clk + 3u) & 0x0FFFFFFCu;
	for (uint32_t i = 0; i <= t; i++) { /* T slots at most, also across the wrap of the clock */
		if (slotnum(s, clk) % t == d) {
			return clk;
		}
		clk = (clk + 4u) & CLK_MASK;
	}
	return clk;
}

/* Local change. Peripheral, eSCO: whether the reserved slot at clk goes to the ACL, as long as the central is not heard
 * on the voice link. We reserve the slots when we send LMP_accepted_ext, the central when it hears it. Until then it may
 * be idle, and one that polls every 24 slots (ours) does so at the same place of every fourth instance: in one of three
 * cases in the reserved slot, where we listened for voice only. We never heard it again, it never got the acceptance,
 * and the link ended by supervision timeout (2026-12-24, sim_duplex --voice-late). Half of the instances, picked by
 * number without a rhythm, are enough; the first voice packet ends it. */
static bool sco_given(const br_sco_t *s, uint32_t clk)
{
	if (!s->esco || s->quiet < SCO_QUIET) {
		return false;
	}
	for (uint8_t i = 0; i < BR_SCO_FLIGHT; i++) {
		if (s->it[i].used && s->it[i].clk == clk) {
			return false; /* queued for voice before */
		}
	}
	return ((slotnum(s, clk) / (s->t_ticks / 2u)) * 0x9E3779B1u) >> 31 != 0u;
}

static void caps_of(br_engine_t *e, br_radio_caps_t *caps)
{
	memset(caps, 0, sizeof(*caps));
	if (e->ops.radio_caps) {
		e->ops.radio_caps(e->ops.ctx, caps);
	}
}

/* Central: nothing may start in the slot after a reception (br_radio_caps_t rx_holds_next_slot). */
static bool gap_after_rx(br_engine_t *e)
{
	br_radio_caps_t caps;
	caps_of(e, &caps);
	return caps.rx_holds_next_slot && !BR_PERIPH(e);
}

static uint8_t pool_pairs(br_engine_t *e)
{
	br_radio_caps_t caps;
	caps_of(e, &caps);
	uint8_t n = (uint8_t)(caps.max_pipelined_slots / 2u);
	if (BR_PERIPH(e) && n > 2u) {
		n--; /* the answers sent after their report still hold a slot each (voice and ACL): one pair for both */
	}
	return n < 2u ? 2u : n;
}

static uint8_t items_used(const br_sco_t *s)
{
	uint8_t n = 0;
	for (uint8_t i = 0; i < BR_SCO_FLIGHT; i++) {
		n = (uint8_t)(n + (s->it[i].used ? 1u : 0u));
	}
	return n;
}

static br_sco_item_t *item_free(br_sco_t *s)
{
	for (uint8_t i = 0; i < BR_SCO_FLIGHT; i++) {
		if (!s->it[i].used) {
			return &s->it[i];
		}
	}
	return NULL;
}

void br_sco_reset(br_engine_t *e)
{
	br_sco_t *s = &e->sco;
	const br_sco_diag_t keep = s->diag;
	memset(s, 0, sizeof(*s));
	s->diag    = keep;
	s->diag.on = 0u;
	s->turn_us = 600u;
	e->acl_slot_cap = 3u;
}

void br_sco_forget(br_engine_t *e)
{
	br_sco_t *s = &e->sco;
	for (uint8_t i = 0; i < BR_SCO_FLIGHT; i++) {
		s->it[i].used  = false;
		s->it[i].armed = false;
	}
	/* the next instance is found again from the clock: nothing queued is left to keep the order with */
	s->last_valid = false;
}

bool br_sco_busy(const br_engine_t *e)
{
	return items_used(&e->sco) != 0u;
}

uint8_t br_sco_add(br_engine_t *e, const uint8_t *p, uint8_t len)
{
	if (len < 10u) {
		return 0x12u;
	}
	const uint16_t handle = (uint16_t)((uint16_t)p[0] | ((uint16_t)(p[1] & 0x0Fu) << 8));
	const bool    esco = p[2] != 0u;
	const uint8_t lt = p[3], t = p[4], d = p[5], w = p[6], flags = p[7], n = p[8], idle = p[9];
	if (handle != BR_ACL_HANDLE_BASE || e->state != BR_STATE_CONNECTED || BR_RS_PHASE(e) != RS_NONE) {
		return 0x0Cu; /* Command Disallowed */
	}
	if ((t & 1u) || t < 6u || t > 18u || (d & 1u) || d >= t || (w != 0u && w != 2u) || n == 0u ||
	    n > BR_SCO_PKT_BYTES || (!esco && (w != 0u || n != BR_SCO_PKT_BYTES)) ||
	    (esco && (lt == 0u || lt > 7u || lt == e->lt_addr)) || (esco && t < 4u + w)) {
		return 0x12u; /* Invalid HCI Command Parameters */
	}
	if (!BR_PERIPH(e) && (w != 0u || t != 6u)) {
		br_radio_caps_t caps;
		caps_of(e, &caps);
		if (caps.rx_holds_next_slot) {
			return 0x12u; /* the ACL's room is a whole instance of 6 slots, with nothing in a window */
		}
	}
	if (e->ops.cancel_all && br_sco_busy(e)) {
		e->ops.cancel_all(e->ops.ctx); /* parameters changed under items already queued */
		e->pair_in_flight = false;
		br_slave_give_up(e);
	}
	br_sco_reset(e);
	br_sco_t *s = &e->sco;
	memset(&s->diag, 0, sizeof(s->diag));
	s->on      = true;
	s->esco    = esco;
	s->lt_addr = esco ? lt : e->lt_addr;
	s->t_ticks = (uint8_t)(2u * t);
	s->d_ticks = (uint8_t)(2u * d);
	s->w_ticks = (uint8_t)(2u * w);
	s->init2   = (flags & 0x02u) != 0u;
	s->len     = n;
	s->idle    = idle;
	s->quiet   = BR_PERIPH(e) ? SCO_QUIET : 0u;
	/* the test of the second free central slot, where there is one: a central whose radio holds the slot after a
	 * reception (an instance given up whole), or T 6 + W slots or more (at T 6 with a window the slot after it is the
	 * only free one: the ACL would never have room) */
	s->acl_second   = (flags & BR_SCO_FLAG_ACL_SECOND) != 0u && (gap_after_rx(e) || t >= 6u + w);
	s->diag.test_acl_second = s->acl_second ? 1u : 0u;
	s->diag.on      = 1u;
	s->diag.esco    = esco ? 1u : 0u;
	s->diag.t_slots = t;
	s->diag.w_slots = w;
	return 0x00u;
}

void br_sco_remove(br_engine_t *e)
{
	if (!br_sco_busy(e)) {
		br_sco_reset(e);
		return;
	}
	e->sco.stop = true; /* what is queued runs out first: the ACL stays clear of it until then */
}

void br_sco_host_data(br_engine_t *e, const uint8_t *h4, uint16_t len)
{
	br_sco_t *s = &e->sco;
	if (len < 4u || !s->on) {
		return;
	}
	uint16_t n = h4[3];
	if ((uint16_t)(4u + n) > len) {
		n = (uint16_t)(len - 4u);
	}
	const uint8_t *d = &h4[4];
	for (uint16_t i = 0; i < n; i++) {
		if (s->tx_count >= BR_SCO_TXQ) {
			s->tx_head = (uint16_t)((s->tx_head + 1u) % BR_SCO_TXQ); /* the oldest goes: latency stays bounded */
			s->tx_count--;
			s->diag.overruns++;
		}
		s->txq[(s->tx_head + s->tx_count) % BR_SCO_TXQ] = d[i];
		s->tx_count++;
	}
}

/* The payload of a new instance: the host's next bytes, or the idle byte when it has not given a whole packet. */
static void take_payload(br_sco_t *s)
{
	if (s->tx_count < s->len) {
		memset(s->tx_pay, s->idle, s->len);
		s->diag.underruns++;
		return;
	}
	for (uint8_t i = 0; i < s->len; i++) {
		s->tx_pay[i] = s->txq[s->tx_head];
		s->tx_head   = (uint16_t)((s->tx_head + 1u) % BR_SCO_TXQ);
	}
	s->tx_count = (uint16_t)(s->tx_count - s->len);
}

/* What goes out: nothing of the host's in clear while encryption pauses (enc_hold). */
static const uint8_t *clear_or_silent(br_engine_t *e)
{
	br_sco_t *s = &e->sco;
	if (e->enc_hold && !e->enc_tx_on) {
		memset(s->tx_pay, s->idle, s->len);
	}
	return s->tx_pay;
}

/* Instance clk's packet of the host, taken once whether the instance is sent, queued again after a refusal, missed
 * or given to the ACL: what the host sends stays paced by what it gets. SEQN goes on only for a packet built. */
static void inst_payload(br_sco_t *s, uint32_t clk, bool build)
{
	if (s->tx_have && s->tx_inst == clk) {
		return;
	}
	s->tx_inst       = clk;
	s->tx_have       = true;
	s->tx_seqn       = (uint8_t)(s->tx_seqn ^ (build ? 1u : 0u));
	s->tx_acked      = false;
	s->tx_win_queued = false;
	take_payload(s);
}

/* The instance received so far goes to the host. */
static void deliver(br_engine_t *e)
{
	br_sco_t *s = &e->sco;
	if (!s->rx_open || s->stop) {
		return;
	}
	s->rx_open = false;
	if (e->enc_hold && (!s->esco || !e->enc_rx_on)) {
		/* HV3 has no CRC: one side in cipher and the other not is loud noise. EV3 has one, but in clear anyone can send. */
		s->rx_got = false;
		s->rx_bad = false;
	}
	uint8_t h4[4 + BR_SCO_PKT_BYTES];
	uint8_t psf = 0u; /* Packet_Status_Flag: 0 correct, 1 possibly invalid, 2 nothing received */
	if (s->rx_got) {
		memcpy(&h4[4], s->rx_pay, s->len);
		s->diag.rx_ok++;
		if (s->rx_in_win) {
			s->diag.rx_window++;
		}
	} else if (s->rx_bad) {
		memcpy(&h4[4], s->rx_pay, s->len); /* what came, CRC failed */
		psf = 1u;
		s->diag.rx_bad++;
	} else {
		memset(&h4[4], 0, s->len);
		psf = 2u;
		s->diag.rx_none++;
	}
	s->diag.instances++;
	h4[0] = BR_H4_SCO;
	h4[1] = (uint8_t)(BR_SCO_HANDLE & 0xFFu);
	h4[2] = (uint8_t)(((BR_SCO_HANDLE >> 8) & 0x0Fu) | (uint8_t)(psf << 4));
	h4[3] = s->len;
	if (e->ops.hci_to_host) {
		e->ops.hci_to_host(e->ops.ctx, h4, (uint16_t)(4u + s->len));
	}
}

/* Instances whose slots were not queued: the host still gets their packets, in order, after those of the instances
 * before them that are still in flight. */
static void flush_lost_n(br_engine_t *e, bool force)
{
	br_sco_t *s = &e->sco;
	while (s->lost_n != 0u) {
		const uint32_t inst = s->lost_clk[0];
		for (uint8_t i = 0; i < BR_SCO_FLIGHT && !force; i++) {
			if (s->it[i].used && cdiff(s->it[i].inst_clk, inst) < 0) {
				return; /* its report first */
			}
		}
		force = false;
		deliver(e);
		s->rx_open   = true;
		s->rx_inst   = inst;
		s->rx_got    = false;
		s->rx_bad    = false;
		s->rx_heard  = false;
		s->rx_in_win = false;
		deliver(e);
		s->lost_n--;
		for (uint8_t i = 0; i < s->lost_n; i++) {
			s->lost_clk[i] = s->lost_clk[i + 1u];
		}
	}
}

static void flush_lost(br_engine_t *e)
{
	flush_lost_n(e, false);
}

static void lost(br_engine_t *e, uint32_t inst)
{
	br_sco_t *s = &e->sco;
	if (s->lost_n == BR_SCO_FLIGHT) {
		flush_lost_n(e, true); /* not expected (an item's report outstanding that long): the oldest out of turn */
	}
	s->lost_clk[s->lost_n++] = inst;
	flush_lost(e);
}

static void missed(br_engine_t *e, uint32_t inst, bool past, bool busy)
{
	inst_payload(&e->sco, inst, false);
	lost(e, inst);
	br_sco_diag_t *d = &e->sco.diag;
	d->missed++;
	if (past) {
		d->miss_late++;
	} else if (busy) {
		d->miss_busy++;
	} else {
		d->miss_refused++;
	}
}

/* What the report of a voice slot says, either role: heard on the link's LT_ADDR, and a good payload. */
static void instance_rx(br_engine_t *e, const br_sco_item_t *it, bool heard, bool good, bool bad, const uint8_t *pay)
{
	br_sco_t *s = &e->sco;
	if (good || bad || (heard && s->esco)) { /* SCO: a NULL is what the ACL answers to our HV3 when the link is gone */
		s->quiet = 0u;
	} else if (!it->window && s->quiet < 0xFFFFu) {
		s->quiet++;
	}
	if (!it->window) {
		if (s->rx_open) {
			deliver(e); /* the window of the instance before was never reported */
		}
		if (s->lost_n != 0u && cdiff(it->inst_clk, s->lost_clk[0]) > 0) {
			flush_lost(e); /* instances never queued before this one */
		}
		s->rx_open   = true;
		s->rx_inst   = it->inst_clk;
		s->rx_got    = good;
		s->rx_bad    = bad && !good;
		s->rx_heard  = heard;
		s->rx_in_win = false;
		if (good || bad) {
			memcpy(s->rx_pay, pay, s->len);
		}
		bool win = false;
		for (uint8_t i = 0; i < BR_SCO_FLIGHT; i++) {
			const br_sco_item_t *o = &s->it[i];
			win = win || (o->used && o->window && o->inst_clk == it->inst_clk);
		}
		if (!win && s->last_valid && !s->last_win && s->last_clk == it->inst_clk) {
			s->last_win = true; /* its window, not queued yet, can no longer be in time */
			s->diag.win_skipped++;
		}
		if (!win) {
			deliver(e);
			flush_lost(e);
		}
		return;
	}
	if (!s->rx_open || s->rx_inst != it->inst_clk) {
		flush_lost(e);
		return;
	}
	if (good && !s->rx_got) {
		s->rx_got    = true;
		s->rx_bad    = false;
		s->rx_in_win = true;
		memcpy(s->rx_pay, pay, s->len);
	} else if (good) {
		s->diag.dup++;
	} else if (bad && !s->rx_got && !s->rx_bad) {
		s->rx_bad = true;
		memcpy(s->rx_pay, pay, s->len);
	}
	s->rx_heard = s->rx_heard || heard;
	deliver(e);
	flush_lost(e);
}

/* The next voice item after the last one queued: the window of that instance, or the next reserved slot. */
static uint32_t next_cand(const br_sco_t *s, uint32_t earliest, bool *win)
{
	*win = false;
	if (!s->last_valid) {
		return next_reserved(s, earliest);
	}
	if (!s->last_win && s->esco && s->w_ticks != 0u) {
		*win = true;
		return (s->last_clk + 4u) & CLK_MASK;
	}
	return next_reserved(s, (s->last_clk + 4u) & CLK_MASK); /* past the last one (or its window) */
}

bool br_sco_pool_free(br_engine_t *e)
{
	return !e->sco.on || (uint8_t)(items_used(&e->sco) + 1u) <= pool_pairs(e);
}

bool br_sco_periph_acl_room(br_engine_t *e, uint32_t clk, uint32_t *from_clk, uint32_t *to_clk)
{
	const br_sco_t *s = &e->sco;
	if (!s->on || s->stop) {
		return br_sco_acl_room(e, from_clk, to_clk);
	}
	uint32_t rn = next_reserved(s, (clk + 1u) & CLK_MASK); /* the first reserved slot after clk */
	uint32_t a  = (rn - s->t_ticks) & CLK_MASK;            /* and the last one not after it */
	for (uint8_t i = 0; i < 16u && sco_given(s, rn); i++) {
		rn = (rn + s->t_ticks) & CLK_MASK;
	}
	const bool given = sco_given(s, a);
	a = (a + 4u + s->w_ticks) & CLK_MASK;
	uint32_t from = (cdiff(clk, a) < 0 && !given) ? a : clk;
	if (cdiff(rn, from) < 4) {
		from = (rn + 4u + s->w_ticks) & CLK_MASK; /* no slot left before it: the next instance's room */
		rn   = (rn + s->t_ticks) & CLK_MASK;
	}
	*from_clk = from;
	*to_clk   = rn;
	return true;
}

bool br_sco_acl_room(br_engine_t *e, uint32_t *from_clk, uint32_t *to_clk)
{
	const br_sco_t *s = &e->sco;
	if (!s->on) {
		return false;
	}
	if (s->stop) {
		/* removed: after what is still queued (past the central slot after its reception, rx_holds_next_slot) */
		const uint32_t after = gap_after_rx(e) ? 8u : 4u;
		bool any = false;
		for (uint8_t i = 0; i < BR_SCO_FLIGHT; i++) {
			const br_sco_item_t *it = &s->it[i];
			if (it->used && (!any || cdiff(it->clk + after, *from_clk) > 0)) {
				*from_clk = (it->clk + after) & CLK_MASK;
				any       = true;
			}
		}
		*to_clk = (*from_clk + 0x4000u) & CLK_MASK;
		return any;
	}
	if (!s->last_valid) {
		return false; /* voice starts first */
	}
	if (gap_after_rx(e)) {
		if (!s->yield_on || s->tx_inst != s->yield_last) {
			return false; /* only in an instance given to it */
		}
		/* after the instance's own (empty) slots, in its window if it has one (nothing of the voice goes there), ending
		 * a slot before the next instance; the test acl_second: in its slot 4, the next instance given up too */
		*from_clk = (s->yield_clk + (s->acl_second ? 8u : 4u)) & CLK_MASK;
		*to_clk   = (s->yield_clk + s->t_ticks - (s->acl_second ? 0u : 2u)) & CLK_MASK;
		return true;
	}
	*from_clk = (s->tx_inst + (s->acl_second ? 8u : 4u) + s->w_ticks) & CLK_MASK;
	*to_clk   = next_reserved(s, (s->tx_inst + 4u) & CLK_MASK);
	return true;
}

uint8_t br_sco_room_pos(const br_engine_t *e, uint32_t clk)
{
	const br_sco_t *s = &e->sco;
	if (!s->on || s->stop || s->t_ticks == 0u) {
		return 0u;
	}
	const uint32_t rn = next_reserved(s, (clk + 1u) & CLK_MASK);    /* the next instance after clk */
	const int32_t  in = cdiff(clk, (rn - s->t_ticks) & CLK_MASK); /* ticks into the instance clk is in */
	const int32_t  first = (int32_t)(4u + s->w_ticks);
	return in == first ? 1u : in == first + 4 ? 2u : 0u;
}

void br_sco_acl_count(br_engine_t *e, uint32_t clk, bool heard)
{
	br_sco_diag_t *d = &e->sco.diag;
	const uint8_t pos = br_sco_room_pos(e, clk);
	if (pos == 1u) {
		d->acl_first++;
		d->acl_heard_first += heard ? 1u : 0u;
	} else if (pos == 2u) {
		d->acl_second++;
		d->acl_heard_second += heard ? 1u : 0u;
	}
}

/* ==== Central ==== */

static bool central_queue(br_engine_t *e, uint32_t clk, bool win)
{
	br_sco_t *s = &e->sco;
	br_sco_item_t *it = item_free(s);
	if (!it) {
		return false;
	}
	if (!win) {
		inst_payload(s, clk, true);
		s->yield_on = false;
	}
	br_afh_state_t *afh   = br_i_afh_at(e, clk);
	const uint32_t rx_clk = (clk + 2u) & CLK_MASK;
	const uint32_t tx_us  = br_i_clk_to_us(e, clk);
	const uint8_t  ch     = br_hop_connection(e->local_ulap, clk, afh);
	const uint8_t  ch_rx  = afh->enabled ? ch : br_hop_connection(e->local_ulap, rx_clk, afh);
	const br_pkt_hdr_t hdr = { .lt_addr = s->lt_addr, .type = BR_PKT_HV3, .flow = 1u, .arqn = 0u,
	                           .seqn = s->esco ? s->tx_seqn : 0u };
	uint8_t ks[BR_SCO_PKT_BYTES + 2u];
	e0_cb_ctx_t e0 = { .kc_prime = e->kc_prime, .master_bdaddr = e->local_bdaddr, .clk = clk, .ks = ks,
	                   .ks_len = sizeof(ks) };
	if (e->enc_tx_on) {
		br_crypto_e0_keystream(e->kc_prime, e->local_bdaddr, clk, ks, sizeof(ks));
	}
	br_radio_tx_req_t tx;
	(void)br_air_build_sync_tx(e->local_cac_sw, e->local_uap, br_whiten_seed_clk(clk), &hdr, clear_or_silent(e), s->len,
			s->esco, e->enc_tx_on ? br_i_e0_cipher : NULL, e->enc_tx_on ? &e0 : NULL, ch, tx_us, e->knobs.tx_mode,
			&tx);
	const uint8_t phase = win ? PHASE_SCO_WIN : PHASE_SCO;
	tx.slot_tag = TAG_MAKE(phase, clk);

	br_radio_rx_req_t rx;
	memset(&rx, 0, sizeof(rx));
	rx.anchor_us       = tx_us + BR_SLOT_US;
	rx.rx_sync_win_us  = 80u;
	rx.max_duration_us = SCO_RX_DUR_US;
	rx.chan_1mhz       = ch_rx;
	rx.access_addr     = (uint32_t)(e->local_cac_sw & 0xFFFFFFFFULL);
	rx.max_len         = s->esco ? BR_RX_LEN_EV3 : BR_RX_LEN_1SLOT;
	rx.slot_tag        = TAG_MAKE(phase, rx_clk);

	br_radio_caps_t caps;
	caps_of(e, &caps);
	const uint32_t now = br_i_now(e);
	if ((int32_t)(tx.anchor_us - tx.lead_us - caps.sched_lead_us - now) < 0 ||
	    e->ops.schedule_tx_rx(e->ops.ctx, &tx, &rx) != 0) {
		return false; /* built too late, or refused */
	}
	memset(it, 0, sizeof(*it));
	it->used        = true;
	it->window      = win;
	it->clk         = clk;
	it->inst_clk    = s->tx_inst;
	it->rx_tag      = rx.slot_tag;
	it->deadline_us = rx.anchor_us + rx.max_duration_us + SCO_GUARD_US;
	it->seqn        = hdr.seqn;
	it->chan        = ch;
	if (win) {
		s->tx_win_queued = true;
	}
	return true;
}

/* Central, an instance given to the ACL: our packet in its reserved slot alone, without the reception of the peer's
 * (so the slot after it is free for the ACL on a radio that holds the slot after a reception). False when the radio
 * has no room or it is too late. */
static bool central_queue_tx_only(br_engine_t *e, uint32_t clk)
{
	br_sco_t *s = &e->sco;
	br_sco_item_t *it = item_free(s);
	if (!it || !e->ops.schedule_tx) {
		return false;
	}
	br_afh_state_t *afh = br_i_afh_at(e, clk);
	const uint32_t tx_us = br_i_clk_to_us(e, clk);
	const uint8_t  ch    = br_hop_connection(e->local_ulap, clk, afh);
	inst_payload(s, clk, true);
	const br_pkt_hdr_t hdr = { .lt_addr = s->lt_addr, .type = BR_PKT_HV3, .flow = 1u, .arqn = 0u,
	                           .seqn = s->esco ? s->tx_seqn : 0u };
	uint8_t ks[BR_SCO_PKT_BYTES + 2u];
	e0_cb_ctx_t e0 = { .kc_prime = e->kc_prime, .master_bdaddr = e->local_bdaddr, .clk = clk, .ks = ks,
	                   .ks_len = sizeof(ks) };
	if (e->enc_tx_on) {
		br_crypto_e0_keystream(e->kc_prime, e->local_bdaddr, clk, ks, sizeof(ks));
	}
	br_radio_tx_req_t tx;
	(void)br_air_build_sync_tx(e->local_cac_sw, e->local_uap, br_whiten_seed_clk(clk), &hdr, clear_or_silent(e), s->len,
			s->esco, e->enc_tx_on ? br_i_e0_cipher : NULL, e->enc_tx_on ? &e0 : NULL, ch, tx_us, e->knobs.tx_mode,
			&tx);
	tx.slot_tag = TAG_MAKE(PHASE_SCO, clk);
	br_radio_caps_t caps;
	caps_of(e, &caps);
	if ((int32_t)(tx.anchor_us - tx.lead_us - caps.sched_lead_us - br_i_now(e)) < 0 ||
	    e->ops.schedule_tx(e->ops.ctx, &tx) != 0) {
		return false;
	}
	memset(it, 0, sizeof(*it));
	it->used        = true;
	it->tx_only     = true;
	it->clk         = clk;
	it->inst_clk    = s->tx_inst;
	it->tx_tag      = tx.slot_tag;
	it->rx_tag      = 0xFFFFFFFFu; /* no reception: freed by its TX report */
	it->deadline_us = tx_us + 2u * BR_SLOT_US + SCO_GUARD_US;
	it->seqn        = hdr.seqn;
	return true;
}

/* Central, rx_holds_next_slot: instance cand goes to the ACL (and the next one with the test acl_second: the ACL's
 * reception in slot 5 holds its slot 0). Our packet still goes out in it where the radio has room (the peer's is
 * lost); with acl_second both instances are given up whole. */
static void central_yield(br_engine_t *e, uint32_t cand)
{
	br_sco_t *s = &e->sco;
	const uint8_t n = s->acl_second ? 2u : 1u;
	uint32_t c = cand;
	for (uint8_t i = 0; i < n; i++) {
		c = (cand + (uint32_t)i * s->t_ticks) & CLK_MASK;
		if (!s->acl_second && central_queue_tx_only(e, c)) {
			s->diag.yield_tx++;
		} else {
			inst_payload(s, c, false); /* the host's packet for it is dropped */
		}
		lost(e, c); /* the peer's packet of it */
		s->diag.yielded++;
	}
	s->yield_on    = true;
	s->yield_clk   = cand;
	s->yield_last  = c;
	s->since_yield = 0u;
	s->last_valid  = true;
	s->last_clk    = c;
	s->last_win    = true;
}

static void central_fill(br_engine_t *e, bool acl_wants, bool hold)
{
	br_sco_t *s = &e->sco;
	const uint8_t pool = pool_pairs(e);
	const bool gap = gap_after_rx(e);
	for (uint8_t guard = 0; guard < 8u; guard++) {
		const uint8_t used  = items_used(s);
		const uint8_t acl_n = e->pair_in_flight ? 1u : 0u;
		if (used >= BR_SCO_FLIGHT || (uint8_t)(used + acl_n) >= pool) {
			return;
		}
		const uint32_t earliest = br_i_pick_clk(e, 0u, 0u);
		if (gap && s->yield_on) {
			/* the instance given to the ACL: the next one waits for its pair, or until its first slot is past */
			if (acl_n || cdiff(earliest, (s->yield_clk + (s->acl_second ? 8u : 4u)) & CLK_MASK) > 0) {
				s->yield_on = false;
			} else {
				return;
			}
		}
		bool win = false;
		const uint32_t cand = next_cand(s, earliest, &win);
		const bool late    = cdiff(cand, earliest) < 0 ||
		                     (e->pair_in_flight && cdiff(cand, (e->acl_end_clk + (gap ? 2u : 0u)) & CLK_MASK) < 0);
		if (win && gap) {
			s->diag.win_skipped++; /* its first slot follows the reception before it */
			s->last_clk = cand;
			s->last_win = true;
			continue;
		}
		if (win) {
			const uint8_t want = (uint8_t)(used + acl_n + 1u + ((acl_wants && !acl_n) ? 1u : 0u));
			if (late || want > pool || !central_queue(e, cand, true)) {
				s->diag.win_skipped++;
			}
			s->last_clk = cand;
			s->last_win = true;
			continue;
		}
		if (!late && cdiff(cand, earliest) > (int32_t)s->t_ticks) {
			return; /* more than an instance ahead: later */
		}
		if (gap && !late && acl_wants && !acl_n && s->last_valid &&
		    s->since_yield >= (s->quiet >= SCO_QUIET ? 1u : br_i_acl_work(e) ? BR_SCO_YIELD_WORK : BR_SCO_YIELD_IDLE)) {
			central_yield(e, cand);
			return; /* the ACL's turn */
		}
		if (s->since_yield < 0xFFFFu) {
			s->since_yield++;
		}
		if (!gap && !late && hold && acl_wants && !acl_n && s->last_valid &&
		    cdiff((cand - s->t_ticks + (s->acl_second ? 8u : 4u) + s->w_ticks) & CLK_MASK, earliest) >= 0 &&
		    (uint8_t)(used + 1u) <= pool) {
			return; /* the ACL's room before it (br_sco_acl_room) can still be reached: the ACL first */
		}
		const bool ok = !late && central_queue(e, cand, false);
		if (!ok) {
			const bool past = cdiff(cand, earliest) < 0;
			missed(e, cand, past, !past && late);
		}
		s->last_valid = true;
		s->last_clk   = cand;
		s->last_win   = !ok || !s->esco || s->w_ticks == 0u; /* no window to come */
	}
}

/* ==== Peripheral ==== */

#if SOFTBR_WITH_INCOMING
static bool periph_queue(br_engine_t *e, uint32_t clk, bool win, uint32_t early, uint32_t m)
{
	br_sco_t *s = &e->sco;
	br_sco_item_t *it = item_free(s);
	if (!it || !e->ops.schedule_rx_reply) {
		return false;
	}
	if (!win) {
		inst_payload(s, clk, true);
	}
	memset(it, 0, sizeof(*it));
	br_afh_state_t *afh   = br_i_afh_at(e, clk);
	const uint32_t expect = br_slave_us_of(e, clk);
	const uint32_t rclk   = (clk + 2u) & CLK_MASK;
	const uint8_t  ch     = br_hop_connection(e->peer_ulap, clk, afh);
	const uint8_t  rch    = afh->enabled ? ch : br_hop_connection(e->peer_ulap, rclk, afh);
	uint8_t ks[BR_SCO_PKT_BYTES + 2u];
	if (e->enc_rx_on) {
		br_crypto_e0_keystream(e->kc_prime, e->peer_bdaddr, clk, ks, sizeof(ks));
	}
	br_fast_rx_prepare(&it->fast, e->peer_dac_sw, e->peer_uap, br_whiten_seed_clk(clk), e->enc_rx_on ? ks : NULL,
			sizeof(ks));
	br_fast_rx_set_sync(&it->fast, s->len, s->esco);

	e0_cb_ctx_t e0 = { .kc_prime = e->kc_prime, .master_bdaddr = e->peer_bdaddr, .clk = rclk, .ks = ks,
	                   .ks_len = sizeof(ks) };
	if (e->enc_tx_on) {
		br_crypto_e0_keystream(e->kc_prime, e->peer_bdaddr, rclk, ks, sizeof(ks));
	}
	const uint8_t seed = br_whiten_seed_clk(rclk);
	const uint32_t at  = expect + BR_SLOT_US;
	br_pkt_hdr_t h = { .lt_addr = s->lt_addr, .type = BR_PKT_HV3, .flow = 1u, .arqn = 0u,
	                   .seqn = s->esco ? s->tx_seqn : 0u };
	(void)br_air_build_sync_tx(e->peer_dac_sw, e->peer_uap, seed, &h, clear_or_silent(e), s->len, s->esco,
			e->enc_tx_on ? br_i_e0_cipher : NULL, e->enc_tx_on ? &e0 : NULL, rch, at, e->knobs.tx_mode,
			&it->reply[0]);
	h.type = BR_PKT_NULL;
	(void)br_air_build_sync_tx(e->peer_dac_sw, e->peer_uap, seed, &h, NULL, 0u, false, NULL, NULL, rch, at,
			e->knobs.tx_mode, &it->reply[1]);
	const uint8_t phase = win ? PHASE_SCO_WIN : PHASE_SCO;
	it->reply[0].slot_tag = TAG_MAKE(phase, rclk);
	it->reply[1].slot_tag = TAG_MAKE(phase, rclk);
	it->reply_white       = br_fast_header_white(seed);

	br_radio_rx_req_t rx;
	memset(&rx, 0, sizeof(rx));
	rx.anchor_us       = expect - early;
	rx.rx_sync_win_us  = (uint16_t)(early + m);
	rx.max_len         = s->esco ? BR_RX_LEN_EV3 : BR_RX_LEN_1SLOT;
	rx.max_duration_us = (uint16_t)(early + m + 64u + ((uint32_t)rx.max_len + 2u) * 8u);
	rx.chan_1mhz       = ch;
	rx.access_addr     = (uint32_t)(e->peer_dac_sw & 0xFFFFFFFFULL);
	rx.sync_word       = e->peer_dac_sw;
	rx.slot_tag        = TAG_MAKE(phase, clk);

	it->used        = true;
	it->window      = win;
	it->clk         = clk;
	it->inst_clk    = s->tx_inst;
	it->rx_tag      = rx.slot_tag;
	it->seqn        = s->esco ? s->tx_seqn : 0u;
	it->expect_us   = expect;
	it->deadline_us = expect + 2u * BR_SLOT_US + SCO_GUARD_US;
	it->armed       = true;
	if (e->ops.schedule_rx_reply(e->ops.ctx, &rx, &it->reply[0]) != 0) {
		it->armed = false;
		it->used  = false;
		return false;
	}
	if (win) {
		s->tx_win_queued = true;
	}
	return true;
}

static void periph_fill(br_engine_t *e, bool hold)
{
	br_sco_t *s = &e->sco;
	const uint8_t pool = pool_pairs(e);
	for (uint8_t guard = 0; guard < 8u; guard++) {
		const uint8_t used  = items_used(s);
		const uint8_t acl_n = e->sl.x.armed ? 1u : 0u;
		if (used >= BR_SCO_FLIGHT || (uint8_t)(used + acl_n) >= pool) {
			return;
		}
		uint32_t early = 0, m = 0;
		const uint32_t earliest = br_slave_voice_window(e, &early, &m);
		bool win = false;
		const uint32_t cand = next_cand(s, earliest, &win);
		/* no time order here: the peripheral's radio (ESP32-C6) takes items in any order, and the exchange is in the
		 * ACL's room, clear of every voice slot; but one armed before voice began may sit on a voice slot */
		const bool on_x = e->sl.x.armed && cdiff((cand + 4u) & CLK_MASK, e->sl.x.clk) > 0 &&
		                  cdiff(cand, e->acl_end_clk) < 0;
		const bool late = cdiff(cand, earliest) < 0 || on_x;
		if (win) {
			/* the peripheral listens to its ACL all the time: a window only with room for that exchange too */
			if (late || (uint8_t)(used + 2u) > pool || !periph_queue(e, cand, true, early, m)) {
				s->diag.win_skipped++;
			}
			s->last_clk = cand;
			s->last_win = true;
			continue;
		}
		if (!late && cdiff(cand, earliest) > (int32_t)s->t_ticks) {
			return;
		}
		if (!late && hold && !acl_n && s->last_valid &&
		    cdiff((cand - s->t_ticks + 4u + s->w_ticks) & CLK_MASK, earliest) >= 0 && (uint8_t)(used + 1u) <= pool) {
			return; /* the exchange first, in the room before it */
		}
		if (!late && sco_given(s, cand)) {
			inst_payload(s, cand, false); /* the host's rhythm goes on */
			lost(e, cand);
			s->diag.yielded++;
			s->last_valid = true;
			s->last_clk   = cand;
			s->last_win   = true;
			continue;
		}
		const bool ok = !late && periph_queue(e, cand, false, early, m);
		if (!ok && !late) {
			/* refused (every radio slot taken, ESP32-C6: those of the exchange and the instance before): again at
			 * the next report, while it can still be reached */
			s->diag.refusals++;
			return;
		}
		if (!ok) {
			missed(e, cand, cdiff(cand, earliest) < 0, on_x);
		}
		s->last_valid = true;
		s->last_clk   = cand;
		s->last_win   = !ok || !s->esco || s->w_ticks == 0u;
	}
}
#else
static void periph_fill(br_engine_t *e, bool hold) { (void)e; (void)hold; }
#endif

void br_sco_fill(br_engine_t *e, bool acl_wants)
{
	if (!e->sco.on || e->state != BR_STATE_CONNECTED || BR_RS_PHASE(e) != RS_NONE) {
		return;
	}
	if (e->sco.stop) {
		if (!br_sco_busy(e)) {
			br_sco_reset(e);
		}
		return;
	}
	e->sco.acl_wants = acl_wants;
	if (BR_PERIPH(e)) {
		if (BR_SL_ST(e) == SL_LINK) {
			periph_fill(e, true);
		}
	} else {
		central_fill(e, acl_wants, true);
	}
}

void br_sco_fill_after_acl(br_engine_t *e)
{
	if (!e->sco.on || e->sco.stop || e->state != BR_STATE_CONNECTED || BR_RS_PHASE(e) != RS_NONE) {
		return;
	}
	if (BR_PERIPH(e)) {
		if (BR_SL_ST(e) == SL_LINK) {
			periph_fill(e, false);
		}
	} else {
		central_fill(e, e->sco.acl_wants, false);
	}
}

/* ==== Reports ==== */

static br_sco_item_t *item_of_rx(br_sco_t *s, uint32_t tag)
{
	for (uint8_t i = 0; i < BR_SCO_FLIGHT; i++) {
		if (s->it[i].used && s->it[i].rx_tag == tag) {
			return &s->it[i];
		}
	}
	return NULL;
}

#if SOFTBR_WITH_INCOMING
static void periph_rx(br_engine_t *e, br_sco_item_t *it, const br_radio_rx_ind_t *ind)
{
	br_sco_t *s = &e->sco;
	if (!it->picked && !ind->skipped) {
		br_fast_rx_decode(&it->fast, ind, &it->res, it->body); /* a radio that did not ask: no answer went out */
		it->heard = it->res.hec_ok && it->res.hdr.lt_addr == s->lt_addr;
		it->got   = it->heard && it->res.hdr.type == BR_PKT_HV3 && it->res.crc_ok && !it->res.cut_off;
	}
	const uint32_t now = br_i_now(e);
	const br_fast_res_t *r = &it->res;
	bool bad = false;
	if (!ind->skipped && it->heard) {
		br_slave_t *sl = &e->sl;
		if (ind->rx_timestamp_us != 0u) {
			sl->pclk    = it->clk; /* follow the central's clock */
			sl->pclk_us = ind->rx_timestamp_us;
		}
		sl->sync_us        = now;
		e->last_peer_rx_us = now;
		bad = (r->hdr.type == BR_PKT_HV3) && !it->got;
	}
	const uint32_t lat = now - (it->expect_us + 2u * BR_SLOT_US);
	if (lat < 5000u) {
		s->turn_us = (uint16_t)((lat >= s->turn_us) ? lat : s->turn_us - (s->turn_us - lat + 15u) / 16u);
	}
	if (it->window && it->acked && !s->tx_acked) {
		s->tx_acked = true;
		s->diag.tx_acked++;
	}
	instance_rx(e, it, it->heard, it->got, bad, it->body);
}
#else
static void periph_rx(br_engine_t *e, br_sco_item_t *it, const br_radio_rx_ind_t *ind) { (void)e; (void)it; (void)ind; }
#endif

static void central_rx(br_engine_t *e, br_sco_item_t *it, const br_radio_rx_ind_t *ind)
{
	br_sco_t *s = &e->sco;
	bool heard = false, good = false, bad = false;
	br_rx_decoded_t dec;
	memset(&dec, 0, sizeof(dec));
	if (!ind->skipped && ind->sync_matched) {
		const uint32_t rx_clk = (it->clk + 2u) & CLK_MASK;
		e0_cb_ctx_t e0 = { .kc_prime = e->kc_prime, .master_bdaddr = e->local_bdaddr, .clk = rx_clk };
		const bool ok = br_air_extract_sync(e->local_cac_sw, e->local_uap, br_whiten_seed_clk(rx_clk),
				e->enc_rx_on ? br_i_e0_cipher : NULL, e->enc_rx_on ? &e0 : NULL, ind, s->len, s->esco, &dec);
		heard = ok && dec.hec_ok && dec.hdr.lt_addr == s->lt_addr;
	}
	if (!ind->skipped) {
		br_i_chan_count(e, it->chan, heard); /* the hop map's statistics (btc_afh.h) while the ACL is quiet */
	}
	if (heard) {
		e->last_peer_rx_us = br_i_now(e);
		if (dec.hdr.type == BR_PKT_HV3) {
			good = dec.crc_ok;
			bad  = !dec.crc_ok;
		}
		if (s->esco && dec.hdr.arqn != 0u && !s->tx_acked && it->inst_clk == s->tx_inst) {
			s->tx_acked = true;
			s->diag.tx_acked++;
		}
	}
	instance_rx(e, it, heard, good, bad, dec.body);
}

bool br_sco_on_rx(br_engine_t *e, uint32_t slot_tag, const br_radio_rx_ind_t *ind)
{
	const uint8_t phase = (uint8_t)TAG_PHASE(slot_tag);
	if (phase != PHASE_SCO && phase != PHASE_SCO_WIN) {
		return false;
	}
	br_sco_t *s = &e->sco;
	br_sco_item_t *it = s->on ? item_of_rx(s, slot_tag) : NULL;
	if (it == NULL) {
		return true; /* given up, or from before BR_VS_SCO_REMOVE */
	}
	it->used  = false;
	if (BR_PERIPH(e)) {
		it->armed = false;
		periph_rx(e, it, ind);
	} else {
		central_rx(e, it, ind);
	}
	br_i_schedule_next_step(e);
	return true;
}

bool br_sco_on_tx(br_engine_t *e, uint32_t slot_tag, bool skipped)
{
	const uint8_t phase = (uint8_t)TAG_PHASE(slot_tag);
	if (phase != PHASE_SCO && phase != PHASE_SCO_WIN) {
		return false;
	}
	br_sco_t *s = &e->sco;
	for (uint8_t i = 0; i < BR_SCO_FLIGHT; i++) {
		br_sco_item_t *it = &s->it[i];
		if (it->used && it->tx_only && it->tx_tag == slot_tag) {
			it->used = false; /* our packet alone in an instance given to the ACL: done */
			if (!skipped) {
				s->diag.tx++;
				e->stats.slots_tx++;
			}
			br_i_schedule_next_step(e);
			return true;
		}
	}
	if (!skipped) {
		e->sco.diag.tx++;
		e->stats.slots_tx++;
		if (phase == PHASE_SCO_WIN) {
			e->sco.diag.tx_retx++;
		}
	}
	return true;
}

uint32_t br_sco_next_deadline(const br_engine_t *e, bool *any)
{
	const br_sco_t *s = &e->sco;
	uint32_t d = 0;
	*any = false;
	for (uint8_t i = 0; i < BR_SCO_FLIGHT; i++) {
		if (s->it[i].used && (!*any || (int32_t)(s->it[i].deadline_us - d) < 0)) {
			d    = s->it[i].deadline_us;
			*any = true;
		}
	}
	return d;
}

bool br_sco_overdue(br_engine_t *e, uint32_t now)
{
	bool any = false;
	const uint32_t d = br_sco_next_deadline(e, &any);
	return any && (int32_t)(now - d) >= 0;
}

/* ==== The radio interrupt (peripheral) ==== */

#if SOFTBR_WITH_INCOMING
static inline br_sco_item_t * BR_ISR_CODE isr_item(br_sco_t *s, uint32_t rx_tag)
{
	for (uint8_t i = 0; i < BR_SCO_FLIGHT; i++) {
		br_sco_item_t *it = &s->it[i];
		if (it->armed && it->rx_tag == rx_tag) {
			return it;
		}
	}
	return NULL;
}

uint8_t BR_ISR_CODE br_sco_peek(br_engine_t *e, uint32_t rx_tag, const br_radio_rx_ind_t *ind, bool *ours)
{
	const uint8_t phase = (uint8_t)TAG_PHASE(rx_tag);
	*ours = (phase == PHASE_SCO || phase == PHASE_SCO_WIN);
	if (!*ours) {
		return 0u;
	}
	br_sco_t *s = &e->sco;
	br_sco_item_t *it = isr_item(s, rx_tag);
	br_fast_res_t r;
	if (it == NULL || it->picked || !br_fast_rx_header(&it->fast, ind, &r) || r.hdr.lt_addr != s->lt_addr) {
		return 0u;
	}
	const bool answer = r.hdr.type == BR_PKT_HV3 || r.hdr.type == BR_PKT_POLL;
	return (uint8_t)(1u | (answer ? BR_PEEK_ANSWER : 0u));
}

const br_radio_tx_req_t * BR_ISR_CODE br_sco_pick_reply(br_engine_t *e, uint32_t rx_tag, const br_radio_rx_ind_t *ind,
		bool *ours)
{
	const uint8_t phase = (uint8_t)TAG_PHASE(rx_tag);
	*ours = (phase == PHASE_SCO || phase == PHASE_SCO_WIN);
	if (!*ours) {
		return NULL;
	}
	br_sco_t *s = &e->sco;
	br_sco_item_t *it = isr_item(s, rx_tag);
	if (it == NULL || it->picked) {
		return NULL;
	}
	it->picked = true;
	if (ind->skipped) {
		return NULL;
	}
	br_fast_rx_decode(&it->fast, ind, &it->res, it->body);
	const br_fast_res_t *r = &it->res;
	if (!r->hec_ok || r->hdr.lt_addr != s->lt_addr) {
		return NULL;
	}
	it->heard = true;
	const bool voice = (r->hdr.type == BR_PKT_HV3);
	it->got = voice && r->crc_ok && !r->cut_off;
	if (!voice && r->hdr.type != BR_PKT_POLL) {
		return NULL; /* a NULL wants no answer */
	}
	bool data = true;
	uint8_t arqn = 0u;
	if (s->esco) {
		if (it->window) {
			if (r->hdr.arqn != 0u) {
				it->acked = true; /* our packet of the reserved slot came through */
				data      = false;
			}
			arqn = (uint8_t)(((s->isr_inst == it->inst_clk && s->isr_got) || it->got) ? 1u : 0u);
		} else {
			s->isr_inst = it->inst_clk;
			s->isr_got  = it->got;
			arqn        = it->got ? 1u : 0u;
		}
	}
	br_radio_tx_req_t *tx = &it->reply[data ? 0 : 1];
	const br_pkt_hdr_t h = { .lt_addr = s->lt_addr, .type = data ? BR_PKT_HV3 : BR_PKT_NULL, .flow = 1u,
	                         .arqn = arqn, .seqn = it->seqn };
	(void)br_fast_tx_set_header(tx, it->reply_white, e->peer_uap, &h);
	if (ind->rx_timestamp_us != 0u) {
		tx->anchor_us = ind->rx_timestamp_us + BR_SLOT_US; /* one slot after the packet as it came */
	}
	it->replied         = true;
	e->sl.busy_until_us = tx->anchor_us + tx->duration_us;
	return tx;
}
#endif /* SOFTBR_WITH_INCOMING */
#endif /* SOFTBR_WITH_VOICE */
