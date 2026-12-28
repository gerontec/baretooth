/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Two Soft-BR engines over one simulated air: one inquires and pages (the central), the other scans and answers
 * (the peripheral, br_slave.c). Each has its own clock (offset and drift), its own radio with the scheduler's lead,
 * the time it needs from the end of an RX to an answer, and packet loss. The script runs inquiry, page, LMP both
 * ways, L2CAP frames both ways in 1-slot and 3-slot packets, encryption, AFH, a long stream and the supervision
 * timeout; then the same with the roles swapped.
 *
 * usage: sim_duplex [--c6] [--c3] [--loss PCT] [--turn US] [--drift PPM] [--stream N] [--seed S] [--clock-start US] [--quiet]
 *                   [--foreign SEED] [--switch] [--switch-no-reply]
 * --switch (local change): node 1 opens the link, then role switches both ways: asked by the peripheral, by the
 *       central, with a side gone deaf (both fall back), with encryption stopped and started again, under AFH
 * --switch-no-reply (local change): node 1, the central, has no peripheral role; the peripheral asks, node 1's
 *       controller refuses (0x11), the peripheral falls back (0x35), the old link goes on
 * --c3: the central receives as the ESP32-C3 does (local change): to a length byte of the sync word, LAP[13:6], or
 *       LAP[21:14] in a window for 3-slot packets, whose access address is then sync word bits 8..39; in the voice
 *       runs also its schedule: a reception that took a packet keeps the radio until 84 us after the length byte's
 *       bytes, and an item whose pre-fetch (150 us before it starts) falls in that time never starts (on the chip the
 *       schedule then stalls for good), so the runs check that none does
 * --clk (local change): where the Bluetooth clocks start: 0x07FF0000 for CLK27 to turn over after 20 s, 0x0FFF0000 for the
 *       whole clock
 * --clock-start: where the nodes' microsecond clocks start (e.g. 0x7FFF0000 to cross 2^31, 0xFFFF0000 for 2^32)
 * --voice MODE (local change): instead of the usual script, a voice link both ways on each node as the central:
 *       sco (HV3, Tsco 6), esco (EV3, Tesco 6, no window) or esco-w (EV3 with a 2-slot retransmission window),
 *       encrypted, alone and with L2CAP frames both ways, then removed; --pool N: radio items at once (default 4)
 * --audio cvsd|msbc (local change, built with SIM_VOICE_AUDIO=1 and voice_audio.c): with --voice, the packets carry
 *       a tone from each node through the voice codec (CVSD, or mSBC in two packets a frame) and its concealment; the
 *       tone that arrives is fitted and its SNR printed and checked, both ways
 * --lmp-peer CASE (local change, built with SIM_LMP=1 and btc_lmp.cpp): with --voice, the link is negotiated: node 0
 *       runs our LMP (btc_lmp.cpp, through the engines and the air), node 1 a scripted peer of another make: insist-w2
 *       (it wants a 2-slot window, always), offer-t12 (it asks first for 2-EV3 at Tesco 12, then EV5), refuse-esco (it
 *       refuses every eSCO request: 0x1A) or race (it asks at the same moment as we do). Node 0 is the central, then
 *       the peripheral (with --c3 the central only: the C3's limits are the central's). The voice mode is the outcome
 * --voice-end <rounds> (local change): with --voice, the peripheral lets go of the voice slots first and then has an
 *   answer to send, as at the end of a call; the central gets it within 400 ms (with --p-build, a peripheral that
 *   cannot listen in every slot, within 250 ms on average and 1.2 s at most).
 * --no-report PCT (local change): instead of the usual script, frames and LMP PDUs both ways while that share of the
 *   peripheral's reports is lost (run_reports).
 * --voice-late <ms> (local change): with --voice, the peripheral reserves the voice slots that long before the central,
 * as it does until its LMP_accepted is heard, with the central idle; at each offset an instance has. The link has to hold.
 * --afh-change (local change): with --voice, a phase without loss and without map changes, then one with six hop map
 *       changes (LMP_set_afh with an instant): no packet lost beyond the first phase's, nothing sent off the map
 * --search N (local change): instead of the usual script, N searches (inquiries of 5.12 s, ended when the
 *       device and its extended inquiry response are in) by node 0, at random times, for node 1, which is discoverable and connectable: how many find it, how
 *       fast, and its extended inquiry response (each packet type in turn). One in 200 may find nothing
 * --sniff T A O (local change): instead of the usual script, a link in Sniff mode with Tsniff T, Sniff_Attempt A and
 *       Sniff_Timeout O (slots), entered and left from either side: every packet of the central begins in a slot that
 *       the rules of the specification (written down here a second time) say the peripheral listens in, an idle link
 *       meets once per interval, frames both ways and a new hop map get through, and either side can end the link
 * --acl-second (local change): with --voice, the central sends its ACL in the second free central slot of an instance
 *       only (BR_SCO_FLAG_ACL_SECOND, a test of how the peripheral hears a central of another make)
 */
#include "br_engine_int.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NODES  2
#define ITEMS  24
#define XMITS  64
#define DEFERS 64
#define NS     1000LL

static int g_fail;
#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		fprintf(stderr, "SIM FAIL [%s:%d]: ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\n"); \
		g_fail = 1; \
		return 1; \
	} \
} while (0)

enum { IT_FREE = 0, IT_TX, IT_RX, IT_RXR };

typedef struct {
	uint8_t kind;
	int64_t t_start;   /* TX: first bit on the air; RX: the window opens */
	int64_t t_close;   /* RX: the window closes (an access code must start before) */
	int64_t t_end;     /* TX: last bit */
	int64_t t_put;     /* local change: when it was queued */
	br_radio_tx_req_t tx;
	br_radio_rx_req_t rx;
} item_t;

typedef struct {
	uint32_t seq;
	int64_t  t_air;    /* first bit of the radio's frame */
	int64_t  t_end;
	uint8_t  chan;
	int      from;
	bool     lost[NODES];
	size_t   bits;
	uint8_t  air[300];
} xmit_t;

enum { DF_RX = 1, DF_TX };

typedef struct {
	uint8_t kind;
	int     node;
	int64_t t;
	uint32_t tag;
	bool    skipped;
	bool    unread; /* local change: --no-report */
	br_radio_rx_ind_t ind;
	uint8_t raw[260];
} defer_t;

static bool g_aes; /* local change: --aes, AES-CCM where the runs encrypt */
static const uint8_t k_iv[8] = { 0x70u, 0x61u, 0x52u, 0x43u, 0x34u, 0x25u, 0x16u, 0x07u };
#define BR_RX_LEN_1SLOT_SIM 40u /* br_engine_int.h: what the engine asks for when it waits for a 1-slot packet */
#define BR_RX_LEN_MIC_SIM   46u /* local change: a 1-slot packet with a MIC (--aes); its 3-slot window asks for 203 */
#define BR_RX_LEN_EV3_SIM   42u /* local change, voice: and for an EV3; more is a window for 3-slot packets */

typedef struct {
	bool     inq_result;
	uint8_t  found[6];
	uint16_t clk_off;
	uint8_t  inq_ext;     /* local change: the result was an extended one: 1 without data, 2 with */
	uint8_t  eir[240];
	bool     inq_done;
	bool     conn;
	uint8_t  conn_status;
	bool     conn_req;
	bool     disconn;
	uint8_t  disc_reason;
	uint32_t credits_back;
	uint32_t lmp_rx;
	uint32_t lmp_cnt, lmp_bad; /* local change: run_reports: LMP_name_req with a running number, those out of order */
	uint8_t  last_lmp[17];
	uint8_t  last_lmp_len;
	uint32_t sdu_rx;
	uint32_t sdu_bad;
	uint32_t next_seq;
	uint64_t bytes_rx;
	bool     enc_on;
	uint8_t  enc_due;     /* local change: the central's LMP_start or stop_encryption_req to answer (step) */
	uint32_t enc_wait_us; /* ... after this time: how long the host's task takes to get to it */
	int64_t  enc_at;
	bool     sniff;       /* local change, --sniff: LMP_sniff_req and LMP_unsniff_req are answered as a host does */
	uint32_t sniffs;      /* ... and how often it changed the mode */
	uint8_t  sniff_flags; /* ... "timing control flags" of the last LMP_sniff_req */
	bool     enc_next;    /* local change: encryption was reported, our next LMP is due (step) */
	uint8_t  kc[16];
	bool     answer_enc;  /* as the peripheral, answer LMP_start_encryption_req */
	/* local change, voice: packets from the engine (one per instance), and ours back, one for each */
	bool     voice;
	uint32_t v_rx;
	uint32_t v_good;      /* packet status 0 and the pattern of its sequence number */
	uint32_t v_corrupt;   /* packet status 0, wrong bytes (an HV3 has no CRC) */
	uint32_t v_bad;       /* packet status 1: CRC failed */
	uint32_t v_lost;      /* packet status 2: nothing received */
	uint32_t v_dup;       /* a sequence number again or going back */
	uint16_t v_last;
	bool     v_any;
	uint16_t v_seq;       /* the next one we send */
	uint8_t  last_status;
	bool     clear_mode;   /* local change: hold_in_clear */
	uint32_t modes, modes_in_clear; /* ... LMP_encryption_mode_req for none heard, and in clear although it is on here */
	uint32_t load_n, load_spare; /* local change: BR_VS_GET_LOAD */
	/* local change, role switch (--switch) */
	bool     periph;      /* this node is the peripheral of the link */
	bool     auto_switch; /* answer LMP_slot_offset, LMP_switch_req and LMP_accepted for it as the host would */
	uint16_t peer_offset; /* the peer's LMP_slot_offset */
	uint32_t role_evt;    /* HCI_Role_Change events */
	uint8_t  role_status;
	uint8_t  role;
} host_t;

typedef struct {
	int          id;
	uint64_t     mem[24576u / 8u];
	br_engine_t *eng;
	int64_t      off_us;
	int32_t      drift_ppb;
	item_t       items[ITEMS];
	bool         timer_on;
	int64_t      timer_t;
	bool         deaf;        /* hears nothing and sends nothing (the supervision timeout test) */
	uint32_t     sent_seq;
	uint32_t     sdu_sent;
	host_t       h;
	uint32_t     refused;
	uint32_t     overlaps;
	uint32_t     late_answers;
	uint32_t     guess_bad;    /* br_engine_reply_guess disagreed with the answer picked (the C3 port queues it) */
	uint32_t     guess_ok;
	uint32_t     guess_missed;
	uint32_t     more_turn;
	uint32_t     guess_other;  /* local change: the pick a packet of the same slots, not the guessed one */
	uint8_t      pool;        /* local change: max_pipelined_slots */
	int64_t      busy_until;  /* local change, --c3 voice runs: the radio is on a reception until then */
	uint32_t     busy_tag;    /* ... that reception's slot tag */
	uint32_t     gap_hits;    /* ... items that never started because of it */
	uint32_t     built_tag;   /* local change, --p-build: the exchange whose build time op_now has told */
	uint32_t     built_us;    /* ... and what it was: the radio gets the exchange that much later */
	int64_t      answer_over; /* local change, --p-gap: the end of the last answer's slot */
	uint32_t     too_close;   /* ... windows refused because of it */
} node_t;

static struct {
	int64_t  now;          /* ns */
	uint32_t prng;
	uint32_t loss_pct;
	uint32_t turn_us;      /* shortest time from the end of an RX to the answer's anchor */
	uint32_t lead_us;
	uint32_t latency_us;   /* from the radio interrupt to the task */
	uint32_t early_us;     /* the radio opens an RX window this long before its anchor */
	bool     quiet;
	bool     c6;           /* the peripheral receives as the ESP32-C6 does (rx_len_c6) */
	uint32_t c6_early;     /* 1-slot packets answered from inside a long window */
	uint32_t c6_long;      /* windows on sync word bits 8..39 */
	uint32_t c6_cut;       /* local change: 3-slot packets taken by the cut (a length byte past the answer) */
	bool     foreign;      /* local change: both nodes get a LAP that is not one of ours (--foreign SEED) */
	bool     c3;           /* local change: the central receives as the ESP32-C3 does (rx_len_c3) */
	bool     no_reply;     /* local change: node 1, the central, has no peripheral role (no schedule_rx_reply) */
	uint32_t c3_long;      /* the central's windows on sync word bits 8..39 that heard a packet */
	uint32_t c3_long_3slot; /* of them, with a 3-slot packet */
	uint32_t p_lead_us;    /* local change: the peripheral's lead, when not lead_us (--p-lead; the C3 peripheral) */
	uint32_t c_lead_us;    /* local change: the central's (--c-lead; the C6 central has work every second slot) */
	uint32_t no_report, no_reports; /* local change: --no-report: per cent; how many */
	uint32_t p_build_us;   /* local change: the peripheral takes this long to build a data packet's answers, a third of
	                        * it for a NULL alone (--p-build; the C3), */
	uint32_t p_win_us;     /* local change: its lead for windows with an answer, when that is another one (--p-window) */
	uint32_t p_null_us;    /* ... or so long (--p-null; the C3: 760 and 420, measured 2026-12-25) */
	uint32_t p_slow_us;    /* local change: and every fourth time up to so much longer (--p-slow): what else runs there
	                        * takes the flash cache (a C3 that decodes SBC: 290 to 810 us for the same build) */
	uint32_t slow_prng;
	uint32_t p_gap_us;     /* local change: and refuses a window that begins sooner than so long after the slot of its last
	                        * answer (--p-gap; the C3, whose answer items end some 60 us into the next slot) */
	uint32_t idle_ms;      /* local change: an idle link (POLLs only) this long after the LMP exchange (--idle) */
	bool     c3p;          /* local change: --c3-periph, the C3 as the peripheral of a C6 (leads, idle link, 1-slot
	                        * packets from the peripheral; node 0 the central only) */
	node_t   n[NODES];
	xmit_t   x[XMITS];
	uint32_t x_seq;
	defer_t  d[DEFERS];
	uint32_t     pair_lead_us; /* --pair-lead: the central's, for a pair with nothing else queued or on the air; 0: none */
	uint32_t     pairs_close;  /* its pairs that needed it */
} W;

static int C, P; /* central and peripheral of the current run */

/* local change: the radio's lead of a node by its role (--p-lead, --c-lead) */
static bool g_pair_alone; /* op_tx_rx at work, with nothing else queued: --pair-lead holds */
static uint32_t lead_of(const node_t *n)
{
	if (g_pair_alone) {
		return W.pair_lead_us;
	}
	if (n->id == P && W.p_lead_us != 0u) {
		return W.p_lead_us;
	}
	if (n->id == C && W.c_lead_us != 0u) {
		return W.c_lead_us;
	}
	return W.lead_us;
}

static uint32_t rnd(void)
{
	uint32_t v = W.prng;
	v ^= v << 13;
	v ^= v >> 17;
	v ^= v << 5;
	W.prng = v;
	return v;
}

static uint32_t local_us(const node_t *n, int64_t t)
{
	const int64_t lt = t + t / 1000 * (int64_t)n->drift_ppb / 1000000;
	return (uint32_t)(n->off_us + lt / NS);
}

static int64_t true_of(const node_t *n, uint32_t lus)
{
	const int32_t dl = (int32_t)(lus - local_us(n, W.now));
	const int64_t dl_ns = (int64_t)dl * NS;
	return W.now + dl_ns - dl_ns * (int64_t)n->drift_ppb / 1000000000;
}

/* ==== The radio of one node ==== */

/* Local change, voice: the voice runs hold the engine to the pool it was told of (br_radio_caps_t
 * max_pipelined_slots, an RX with its answer counts two), as the radios do. */
static bool g_strict_pool;

/* the peripheral's radio is always an ESP32-C6 (8 items): the ESP32-C3 has no peripheral role */
static uint8_t pool_of(const node_t *n)
{
	if (g_strict_pool && n->id == P) {
		return 8u;
	}
	return n->pool ? n->pool : 4u;
}

static bool pool_full(const node_t *n, int need)
{
	if (!g_strict_pool) {
		return false;
	}
	int used = 0;
	for (int i = 0; i < ITEMS; i++) {
		used += n->items[i].kind == IT_FREE ? 0 : (n->items[i].kind == IT_RXR ? 2 : 1);
	}
	return used + need > (int)pool_of(n);
}

static item_t *item_new(node_t *n)
{
	for (int i = 0; i < ITEMS; i++) {
		if (n->items[i].kind == IT_FREE) {
			return &n->items[i];
		}
	}
	return NULL;
}

static bool overlaps(const node_t *n, int64_t a, int64_t b, uint32_t tag)
{
	for (int i = 0; i < ITEMS; i++) {
		const item_t *it = &n->items[i];
		if (it->kind == IT_FREE) {
			continue;
		}
		const int64_t s = it->t_start;
		const int64_t e = (it->kind == IT_TX) ? it->t_end : it->t_close;
		if (a < e && s < b) {
			if (n->overlaps < 4u && !W.quiet) {
				fprintf(stderr, "node %d overlap: new %08X %.1f..%.1f us with %s tag %08X %.1f..%.1f us\n", n->id,
						(unsigned)tag, (double)a / 1e3, (double)b / 1e3, it->kind == IT_TX ? "TX" : "RX",
						(unsigned)(it->kind == IT_TX ? it->tx.slot_tag : it->rx.slot_tag), (double)s / 1e3,
						(double)e / 1e3);
			}
			return true;
		}
	}
	return false;
}

static int put_tx(node_t *n, const br_radio_tx_req_t *tx, bool check_lead)
{
	const int64_t t0 = true_of(n, tx->anchor_us - tx->lead_us);
	if (check_lead && (t0 < W.now + (int64_t)lead_of(n) * NS || pool_full(n, 1))) {
		n->refused++;
		return -1;
	}
	item_t *it = item_new(n);
	if (!it) {
		n->refused++;
		return -1;
	}
	const int64_t te = t0 + (int64_t)(8u * (7u + tx->tx_len)) * NS;
	if (overlaps(n, t0, te, tx->slot_tag)) {
		n->overlaps++;
	}
	it->kind    = IT_TX;
	it->tx      = *tx;
	it->t_start = t0;
	it->t_end   = te;
	it->t_put   = W.now;
	return 0;
}

static int put_rx(node_t *n, const br_radio_rx_req_t *rx, uint8_t kind)
{
	const int64_t ta = true_of(n, rx->anchor_us);
	const int64_t t0 = ta - (int64_t)W.early_us * NS;
	const int64_t built = (kind == IT_RXR && n->built_tag == rx->slot_tag) ? (int64_t)n->built_us * NS : 0;
	const uint32_t lead = (kind == IT_RXR && W.p_win_us != 0u) ? W.p_win_us : lead_of(n);
	if (t0 < W.now + built + (int64_t)lead * NS || pool_full(n, kind == IT_RXR ? 2 : 1)) {
		n->refused++;
		return -1;
	}
	if (kind == IT_RXR && n->id == P && W.p_gap_us != 0u && t0 < n->answer_over + (int64_t)W.p_gap_us * NS) {
		n->refused++;
		n->too_close++;
		return -1;
	}
	item_t *it = item_new(n);
	if (!it) {
		n->refused++;
		return -1;
	}
	const int64_t tc = ta + (int64_t)(rx->rx_sync_win_us + 4u) * NS;
	if (overlaps(n, t0, tc, rx->slot_tag)) {
		n->overlaps++;
	}
	it->kind    = kind;
	it->rx      = *rx;
	it->t_start = t0;
	it->t_close = tc;
	it->t_put   = W.now;
	return 0;
}

static int op_tx(void *ctx, const br_radio_tx_req_t *tx)
{
	return put_tx((node_t *)ctx, tx, true);
}

static int op_rx(void *ctx, const br_radio_rx_req_t *rx)
{
	return put_rx((node_t *)ctx, rx, IT_RX);
}

static int op_tx_rx(void *ctx, const br_radio_tx_req_t *tx, const br_radio_rx_req_t *rx)
{
	node_t *n = (node_t *)ctx;
	/* the C3's baseband ends an item that is still on the air 175 us before the next one, the window, which opens 20 us
	 * early (br_c3_radio.c, c3_long_tx) */
	if (W.c3 && n->id == C &&
	    (int32_t)(tx->anchor_us - tx->lead_us + tx->duration_us - 24u - (rx->anchor_us - 20u - 175u)) > 0) {
		fprintf(stderr, "SIM FAIL: a packet of %u bytes is too long for the C3 before its answer\n", tx->tx_len);
		g_fail = 1;
	}
	bool alone = W.pair_lead_us != 0u && n->id == C;
	for (int i = 0; i < ITEMS && alone; i++) {
		alone = n->items[i].kind == IT_FREE;
	}
	if (alone && true_of(n, tx->anchor_us - tx->lead_us) < W.now + (int64_t)lead_of(n) * NS) {
		W.pairs_close++;
	}
	g_pair_alone    = alone;
	const bool sent = put_tx(n, tx, true) == 0;
	g_pair_alone    = false;
	if (!sent) {
		return -1;
	}
	if (put_rx(n, rx, IT_RX) != 0) {
		for (int i = ITEMS - 1; i >= 0; i--) { /* take the TX back */
			if (n->items[i].kind == IT_TX && n->items[i].tx.slot_tag == tx->slot_tag) {
				n->items[i].kind = IT_FREE;
				break;
			}
		}
		return -1;
	}
	return 0;
}

static int op_rx_reply(void *ctx, const br_radio_rx_req_t *rx, const br_radio_tx_req_t *hint)
{
	(void)hint;
	return put_rx((node_t *)ctx, rx, IT_RXR);
}

static void op_cancel(void *ctx)
{
	node_t *n = (node_t *)ctx;
	for (int i = 0; i < ITEMS; i++) {
		n->items[i].kind = IT_FREE;
	}
}

static void op_caps(void *ctx, br_radio_caps_t *out)
{
	out->sched_lead_us        = lead_of((const node_t *)ctx);
	out->reply_lead_us        = W.p_win_us;
	out->pair_lead_us         = ((const node_t *)ctx)->id == C ? W.pair_lead_us : 0u;
	out->max_pipelined_slots  = pool_of((const node_t *)ctx);
	out->supports_gauss_scale = false;
	out->answers_early        = W.c6;
	out->rx_holds_next_slot   = (W.c3 && ((const node_t *)ctx)->id == C) || (W.c3p && ((const node_t *)ctx)->id == P);
}

static uint32_t op_now(void *ctx)
{
	node_t *n = (node_t *)ctx;
	uint32_t t = local_us(n, W.now);
	if (W.p_build_us != 0u && n->id == P && n->eng != NULL) {
		/* local change: nothing takes time here, so the one look at the clock between the building of an exchange's
		 * answers and its hand-over to the radio (sl_built) gets the time it would have taken */
		const br_xchg_t *x = &n->eng->sl.x;
		if (x->armed && x->kind == XK_LINK && x->rx_tag != n->built_tag) {
			n->built_tag = x->rx_tag;
			n->built_us  = (x->has_data && !x->light) ? W.p_build_us : W.p_null_us ? W.p_null_us : W.p_build_us / 3u;
			if (W.p_slow_us != 0u) {
				W.slow_prng = W.slow_prng * 1103515245u + 12345u;
				const uint32_t v = W.slow_prng >> 8;
				n->built_us += (v & 3u) == 0u ? (v >> 2) % W.p_slow_us : 0u;
			}
			t += n->built_us;
		}
	}
	return t;
}

static void op_random(void *ctx, uint8_t *buf, uint16_t len)
{
	(void)ctx;
	for (uint16_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)rnd();
	}
}

static void op_tstart(void *ctx, uint32_t delay_us)
{
	node_t *n   = (node_t *)ctx;
	n->timer_on = true;
	n->timer_t  = W.now + (int64_t)delay_us * NS;
}

static void op_tstop(void *ctx)
{
	((node_t *)ctx)->timer_on = false;
}

/* ==== The host of one node ==== */

static void send_h4(node_t *n, const uint8_t *h4, uint16_t len)
{
	(void)br_engine_hci_from_host(n->eng, h4, len);
}

static void send_vendor(node_t *n, uint8_t sub, const uint8_t *arg, uint8_t alen)
{
	uint8_t h4[64] = { 0x01u, 0x31u, 0xFCu, (uint8_t)(5u + alen), 'B', 'R', 'C', '6', sub };
	memcpy(&h4[9], arg, alen);
	send_h4(n, h4, (uint16_t)(9u + alen));
}

static void send_lmp(node_t *n, const uint8_t *pdu, uint8_t len)
{
	uint8_t a[20] = { 0x00u, 0x0Bu, len };
	memcpy(&a[3], pdu, len);
	send_vendor(n, BR_VS_SEND_LMP, a, (uint8_t)(3u + len));
}

static uint8_t pattern(uint32_t seq, uint32_t i)
{
	return (uint8_t)((seq * 2654435761u + i * 40503u) >> 13);
}

/* An L2CAP frame on CID 0x0040: [length][CID][seq32][pattern...], total `len` bytes after the basic header. */
static bool send_sdu(node_t *n, uint16_t len)
{
	if (n->sdu_sent - n->h.credits_back >= 12u) {
		return false;
	}
	uint8_t h4[5 + 4 + 700];
	const uint16_t total = (uint16_t)(4u + len);
	h4[0] = 0x02u;
	h4[1] = 0x00u;
	h4[2] = 0x2Bu; /* handle 0x0B00, first automatically flushable packet */
	h4[3] = (uint8_t)total;
	h4[4] = (uint8_t)(total >> 8);
	h4[5] = (uint8_t)len;
	h4[6] = (uint8_t)(len >> 8);
	h4[7] = 0x40u;
	h4[8] = 0x00u;
	const uint32_t seq = n->sent_seq++;
	for (uint32_t i = 0; i < len; i++) {
		h4[9 + i] = (uint8_t)((i < 4u) ? (seq >> (8u * i)) : pattern(seq, i));
	}
	send_h4(n, h4, (uint16_t)(5u + total));
	n->sdu_sent++;
	return true;
}

#if SIM_VOICE_AUDIO
/* Local change, voice: a tone from each node through the codec (--audio) */
#include "voice_audio.h"
#include <math.h>
#define A_MAX   (16000u * 16u) /* samples received, 16 s at 16 kHz */
#define A_LEVEL 8000.0         /* -12 dBFS */
static int a_codec; /* 0 the pattern, else voice_audio_codec_t */
typedef struct {
	voice_audio_t tx, rx;
	uint32_t      tx_pos;
	uint32_t      n;
	int16_t       pcm[A_MAX];
} v_audio_t;
static v_audio_t g_va[NODES];

static double a_freq(int node)
{
	/* mSBC: node 1 sends 5 kHz, which narrow band speech would not carry */
	return node == 0 ? 1000.0 : a_codec == VOICE_AUDIO_MSBC ? 5000.0 : 440.0;
}

static void a_send(int node, uint8_t out[BR_SCO_PKT_BYTES])
{
	v_audio_t *a = &g_va[node];
	const double fs = voice_audio_rate(&a->tx);
	int16_t pcm[VOICE_MSBC_SAMPLES];
	const size_t need = voice_audio_tx_need(&a->tx);
	for (size_t i = 0; i < need; i++, a->tx_pos++) {
		pcm[i] = (int16_t)lrint(A_LEVEL * sin(2.0 * 3.14159265358979323846 * a_freq(node) * (double)a->tx_pos / fs));
	}
	voice_audio_tx(&a->tx, need ? pcm : NULL, out);
}

static void a_recv(int node, const uint8_t *d, uint8_t psf)
{
	v_audio_t *a = &g_va[node];
	int16_t pcm[VOICE_AUDIO_RX_MAX];
	const size_t got = voice_audio_rx(&a->rx, d, psf, pcm);
	for (size_t i = 0; i < got && a->n < A_MAX; i++) {
		a->pcm[a->n++] = pcm[i];
	}
}

/* SNR of the tone at f in x: the fitted sine and cosine are the signal, the rest noise and distortion. */
static double a_snr(const int16_t *x, size_t n, double f, double fs, double *amp)
{
	const double w = 2.0 * 3.14159265358979323846 * f / fs;
	double m = 0.0, si = 0.0, co = 0.0;
	for (size_t i = 0; i < n; i++) {
		m += x[i];
	}
	m /= (double)n;
	for (size_t i = 0; i < n; i++) {
		si += (x[i] - m) * sin(w * (double)i);
		co += (x[i] - m) * cos(w * (double)i);
	}
	si *= 2.0 / (double)n;
	co *= 2.0 / (double)n;
	double sig = 0.0, err = 0.0;
	for (size_t i = 0; i < n; i++) {
		const double fit = si * sin(w * (double)i) + co * cos(w * (double)i);
		sig += fit * fit;
		err += (x[i] - m - fit) * (x[i] - m - fit);
	}
	*amp = sqrt(si * si + co * co);
	if (getenv("SIM_AUDIO_DEBUG")) { /* the 240-sample blocks more than 1 % off the fitted tone */
		for (size_t b = 0; b + 240u <= n; b += 240u) {
			double e = 0.0, g = 0.0;
			for (size_t i = b; i < b + 240u; i++) {
				const double fit = si * sin(w * (double)i) + co * cos(w * (double)i);
				g += fit * fit;
				e += (x[i] - m - fit) * (x[i] - m - fit);
			}
			if (e > g * 0.01) {
				printf("    block at %zu: %.1f dB\n", b, 10.0 * log10(g / (e + 1e-9)));
			}
		}
	}
	return err > 0.0 ? 10.0 * log10(sig / err) : 999.0;
}
#endif

static void send_voice(node_t *n)
{
	uint8_t h4[4 + BR_SCO_PKT_BYTES] = { BR_H4_SCO, (uint8_t)BR_SCO_HANDLE, (uint8_t)(BR_SCO_HANDLE >> 8),
	                                     BR_SCO_PKT_BYTES };
#if SIM_VOICE_AUDIO
	if (a_codec) {
		a_send((int)(n - W.n), &h4[4]);
		send_h4(n, h4, sizeof(h4));
		return;
	}
#endif
	const uint16_t q = n->h.v_seq++;
	h4[4] = (uint8_t)q;
	h4[5] = (uint8_t)(q >> 8);
	for (uint32_t i = 2; i < BR_SCO_PKT_BYTES; i++) {
		h4[4 + i] = pattern(q, i);
	}
	send_h4(n, h4, sizeof(h4));
}

static void host_voice(node_t *n, const uint8_t *h4, uint16_t len)
{
	host_t *h = &n->h;
	if (!h->voice || len < 4u + BR_SCO_PKT_BYTES || h4[3] != BR_SCO_PKT_BYTES) {
		return;
	}
	h->v_rx++;
	const uint8_t psf = (uint8_t)((h4[2] >> 4) & 3u);
#if SIM_VOICE_AUDIO
	if (a_codec) {
		/* no pattern to check: status 0 counts as good (a damaged HV3 included, the codec plays it) */
		a_recv((int)(n - W.n), &h4[4], psf);
		h->v_lost += psf == 2u ? 1u : 0u;
		h->v_bad += psf == 1u ? 1u : 0u;
		h->v_good += psf == 0u ? 1u : 0u;
		send_voice(n);
		return;
	}
#endif
	if (psf == 2u) {
		h->v_lost++;
	} else if (psf == 1u) {
		h->v_bad++;
	} else {
		const uint8_t *d = &h4[4];
		const uint16_t q = (uint16_t)(d[0] | (d[1] << 8));
		bool ok = true;
		for (uint32_t i = 2; i < BR_SCO_PKT_BYTES && ok; i++) {
			ok = (d[i] == pattern(q, i));
		}
		if (!ok) {
			h->v_corrupt++;
		} else {
			if (h->v_any && (int16_t)(q - h->v_last) <= 0) {
				h->v_dup++;
			}
			h->v_any  = true;
			h->v_last = q;
			h->v_good++;
		}
	}
	send_voice(n); /* paced by what comes */
}

/* Local change, --sniff: the rules of Core Spec Vol 2 Part B 8.7, from what is on the air alone, in slots of the central's
 * clock (CLK[27:1]) */
static struct {
	bool     on;          /* both sides are in Sniff mode: checked */
	bool     trans;       /* the central is in Sniff Transition mode: at least one packet at each anchor point */
	bool     answered;    /* ... in the window in hand */
	uint32_t flip;        /* initialization 2: the clock's top bit turned over */
	uint32_t met;         /* windows in which the peripheral answered */
	uint32_t t, a, o, d;
	uint32_t start;       /* the anchor point of the window in hand */
	uint32_t until;       /* the last slot in which the peripheral listens for a packet to begin, so far */
	uint32_t c_slot;      /* the last slot of the central in its last packet */
	bool     c_data;
	uint32_t sent;        /* packets of the central */
	uint32_t windows;     /* anchor points after which it sent */
	uint32_t late;        /* ... of them, not in the slot of the anchor point */
	uint32_t bad;
} g_sn;

static void lmp_rx(node_t *n, const uint8_t *pdu, uint8_t len); /* local change, --lmp-peer */

static void host_event(void *ctx, const uint8_t *h4, uint16_t len)
{
	node_t *n = (node_t *)ctx;
	host_t *h = &n->h;
	if (len >= 4u && h4[0] == BR_H4_SCO) {
		host_voice(n, h4, len);
		return;
	}
	if (len >= 5u && h4[0] == 0x02u) {
		const uint16_t dl = (uint16_t)(h4[3] | (h4[4] << 8));
		const uint8_t *f = &h4[5];
		const uint16_t l2 = (uint16_t)(f[0] | (f[1] << 8));
		if (dl != (uint16_t)(4u + l2) || l2 < 4u) {
			h->sdu_bad++;
			return;
		}
		const uint32_t seq = (uint32_t)f[4] | ((uint32_t)f[5] << 8) | ((uint32_t)f[6] << 16) | ((uint32_t)f[7] << 24);
		bool ok = (seq == h->next_seq);
		for (uint32_t i = 4; i < l2 && ok; i++) {
			ok = (f[4 + i] == pattern(seq, i));
		}
		if (!ok) {
			h->sdu_bad++;
			if (!W.quiet) {
				fprintf(stderr, "node %d: frame %u wrong (expected %u)\n", n->id, (unsigned)seq, (unsigned)h->next_seq);
			}
		}
		h->next_seq = seq + 1u;
		h->sdu_rx++;
		h->bytes_rx += l2;
		return;
	}
	if (len < 3u || h4[0] != 0x04u) {
		return;
	}
	const uint8_t evt = h4[1];
	const uint8_t *p  = &h4[3];
	switch (evt) {
	case BR_HCI_EVT_INQUIRY_RESULT_RSSI:
		h->inq_result = true;
		memcpy(h->found, &p[1], 6);
		h->clk_off = (uint16_t)(p[12] | (p[13] << 8));
		break;
	case BR_HCI_EVT_EXT_INQUIRY_RESULT: /* local change */
		h->inq_result = true;
		memcpy(h->found, &p[1], 6);
		h->clk_off = (uint16_t)(p[12] | (p[13] << 8));
		h->inq_ext = (p[15] != 0u) ? 2u : 1u;
		memcpy(h->eir, &p[15], sizeof(h->eir));
		break;
	case BR_HCI_EVT_INQUIRY_COMPLETE:
		h->inq_done = true;
		break;
	case BR_HCI_EVT_CONN_COMPLETE:
		h->conn        = (p[0] == 0u);
		h->conn_status = p[0];
		break;
	case BR_HCI_EVT_CONN_REQUEST:
		h->conn_req = true;
		h->periph   = true;
		break;
	case BR_HCI_EVT_ROLE_CHANGE: /* local change */
		h->role_evt++;
		h->role_status = p[0];
		h->role        = p[7];
		if (p[0] == 0u) {
			h->periph = (p[7] != 0u);
		}
		break;
	case BR_HCI_EVT_DISCONN_COMPLETE:
		h->disconn     = true;
		h->disc_reason = p[3];
		h->conn        = false;
		break;
	case BR_HCI_EVT_NUM_COMP_PKTS:
		h->credits_back += (uint32_t)(p[3] | (p[4] << 8));
		break;
	case BR_HCI_EVT_CMD_COMPLETE:
		h->last_status = p[3];
		if (h4[2] >= 13u && p[8] == BR_VS_GET_LOAD) {
			h->load_n     = (uint32_t)p[9] | ((uint32_t)p[10] << 8);
			h->load_spare = (uint32_t)p[11] | ((uint32_t)p[12] << 8);
		}
		break;
	case BR_HCI_EVT_VENDOR:
		if (h4[2] >= 8u && p[0] == 'B' && p[4] == BR_VSEVT_LMP_RX) {
			lmp_rx(n, &p[8], p[7]);
			h->lmp_rx++;
			h->last_lmp_len = p[7];
			memcpy(h->last_lmp, &p[8], p[7] <= 17u ? p[7] : 17u);
			const uint8_t op = (uint8_t)(p[8] >> 1), tid = (uint8_t)(p[8] & 1u);
			if (op == 1u && p[7] == 2u) {
				h->lmp_bad += p[9] != (uint8_t)h->lmp_cnt ? 1u : 0u;
				h->lmp_cnt++;
			}
			if (op == 15u && p[7] >= 2u && p[9] == 0u) {
				h->modes++;
				h->modes_in_clear += n->eng->enc_rx_on && n->eng->sl.enc_tentative ? 1u : 0u;
			}
			if (h->answer_enc && p[7] == 17u && op == 17u) {
				/* LMP_start_encryption_req: our side first, then LMP_accepted (it goes out encrypted); answered
				 * in step(), as below for LMP_stop_encryption_req */
				h->enc_due = p[8];
				h->enc_at  = W.now + (int64_t)h->enc_wait_us * NS;
			} else if (h->answer_enc && op == 18u) {
				/* local change: LMP_stop_encryption_req, the same the other way (LMP_accepted in clear) */
				h->enc_due = p[8];
			} else if (h->auto_switch && op == 52u && p[7] >= 3u) {
				h->peer_offset = (uint16_t)(p[9] | (p[10] << 8)); /* local change: LMP_slot_offset */
			} else if (h->auto_switch && op == 19u && p[7] >= 5u) {
				/* local change: LMP_switch_req; as the peripheral LMP_slot_offset goes before LMP_accepted */
				if (h->periph) {
					const uint8_t so[3] = { 0x00u, 0x0Bu, tid };
					send_vendor(n, BR_VS_SLOT_OFFSET, so, 3u);
				}
				const uint8_t acc[2] = { (uint8_t)((3u << 1) | tid), 19u };
				send_lmp(n, acc, 2u);
				uint8_t rs[8] = { 0x00u, 0x0Bu, p[9], p[10], p[11], p[12], (uint8_t)h->peer_offset,
				                  (uint8_t)(h->peer_offset >> 8) };
				send_vendor(n, BR_VS_ROLE_SWITCH, rs, 8u);
			} else if (h->auto_switch && op == 3u && p[7] >= 2u && p[9] == 19u) {
				/* local change: our LMP_switch_req accepted */
				uint8_t rs[8] = { 0x00u, 0x0Bu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, (uint8_t)h->peer_offset,
				                  (uint8_t)(h->peer_offset >> 8) };
				send_vendor(n, BR_VS_ROLE_SWITCH, rs, 8u);
			} else if (h->sniff && (op == 23u || op == 24u || (op == 3u && p[7] >= 2u && (p[9] == 23u || p[9] == 24u)))) {
				/* local change: Sniff mode, as btc_lmp.cpp does it (Vol 2 Part C 4.5.3) */
				uint8_t s[13] = { 0x00u, 0x0Bu };
				if (op == 23u) {
					memcpy(&s[4], &p[9], 9u); /* flags, D, T, attempt, timeout */
					h->sniff_flags = p[9];
					g_sn.flip      = (p[9] & 2u) ? 0x04000000u : 0u;
					if (!h->periph) {
						s[2] = BR_SNIFF_TRANSITION;
						send_vendor(n, BR_VS_SNIFF, s, sizeof(s));
					}
				} else if (op == 24u) {
					s[2] = h->periph ? BR_SNIFF_ACTIVE : BR_SNIFF_TRANSITION;
					send_vendor(n, BR_VS_SNIFF, s, sizeof(s));
				}
				if (op != 3u) {
					const uint8_t acc[2] = { (uint8_t)((3u << 1) | tid), op };
					send_lmp(n, acc, 2u);
				}
				s[2] = (op == 23u || (op == 3u && p[9] == 23u)) ? BR_SNIFF_ON_WHEN_SENT : (op == 24u && !h->periph) ?
				       BR_SNIFF_ACTIVE_WHEN_SENT : BR_SNIFF_ACTIVE;
				send_vendor(n, BR_VS_SNIFF, s, sizeof(s));
				h->sniffs++;
			}
		} else if (h4[2] >= 9u && p[0] == 'B' && p[4] == BR_VSEVT_ENC_STATE) {
			h->enc_on = (p[7] == 0u && p[8] == 1u);
			h->enc_next = h->enc_on;
		}
		break;
	default:
		break;
	}
}

/* Local change (--afh-change): transmissions on a channel off the map in force, between an instant and the next
 * change */
static struct {
	bool     on;
	int64_t  from, to;   /* ns: past the instant, until the next change */
	uint8_t  map[10];
	uint32_t txs, off;
} g_afh;

static void afh_check_tx(uint8_t ch)
{
	if (!g_afh.on || W.now < g_afh.from || W.now >= g_afh.to) {
		return;
	}
	g_afh.txs++;
	if (ch >= 79u || !((g_afh.map[ch >> 3] >> (ch & 7u)) & 1u)) {
		g_afh.off++;
	}
}

/* ==== The air ==== */

static uint64_t read_bits(const uint8_t *buf, size_t total, size_t pos, uint8_t n)
{
	uint64_t v = 0;
	for (uint8_t i = 0; i < n; i++) {
		const size_t p = pos + i;
		if (p < total && ((buf[p >> 3] >> (p & 7u)) & 1u)) {
			v |= 1ULL << i;
		}
	}
	return v;
}

/* The first transmission whose access code starts inside the window of item it, on its channel. */
static const xmit_t *find_match(const node_t *n, const item_t *it, size_t *pos_out, int64_t *t_sync)
{
	const xmit_t *best = NULL;
	int64_t best_t = 0;
	for (int i = 0; i < XMITS; i++) {
		const xmit_t *x = &W.x[i];
		if (x->seq == 0u || x->from == n->id || x->chan != it->rx.chan_1mhz || x->lost[n->id]) {
			continue;
		}
		if (x->t_air > it->t_close || x->t_end < it->t_start) {
			continue;
		}
		for (size_t pos = 0; pos + 32u <= x->bits; pos++) {
			if ((uint32_t)read_bits(x->air, x->bits, pos, 32u) != it->rx.access_addr) {
				continue;
			}
			const int64_t ts = x->t_air + (int64_t)pos * NS;
			if (ts >= it->t_start && ts <= it->t_close && (!best || ts < best_t)) {
				best    = x;
				best_t  = ts;
				*pos_out = pos;
			}
			break;
		}
	}
	*t_sync = best_t;
	return best;
}

static defer_t *defer_new(void)
{
	for (int i = 0; i < DEFERS; i++) {
		if (W.d[i].kind == 0u) {
			return &W.d[i];
		}
	}
	fprintf(stderr, "SIM FAIL: deferred event queue full\n");
	exit(2);
}

/* The ESP32-C6 as the peripheral (--c6): a reception lasts as long as a byte of the sync word says. Sync word bits
 * 40..47 in an ordinary window; in one for 3-slot packets bits 48..55 (the correlator then sits on bits 8..39), if the
 * central's LAP has a length for that. A 1-slot packet in such a window is taken after 392 us (the early look).
 * Returns the bytes the engine gets after its length byte; *end_us: the end, after the first sync word bit. */
/* Local change: the offsets for a window (br_pick_offsets); true: for packets with a MIC */
static bool sim_offsets(const item_t *it, br_offsets_t *of)
{
	const bool mic = it->rx.max_len == BR_RX_LEN_MIC_SIM || it->rx.max_len > 197u;
	(mic ? br_pick_offsets_mic : br_pick_offsets)(it->rx.sync_word, of);
	return mic;
}

static uint32_t rx_len_c6(const node_t *n, const item_t *it, const xmit_t *x, size_t pos, uint32_t *end_us)
{
	if (it->rx.id_only) {
		*end_us = 53u;
		return 4u;
	}
	/* Local change 2026-12-19: the access address at the offsets chosen for the central (br_pick_offsets); bits 8..39
	 * and 0..31 for our own addresses. In the engine's framing the reception gives (k + 8 (2 + L)) / 8 - 2 bytes after
	 * its length byte. A window whose length runs past the answer is ended early: a 1-slot packet by the early look
	 * (388 us), a 3-slot one when it is over (the cut). */
	br_offsets_t of;
	const bool mic = sim_offsets(it, &of);
	const bool long_win = it->rx.max_len > BR_RX_LEN_MIC_SIM && it->rx.sync_word != 0u && of.has_long;
	const bool ev3      = it->rx.max_len == BR_RX_LEN_EV3_SIM; /* local change, voice: its early look waits for it */
	/* local change, voice: an EV3 window takes k_ev3 (an EV3 whole where the central's sync word has a length for it) */
	const uint8_t k_s = ev3 ? of.k_ev3 : of.k_short, len_s = ev3 ? of.len_ev3 : of.len_short;
	const bool cut_s  = ev3 ? of.cut_ev3 : of.cut_short;
	const uint8_t k   = long_win ? of.k_long : (it->rx.sync_word != 0u ? k_s : 0u);
	const uint8_t len = long_win ? of.len_long : (it->rx.sync_word != 0u ? len_s :
	                                              (uint8_t)read_bits(x->air, x->bits, pos + 40u, 8u));
	const bool look   = long_win || (it->rx.sync_word != 0u && cut_s);
	const bool cut    = long_win ? of.cut_long : cut_s;
	if (look) {
		uint8_t after[41];
		for (uint32_t b = 0; b < sizeof(after); b++) {
			after[b] = (uint8_t)read_bits(x->air, x->bits, pos + 40u + 8u * b, 8u);
		}
		br_radio_rx_ind_t ind;
		memset(&ind, 0, sizeof(ind));
		ind.sync_matched = true;
		br_long_window_frame(&ind, (uint8_t)(it->rx.sync_word >> 32), after, 40u);
		const uint8_t slots = (uint8_t)(br_engine_peek(n->eng, it->rx.slot_tag, &ind) & 0x7Fu);
		if (slots == 1u || (!long_win && slots != 3u)) {
			*end_us = mic ? 436u : ev3 ? 404u : 388u;
			return mic ? BR_RX_LEN_MIC_SIM : ev3 ? BR_RX_LEN_EV3_SIM : 40u;
		}
		if (cut && slots == 3u && long_win) {
			*end_us = (mic ? 1673u : 1626u) + 16u + k;
			W.c6_cut++;
			return mic ? 203u : 197u;
		}
	}
	*end_us = 77u + k + 8u * len;
	const uint32_t got = ((uint32_t)k + 8u * (2u + len)) / 8u - 2u;
	return got > 255u ? 255u : got;
}

/* Local change: the ESP32-C3 as the central (--c3): the reception lasts as long as a byte of the sync word says, sync
 * word bits 40..47 (LAP[13:6]); in a window for 3-slot packets (max_len, sync_word) bits 48..55 (LAP[21:14]), the
 * correlator on bits 8..39, when the LAP has a length for it. No early look: the window takes the whole length. */
static bool c3_shifted(const item_t *it)
{
	if (!W.c3 || it->kind != IT_RX || it->rx.id_only || it->rx.max_len <= BR_RX_LEN_MIC_SIM || it->rx.sync_word == 0u) {
		return false;
	}
	br_offsets_t of;
	(void)sim_offsets(it, &of);
	return of.has_long;
}

static uint32_t rx_len_c3(const item_t *it, const xmit_t *x, size_t pos, uint32_t *end_us)
{
	if (c3_shifted(it)) {
		/* 2026-12-19: the long offset chosen for its own sync word (br_pick_offsets); nothing follows at a set time */
		br_offsets_t of;
		(void)sim_offsets(it, &of);
		*end_us = 77u + of.k_long + 8u * of.len_long;
		const uint32_t got = ((uint32_t)of.k_long + 8u * (2u + of.len_long)) / 8u - 2u;
		return got > 255u ? 255u : got;
	}
	const uint32_t len = (uint32_t)read_bits(x->air, x->bits, pos + 40u, 8u);
	*end_us = 77u + 8u * len;
	return len;
}

/* The time item it is settled: the end of a capture, or the close of its window. */
static int64_t rx_settle_time(const node_t *n, const item_t *it)
{
	size_t pos = 0;
	int64_t ts = 0;
	const xmit_t *x = find_match(n, it, &pos, &ts);
	if (!x) {
		return it->t_close;
	}
	if (W.c6 && it->kind == IT_RXR) {
		uint32_t end_us = 0;
		(void)rx_len_c6(n, it, x, pos, &end_us);
		return ts + (int64_t)end_us * NS;
	}
	if (W.c3 && it->kind == IT_RX && !it->rx.id_only) {
		uint32_t end_us = 0;
		(void)rx_len_c3(it, x, pos, &end_us);
		return ts + (int64_t)end_us * NS;
	}
	const uint32_t rx_len = (uint32_t)read_bits(x->air, x->bits, pos + 40u, 8u);
	const uint32_t cap = it->rx.id_only ? 4u : (it->rx.max_len ? it->rx.max_len : rx_len);
	return ts + (int64_t)(32u + 16u + 8u * cap) * NS;
}

static void rx_settle(node_t *n, item_t *it)
{
	defer_t *d = defer_new();
	memset(d, 0, sizeof(*d));
	d->kind = DF_RX;
	d->node = n->id;
	d->tag  = it->rx.slot_tag;
	d->t    = W.now + (int64_t)W.latency_us * NS;
	size_t pos = 0;
	int64_t ts = 0;
	const xmit_t *x = n->deaf ? NULL : find_match(n, it, &pos, &ts);
	const bool c3_sched = W.c3 && g_strict_pool && n->id == C && it->kind == IT_RX && !it->rx.id_only;
	if (c3_sched && it->t_put < n->busy_until && it->t_start - 150 * NS < n->busy_until) {
		n->gap_hits++; /* pre-fetched while the reception before it was on the air: never started */
		printf("  node %d: RX %08X at %.1f us pre-fetched during the reception of %08X (to %.1f us)\n", n->id,
				(unsigned)it->rx.slot_tag, (double)it->t_start / 1e3, (unsigned)n->busy_tag,
				(double)n->busy_until / 1e3);
		x = NULL;
	}
	if (x) {
		const size_t a = pos + 32u;
		d->ind.sync_matched    = true;
		d->ind.rssi_dbm        = -50;
		d->ind.rx_timestamp_us = local_us(n, ts) - 4u;
		d->ind.rx_hdr          = (uint8_t)read_bits(x->air, x->bits, a, 8u);
		d->ind.rx_len          = (uint8_t)read_bits(x->air, x->bits, a + 8u, 8u);
		uint32_t cap = it->rx.id_only ? 4u : (it->rx.max_len ? it->rx.max_len : d->ind.rx_len);
		if (W.c6 && it->kind == IT_RXR) {
			uint32_t end_us = 0;
			cap = rx_len_c6(n, it, x, pos, &end_us);
			if (!it->rx.id_only && it->rx.max_len > BR_RX_LEN_MIC_SIM) {
				W.c6_long++;
				W.c6_early += (cap == 40u || cap == BR_RX_LEN_MIC_SIM) ? 1u : 0u;
			}
		}
		if (W.c3 && it->kind == IT_RX && !it->rx.id_only) {
			uint32_t end_us = 0;
			const bool shifted = c3_shifted(it);
			cap = rx_len_c3(it, x, pos, &end_us);
			if (c3_sched) {
				/* queued while it was on the air: an item queued after it cannot start that soon (lead) */
				n->busy_until = ts + (int64_t)(end_us + 84u) * NS;
				n->busy_tag   = it->rx.slot_tag;
			}
			if (shifted) {
				W.c3_long++;
				W.c3_long_3slot += (end_us > 1000u) ? 1u : 0u;
			}
		}
		if (cap > 255u) {
			cap = 255u;
		}
		for (uint32_t b = 0; b < cap; b++) {
			d->raw[b] = (uint8_t)read_bits(x->air, x->bits, a + 16u + 8u * b, 8u);
		}
		/* now and then a wrong bit after the header, for the FEC and the CRC */
		if (cap > 20u && (rnd() % 50u) == 0u) {
			const uint32_t bit = 100u + rnd() % (8u * cap - 100u);
			d->raw[bit >> 3] ^= (uint8_t)(1u << (bit & 7u));
		}
		d->ind.raw_len     = (uint16_t)cap;
		d->ind.raw_payload = d->raw;
	}
	const uint8_t kind = it->kind;
	it->kind = IT_FREE; /* the RX has ended: its answer does not overlap it */
	bool lost = false;
	if (kind == IT_RXR && !it->rx.id_only && W.no_report != 0u && rnd() % 100u < W.no_report) {
		/* local change: the interrupt has picked the answer, and then no report comes, or one that says nothing came in */
		W.no_reports++;
		lost      = (rnd() & 1u) != 0u;
		d->unread = !lost;
	}
	if (kind == IT_RXR) {
		/* the C3 port queues the answer from the header with br_engine_reply_guess: its slot and channel must be the
		 * picked answer's (ACL and FHS windows; the scan answers and voice go another way) */
		uint8_t gslots = 0u;
		const br_radio_tx_req_t *g = br_engine_reply_guess(n->eng, it->rx.slot_tag, &d->ind, &gslots);
		const uint32_t gch = g ? g->chan_1mhz : 0u;
		/* the task makes the rest of a long packet's key stream while it comes in; now and then it does not get to it */
		if ((n->more_turn++ & 3u) != 0u) {
			br_engine_rx_more(n->eng);
		}
		const br_radio_tx_req_t *tx = br_engine_pick_reply(n->eng, it->rx.slot_tag, &d->ind);
		if (g != NULL) {
			/* the stand-in's slots and length are fixed by the time the pick comes (the radio reads them at its
			 * pre-fetch): the same slot count, and a frame the picked packet fits (padded to 47 or 204 bytes with the
			 * sync word in the payload, a full 3-slot packet with a MIC 208); then the same packet, so that a stand-in sent as it is says the right thing */
			const uint32_t gdur = g->duration_us, gtl = g->tx_len, gframe = gtl <= 9u ? gtl : gtl <= 47u ? 47u : gtl <= 204u ? 204u : gtl;
			const bool same = tx != NULL && tx->chan_1mhz == gch &&
			                  tx->anchor_us == d->ind.rx_timestamp_us + (uint32_t)gslots * 625u &&
			                  (tx->duration_us > 1000u) == (gdur > 1000u) && tx->tx_len <= gframe;
			n->guess_ok += same ? 1u : 0u;
			n->guess_bad += same ? 0u : 1u;
			n->guess_other += (same && tx != g) ? 1u : 0u;
			if (!same && n->guess_bad <= 3u) {
				printf("  node %d: guess %u us / %u B, pick %u us / %u B\n", n->id, (unsigned)gdur, (unsigned)gtl,
						tx ? (unsigned)tx->duration_us : 0u, tx ? (unsigned)tx->tx_len : 0u);
			}
		} else if (tx != NULL && !it->rx.id_only) {
			n->guess_missed++; /* an answer the guess did not see coming: voice, or a header that did not read */
		}
		if (tx) {
			const int64_t ta = true_of(n, tx->anchor_us);
			if (ta - W.now >= (int64_t)W.turn_us * NS && put_tx(n, tx, false) == 0) {
				n->answer_over = ta + 625 * NS; /* on its way */
			} else {
				n->late_answers++;
				defer_t *e = defer_new();
				memset(e, 0, sizeof(*e));
				e->kind    = DF_TX;
				e->node    = n->id;
				e->tag     = tx->slot_tag;
				e->skipped = true;
				e->t       = W.now + (int64_t)(W.latency_us + 1u) * NS;
			}
		}
	}
	if (lost) {
		d->kind = 0u;
	}
}

/* Local change, --sniff: one packet on the air */
static void sniff_check(const node_t *n, const item_t *it, size_t bits)
{
	const uint32_t slot = (TAG_CLK(it->tx.slot_tag) >> 1) ^ g_sn.flip;
	const bool     data = bits > 150u; /* more than an access code and a header */
	if (n->id != C) {
		/* it answers: it has received the last packet; that one or this one with data: O slots more */
		if ((data || g_sn.c_data) && g_sn.c_slot + 2u * g_sn.o > g_sn.until) {
			g_sn.until = g_sn.c_slot + 2u * g_sn.o;
		}
		g_sn.met += (g_sn.on && !g_sn.answered) ? 1u : 0u;
		g_sn.answered = true;
		return;
	}
	const uint32_t start = slot - (slot + g_sn.t - g_sn.d) % g_sn.t;
	if (start != g_sn.start) {
		g_sn.start = start;
		g_sn.until = start + 2u * (g_sn.a - 1u);
		g_sn.answered = false;
		if (g_sn.on || g_sn.trans) {
			g_sn.windows++;
			g_sn.late += (slot != start) ? 1u : 0u;
		}
	}
	if (g_sn.on) {
		g_sn.sent++;
		g_sn.bad += (slot > g_sn.until) ? 1u : 0u;
	}
	g_sn.c_slot = slot + (bits > 625u ? 2u : 0u);
	g_sn.c_data = data;
}

static void tx_start(node_t *n, item_t *it)
{
	if (W.c3 && g_strict_pool && n->id == C && it->t_put < n->busy_until && it->t_start - 150 * NS < n->busy_until) {
		n->gap_hits++; /* see rx_settle */
		printf("  node %d: TX %08X at %.1f us (queued at %.1f) pre-fetched during the reception of %08X (to %.1f us)\n",
				n->id, (unsigned)it->tx.slot_tag, (double)it->t_start / 1e3, (double)it->t_put / 1e3,
				(unsigned)n->busy_tag, (double)n->busy_until / 1e3);
		defer_t *d = defer_new();
		memset(d, 0, sizeof(*d));
		d->kind    = DF_TX;
		d->node    = n->id;
		d->tag     = it->tx.slot_tag;
		d->skipped = true;
		d->t       = it->t_start + (int64_t)W.latency_us * NS;
		it->kind   = IT_FREE;
		return;
	}
	xmit_t *slot = &W.x[0];
	for (int i = 1; i < XMITS; i++) {
		if (W.x[i].seq < slot->seq) {
			slot = &W.x[i];
		}
	}
	memset(slot, 0, sizeof(*slot));
	afh_check_tx(it->tx.chan_1mhz);
	if (!n->deaf) {
		slot->seq   = ++W.x_seq;
		slot->t_air = it->t_start;
		slot->t_end = it->t_end;
		slot->chan  = it->tx.chan_1mhz;
		slot->from  = n->id;
		(void)br_air_tx_to_bitstream(&it->tx, slot->air, sizeof(slot->air), &slot->bits);
		if (g_sn.t != 0u) {
			sniff_check(n, it, slot->bits);
		}
		for (int k = 0; k < NODES; k++) {
			slot->lost[k] = W.loss_pct > 0u && (rnd() % 100u) < W.loss_pct;
		}
	}
	defer_t *d = defer_new();
	memset(d, 0, sizeof(*d));
	d->kind = DF_TX;
	d->node = n->id;
	d->tag  = it->tx.slot_tag;
	d->t    = it->t_end + (int64_t)W.latency_us * NS;
	it->kind = IT_FREE;
}

/* One event, the earliest. False when nothing is left. */
static bool step(void)
{
	for (int k = 0; k < NODES; k++) {
		if (W.n[k].h.enc_due != 0u && W.now >= W.n[k].h.enc_at) {
			/* Local change: the host is another task: when it turns encryption on or off, the engine has the next slot
			 * ready already, as it was before. */
			const uint8_t op = (uint8_t)(W.n[k].h.enc_due >> 1), tid = (uint8_t)(W.n[k].h.enc_due & 1u);
			W.n[k].h.enc_due = 0u;
			uint8_t a[27] = { 0x00u, 0x0Bu, op == 17u ? 1u : 0u };
			if (op == 17u) {
				memcpy(&a[3], W.n[k].h.kc, 16);
				memcpy(&a[19], k_iv, 8);
			}
			send_vendor(&W.n[k], BR_VS_SLAVE_ENC, a, g_aes ? 27u : 19u);
			const uint8_t acc[2] = { (uint8_t)((3u << 1) | tid), op };
			send_lmp(&W.n[k], acc, 2u);
		}
		if (W.n[k].h.enc_next && k == C) {
			/* Local change: a central goes on with LMP; here with one that needs no answer (LMP_auto_rate). The
			 * peripheral's engine reports encryption when something of the central has come through it. Not from
			 * host_event: a real host gets its events from a queue, after the engine is done with the packet. */
			const uint8_t next[1] = { (uint8_t)(35u << 1) };
			W.n[k].h.enc_next = false;
			send_lmp(&W.n[k], next, 1u);
		}
	}
	int64_t best = INT64_MAX;
	int kind = 0, who = -1, which = -1;
	for (int k = 0; k < NODES; k++) {
		node_t *n = &W.n[k];
		for (int i = 0; i < ITEMS; i++) {
			item_t *it = &n->items[i];
			int64_t t;
			if (it->kind == IT_TX) {
				t = it->t_start;
			} else if (it->kind == IT_RX || it->kind == IT_RXR) {
				t = rx_settle_time(n, it);
				/* a transmission that has not started yet may still land in the window */
				for (int j = 0; j < NODES; j++) {
					for (int q = 0; q < ITEMS; q++) {
						const item_t *o = &W.n[j].items[q];
						if (j != k && o->kind == IT_TX && o->t_start < t && o->t_start <= it->t_close) {
							t = o->t_start < t ? (o->t_start > W.now ? o->t_start : t) : t;
						}
					}
				}
			} else {
				continue;
			}
			if (t < best) {
				best = t, kind = 1, who = k, which = i;
			}
		}
		if (n->timer_on && n->timer_t < best) {
			best = n->timer_t, kind = 2, who = k, which = -1;
		}
	}
	for (int i = 0; i < DEFERS; i++) {
		if (W.d[i].kind != 0u && W.d[i].t < best) {
			best = W.d[i].t, kind = 3, who = W.d[i].node, which = i;
		}
	}
	if (kind == 0) {
		return false;
	}
	if (best > W.now) {
		W.now = best;
	}
	node_t *n = &W.n[who];
	if (kind == 1) {
		item_t *it = &n->items[which];
		if (it->kind == IT_TX) {
			tx_start(n, it);
		} else if (rx_settle_time(n, it) <= W.now) {
			rx_settle(n, it);
		}
	} else if (kind == 2) {
		n->timer_on = false;
		br_engine_on_timer(n->eng);
	} else {
		defer_t d = W.d[which];
		W.d[which].kind = 0u;
		if (d.kind == DF_TX) {
			br_engine_on_tx_done(n->eng, d.tag, d.skipped);
		} else {
			if (d.ind.raw_payload) {
				d.ind.raw_payload = d.raw;
			}
			if (d.unread) {
				memset(&d.ind, 0, sizeof(d.ind));
				d.ind.skipped = true;
			}
			br_engine_on_rx_done(n->eng, d.tag, &d.ind);
		}
	}
	return true;
}

typedef bool (*cond_fn)(void);

static bool run_until(cond_fn done, uint32_t ms)
{
	const int64_t end = W.now + (int64_t)ms * 1000000LL;
	while (W.now < end) {
		if (done && done()) {
			return true;
		}
		if (!step()) {
			W.now = end; /* nothing queued at all: time passes */
		}
	}
	return done ? done() : true;
}

/* ==== The script ==== */


static bool c_inq(void) { return W.n[C].h.inq_result || W.n[C].h.inq_done; }
static bool c_inq_done(void) { return W.n[C].h.inq_done; }
static bool both_conn(void) { return W.n[C].h.conn && W.n[P].h.conn; }
static bool c_conn_failed(void) { return !W.n[C].h.conn && W.n[C].h.conn_status != 0u && W.n[C].h.conn_status != 0xFFu; }
static bool any_conn_end(void) { return both_conn() || c_conn_failed(); }
static uint32_t lmp_mark;
static bool p_lmp(void) { return W.n[P].h.lmp_rx > lmp_mark; }
static bool c_lmp(void) { return W.n[C].h.lmp_rx > lmp_mark; }
static bool enc_both(void) { return W.n[C].h.enc_on && W.n[P].h.enc_on; }
static bool p_disc(void) { return W.n[P].h.disconn; }

/* Local change, --aes: what came was encrypted that way, every MIC was right, and both sides have counted the same */
static int aes_check(const char *what)
{
	const br_engine_t *c = W.n[C].eng, *p = W.n[P].eng;
	if (!g_aes || !W.n[C].h.enc_on || !W.n[P].h.enc_on) {
		return 0;
	}
	CHECK(BR_CCM(c) && BR_CCM(p) && c->ccm.rx_count != 0u && p->ccm.rx_count != 0u, "%s: not encrypted with AES-CCM", what);
	CHECK(c->ccm.mic_fails == 0u && p->ccm.mic_fails == 0u, "%s: a wrong MIC (central %u, peripheral %u)", what,
			c->ccm.mic_fails, p->ccm.mic_fails);
	for (int k = 0; k < NODES; k++) {
		/* what one side has counted as sent and the other as received: apart by the packet in flight at most */
		const uint64_t tx = W.n[k].eng->ccm.tx_count, rx = W.n[1 - k].eng->ccm.rx_count;
		CHECK(rx == tx || rx == tx + 1u, "%s: node %d sent %llu encrypted packets, %llu came", what, k,
				(unsigned long long)tx, (unsigned long long)rx);
	}
	return 0;
}

static int stream(uint32_t c2p, uint16_t lc, uint32_t p2c, uint16_t lp, uint32_t ms, const char *what)
{
	const int64_t t0 = W.now;
	const uint32_t send_c   = W.n[C].sdu_sent + c2p;
	const uint32_t send_p   = W.n[P].sdu_sent + p2c;
	const uint32_t want_c2p = W.n[P].h.sdu_rx + c2p;
	const uint32_t want_p2c = W.n[C].h.sdu_rx + p2c;
	bool ok = false;
	/* local change, --p-build over 900 us: a peripheral that hears every sixth central slot after its packets */
	const int64_t end = W.now + (int64_t)ms * (W.p_build_us > 900u ? 3 : 1) * 1000000LL;
	while (W.now < end) {
		while (W.n[C].sdu_sent < send_c && send_sdu(&W.n[C], lc)) {
		}
		while (W.n[P].sdu_sent < send_p && send_sdu(&W.n[P], lp)) {
		}
		if (W.n[P].h.sdu_rx >= want_c2p && W.n[C].h.sdu_rx >= want_p2c) {
			ok = true;
			break;
		}
		if (!step()) {
			break;
		}
	}
	const double s = (double)(W.now - t0) / 1e9;
	const double kbps = s > 0.0 ? ((double)c2p * lc + (double)p2c * lp) * 8.0 / 1000.0 / s : 0.0;
	if (!W.quiet || !ok) {
		printf("  %-44s %s  %.2f s, %.1f kbit/s, central->peripheral %u, peripheral->central %u frames\n", what,
				ok ? "ok  " : "FAIL", s, kbps, (unsigned)(W.n[P].h.sdu_rx), (unsigned)(W.n[C].h.sdu_rx));
	}
	CHECK(ok, "%s: frames did not all arrive", what);
	CHECK(W.n[P].h.sdu_bad == 0u && W.n[C].h.sdu_bad == 0u, "%s: a frame came wrong or out of order", what);
	return aes_check(what);
}

/* Local change, --pair-lead US: the central's radio takes a pair with nothing else queued or on the air at this lead instead
 * of --c-lead (br_radio_caps_t pair_lead_us); nothing takes time here, so both include what a packet takes to build. */
/* Local change, --paced RATE[xBYTES]: `rate` frames a second (of 668 B), one way, as music comes: most of the time the
 * sender has nothing to send. Twice a second the other side has something small (--back BYTES, else 20). How long each
 * takes from when it was due. */
static uint32_t g_paced, g_paced_len = 668u, g_back_len = 20u;
static int paced(int from, uint32_t s, const char *what)
{
	node_t *n = &W.n[from], *to = &W.n[1 - from];
	const int64_t  t0    = W.now, every = 1000000000LL / g_paced;
	const uint32_t first = to->h.sdu_rx, count = s * g_paced;
	uint32_t sent = 0u, came = 0u, late = 0u, back = 0u;
	int64_t  sum = 0, most = 0, back_sum = 0, back_most = 0;
	const uint32_t back0 = n->h.sdu_rx;
	uint32_t back_came = 0u;
	br_slave_diag_t d;
	br_engine_get_slave_diag(W.n[P].eng, &d);
	const uint32_t answers = d.replies, with_data = d.replies_data;
	const uint32_t close0 = W.n[P].too_close, on_time0 = d.gap_heard[2], late0 = d.gap_heard[3];
	br_build_times_t b0, b1;
	br_engine_get_build_times(W.n[C].eng, &b0);
	for (int k = 0; k < NODES; k++) {
		send_vendor(&W.n[k], BR_VS_GET_LOAD, (const uint8_t *)"", 0u); /* the counts start here */
	}
	while (came < count && W.now < t0 + (int64_t)s * 3000000000LL && step()) {
		while (sent < count && W.now >= t0 + every * sent && send_sdu(n, (uint16_t)g_paced_len)) {
			sent++;
		}
		if (W.now >= t0 + 500000000LL * back + 200000000LL) {
			back++;
			(void)send_sdu(to, (uint16_t)g_back_len);
		}
		for (; came < to->h.sdu_rx - first; came++) {
			const int64_t took = W.now - t0 - every * came;
			sum += took;
			most = took > most ? took : most;
			late += took > 100000000LL;
		}
		for (; back_came < n->h.sdu_rx - back0; back_came++) {
			const int64_t took = W.now - t0 - 500000000LL * back_came - 200000000LL;
			back_sum += took;
			back_most = took > back_most ? took : back_most;
		}
	}
	br_engine_get_slave_diag(W.n[P].eng, &d);
	for (int k = 0; k < NODES; k++) {
		send_vendor(&W.n[k], BR_VS_GET_LOAD, (const uint8_t *)"", 0u);
	}
	const uint32_t ln = W.n[P].h.load_n, ls = W.n[P].h.load_spare;
	printf("  %-24s the peripheral answered %u times, %u of them with data; load: %u, %u with nothing to send\n", what,
			(unsigned)(d.replies - answers), (unsigned)(d.replies_data - with_data), (unsigned)ln, (unsigned)ls);
	CHECK(W.n[C].h.load_n == 0u && W.n[C].h.load_spare == 0u, "the central counts nothing");
	CHECK(ln <= d.replies - answers && ln * 100u >= (d.replies - answers) * 95u, "%s: %u answers counted of %u", what,
			(unsigned)ln, (unsigned)(d.replies - answers));
	/* an answer without data although something waited: the light ones only, after which the packet goes again */
	const uint32_t used = ln - ls, data = d.replies_data - with_data;
	CHECK(used + 5u >= data * 95u / 100u && used <= data + (from == P ? data / 2u : 40u + s), "%s: %u answers used, %u with data",
			what, (unsigned)used, (unsigned)data);
	printf("  %-24s mean delay %.1f ms, most %.1f ms, over 100 ms %.1f %%; slot moved %u and %u times\n", what,
			came ? (double)sum / 1e6 / came : 0.0, (double)most / 1e6, came ? 100.0 * late / came : 0.0,
			(unsigned)d.slot_steps[0], (unsigned)d.slot_steps[1]);
	printf("  %-24s the other way: %u of %u, mean delay %.1f ms, most %.1f ms\n", what, (unsigned)back_came, (unsigned)back,
			back_came ? (double)back_sum / 1e6 / back_came : 0.0, (double)back_most / 1e6);
	const uint32_t too_close = W.n[P].too_close - close0, on_time = d.gap_heard[2] - on_time0, too_late = d.gap_heard[3] - late0;
	if (W.p_gap_us != 0u) {
		printf("  %-24s %u windows refused after an answer; the next one %u times 6 slots after a packet, %u times 8\n", what,
				(unsigned)too_close, (unsigned)on_time, (unsigned)too_late);
		CHECK(from != C || (too_close > 100u && on_time > count / 2u && too_late * 50u < on_time),
				"%s: after a refused window the next one came too late for the central's packet", what);
	}
	CHECK(back_came + 1u >= back && back_most < 500000000LL, "%s: the other way %u of %u came, the last after up to %.0f ms", what,
			(unsigned)back_came, (unsigned)back, (double)back_most / 1e6);
	CHECK(came == count, "%s: %u of %u frames came", what, (unsigned)came, (unsigned)count);
	CHECK(to->h.sdu_bad == 0u, "%s: a frame came wrong or out of order", what);
	CHECK(late * 20u <= count, "%s: %u of %u frames came late", what, (unsigned)late, (unsigned)count);
	/* the central's keystream computed during the exchange before: right for most packets, also after the pauses */
	br_engine_get_build_times(W.n[C].eng, &b1);
	const uint32_t hits = (uint16_t)(b1.ks_hits - b0.ks_hits), misses = (uint16_t)(b1.ks_misses - b0.ks_misses);
	printf("  %-24s keystream ready for %u of the central's %u packets\n", what, (unsigned)hits, (unsigned)(hits + misses));
	CHECK(W.pair_lead_us == 0u || from != C || W.loss_pct > 0u || hits * 100u > (hits + misses) * 65u,
			"%s: the keystream was ready for %u of %u packets", what, (unsigned)hits, (unsigned)(hits + misses));
	/* found once and kept: an answer that came too late to be sent is no miss of the slot it was meant for */
	CHECK(W.loss_pct > 0 || d.slot_steps[1] <= 3u, "%s: the slot after our 3-slot packets moved %u times", what,
			(unsigned)d.slot_steps[1]);
	return 0;
}

static void print_diag(const char *label)
{
	br_slave_diag_t d;
	br_engine_get_slave_diag(W.n[P].eng, &d);
	br_diag_stats_t sc, sp;
	br_engine_get_stats(W.n[C].eng, &sc);
	br_engine_get_stats(W.n[P].eng, &sp);
	printf("  [%s] peripheral: ids %u/%u answered, late %u, inq %u/%u, fhs %u, links %u, exchanges %u, heard %u, "
			"replies %u (data %u, late %u, skipped %u), lost reports %u, mode switches %u, arrival %d..%d us\n",
			label, (unsigned)d.ids_answered, (unsigned)d.ids_heard, (unsigned)d.answers_late, (unsigned)d.inq_answered,
			(unsigned)d.inq_heard, (unsigned)d.fhs_heard, (unsigned)d.links, (unsigned)d.exchanges, (unsigned)d.heard,
			(unsigned)d.replies, (unsigned)d.replies_data, (unsigned)d.replies_late, (unsigned)d.replies_skipped,
			(unsigned)d.reports_lost, (unsigned)d.mode_switches, (int)d.t_min_us, (int)d.t_max_us);
	printf("  [%s] central: acks %u naks %u retrans %u crc err %u hec err %u; peripheral: acks %u naks %u crc err %u; "
			"refused %u/%u, overlaps %u/%u\n", label, (unsigned)sc.tx_acks, (unsigned)sc.tx_naks,
			(unsigned)sc.tx_retrans, (unsigned)sc.rx_crc_err, (unsigned)sc.rx_hec_err, (unsigned)sp.tx_acks,
			(unsigned)sp.tx_naks, (unsigned)sp.rx_crc_err, (unsigned)W.n[C].refused, (unsigned)W.n[P].refused,
			(unsigned)W.n[C].overlaps, (unsigned)W.n[P].overlaps);
}

/* br_engine_reply_guess against br_engine_pick_reply on both nodes: the C3 port queues the guess and writes the pick over
 * it, so the two must agree on the answer's slot and channel */
static int guess_check(void)
{
	uint32_t ok = 0, bad = 0, missed = 0, other = 0;
	for (int i = 0; i < 2; i++) {
		ok += W.n[i].guess_ok;
		bad += W.n[i].guess_bad;
		missed += W.n[i].guess_missed;
		other += W.n[i].guess_other;
	}
	printf("  reply guess: %u agreed with the pick (%u another packet of the same slots), %u did not, %u answers without a "
			"guess\n", (unsigned)ok, (unsigned)other, (unsigned)bad, (unsigned)missed);
	br_slave_diag_t dc, dp;
	br_engine_get_slave_diag(W.n[C].eng, &dc);
	br_engine_get_slave_diag(W.n[P].eng, &dp);
	printf("  long packets' key streams finished: %u by the task, %u by the interrupt\n",
			(unsigned)(dc.more_task + dp.more_task), (unsigned)(dc.more_isr + dp.more_isr));
	CHECK(bad == 0u, "br_engine_reply_guess and br_engine_pick_reply disagreed %u times", (unsigned)bad);
	CHECK(other == 0u, "br_engine_pick_reply picked another packet than br_engine_reply_guess %u times", (unsigned)other);
	return 0;
}

static uint32_t g_eir_turn; /* local change: from the seed, one on with each link */

/* Local change: p gets an extended inquiry response, of a length that takes each packet type in turn (none, DM1, DH1,
 * DM3, DH3), its last byte 0 as a real one may have. Returns the length; eir: the command. */
static uint8_t eir_set(node_t *p, uint8_t eir[245])
{
	static const uint8_t eir_lens[] = { 90u, 0u, 14u, 26u, 180u };
	const uint8_t len = eir_lens[g_eir_turn++ % sizeof(eir_lens)];
	memset(eir, 0, 245u);
	eir[0] = 0x01u;
	eir[1] = 0x52u;
	eir[2] = 0x0Cu;
	eir[3] = 241u;
	if (len > 0u) {
		eir[5] = 4u; /* two structures */
		eir[6] = 0x03u;
		eir[7] = 0x0Bu;
		eir[8] = 0x11u;
		eir[10] = (uint8_t)(len - 6u);
		for (uint8_t i = 6u; i + 1u < len; i++) {
			eir[5u + i] = (uint8_t)(0x21u + i * 7u);
		}
	}
	send_h4(p, eir, 245u);
	return len;
}

static bool c_inq_eir(void) { return W.n[C].h.inq_ext == 2u || W.n[C].h.inq_done; }

/* Local change (--search). */
static int run_search(uint32_t rounds)
{
	node_t *c = &W.n[C];
	node_t *p = &W.n[P];
	const uint8_t scan[] = { 0x01u, 0x1Au, 0x0Cu, 0x01u, 0x03u };
	send_h4(p, scan, sizeof(scan));
	const uint8_t mode[] = { 0x01u, 0x45u, 0x0Cu, 0x01u, 0x02u };
	send_h4(c, mode, sizeof(mode));
	uint32_t found = 0, with_eir = 0, eir_ok = 0, eir_late = 0, slow = 0;
	double sum = 0.0, worst = 0.0;
	for (uint32_t i = 0; i < rounds; i++) {
		uint8_t eir[245];
		const uint8_t eir_len = eir_set(p, eir);
		run_until(NULL, 100u + rnd() % 3000u);
		c->h.inq_result = c->h.inq_done = false;
		c->h.inq_ext = 0u;
		const int64_t t = W.now;
		const uint8_t inq[] = { 0x01u, 0x01u, 0x04u, 0x05u, 0x33u, 0x8Bu, 0x9Eu, 0x04u, 0x00u };
		send_h4(c, inq, sizeof(inq));
		run_until(c_inq, 7000u);
		const double s = (double)(W.now - t) / 1e9;
		if (c->h.inq_result && !c->h.inq_done && eir_len > 0u && c->h.inq_ext != 2u) {
			run_until(c_inq_eir, 7000u);
		}
		eir_late += (c->h.inq_ext == 2u && (double)(W.now - t) / 1e9 > s + 0.01) ? 1u : 0u;
		if (!c->h.inq_done) {
			const uint8_t cancel[] = { 0x01u, 0x02u, 0x04u, 0x00u };
			send_h4(c, cancel, sizeof(cancel));
		}
		if (!c->h.inq_result) {
			continue;
		}
		found++;
		sum += s;
		worst = (s > worst) ? s : worst;
		slow += (s > 2.0) ? 1u : 0u;
		with_eir += (eir_len > 0u) ? 1u : 0u;
		eir_ok += (c->h.inq_ext == 2u) ? 1u : 0u;
		CHECK(c->h.inq_ext != 2u || memcmp(c->h.eir, &eir[5], sizeof(c->h.eir)) == 0, "a wrong response");
		CHECK(eir_len > 0u || c->h.inq_ext == 0u, "an extended result of a device without the data");
	}
	br_slave_diag_t d;
	br_engine_get_slave_diag(p->eng, &d);
	printf("SEARCH: found in %u of %u, mean %.2f s, longest %.2f s, over 2 s %u; extended response in %u of %u, %u of them "
			"later than the device (sent %u, refused %u); IDs heard %u, answered %u\n", (unsigned)found, (unsigned)rounds, found ? sum / found : 0.0, worst,
			(unsigned)slow, (unsigned)eir_ok, (unsigned)with_eir, (unsigned)eir_late, (unsigned)d.eir_sent,
			(unsigned)d.eir_refused,
			(unsigned)d.inq_heard, (unsigned)d.inq_answered);
	CHECK(found * 200u >= rounds * 199u, "searches that found nothing: %u of %u", (unsigned)(rounds - found), (unsigned)rounds);
	CHECK(eir_ok * 20u >= with_eir * 19u, "searches without the extended response: %u of %u", (unsigned)(with_eir - eir_ok),
		(unsigned)with_eir);
	return 0;
}

/* Inquiry and page: node C connects to node P. */
static int link_up(void)
{
	node_t *c = &W.n[C];
	node_t *p = &W.n[P];
	uint8_t pbd[6];
	br_engine_get_bdaddr(p->eng, pbd);

	/* discoverable and connectable */
	const uint8_t scan[] = { 0x01u, 0x1Au, 0x0Cu, 0x01u, 0x03u };
	send_h4(p, scan, sizeof(scan));
	CHECK(p->h.last_status == 0u, "Write_Scan_Enable");

	uint8_t eir[245]; /* local change */
	const uint8_t eir_len = eir_set(p, eir);
	CHECK(p->h.last_status == 0u, "Write_Extended_Inquiry_Response");
	const uint8_t mode[] = { 0x01u, 0x45u, 0x0Cu, 0x01u, 0x02u };
	send_h4(c, mode, sizeof(mode));
	CHECK(c->h.last_status == 0u, "Write_Inquiry_Mode");

	/* inquiry: 4 x 1.28 s, one answer */
	const int64_t t_inq = W.now;
	const uint8_t inq[] = { 0x01u, 0x01u, 0x04u, 0x05u, 0x33u, 0x8Bu, 0x9Eu, 0x04u, 0x01u };
	send_h4(c, inq, sizeof(inq));
	run_until(c_inq, 6000u);
	CHECK(c->h.inq_result, "inquiry found nothing");
	CHECK(memcmp(c->h.found, pbd, 6) == 0, "inquiry found another address");
	if (eir_len == 0u) {
		CHECK(c->h.inq_ext == 0u, "an extended result of a device without the data");
	} else if (c->h.inq_ext == 2u) {
		CHECK(memcmp(c->h.eir, &eir[5], sizeof(c->h.eir)) == 0, "extended inquiry response of %u bytes differs", eir_len);
	} else {
		br_slave_diag_t d;
		br_engine_get_slave_diag(p->eng, &d);
		CHECK(c->h.inq_ext == 1u && (W.loss_pct > 0u || d.eir_refused > 0u),
				"no extended inquiry response (kind %u, sent %u, refused %u)", c->h.inq_ext, (unsigned)d.eir_sent,
				(unsigned)d.eir_refused);
	}
	printf("  inquiry                                      ok    %.2f s, extended response of %u bytes: %s\n",
			(double)(W.now - t_inq) / 1e9, eir_len, c->h.inq_ext == 2u ? "heard" : eir_len ? "missed" : "none");
	run_until(c_inq_done, 6000u);

	/* page, with the clock offset the inquiry gave */
	const int64_t t_page = W.now;
	c->h.conn_status = 0xFFu;
	uint8_t cc[17] = { 0x01u, 0x05u, 0x04u, 13u };
	memcpy(&cc[4], pbd, 6);
	cc[10] = 0x18u;
	cc[11] = 0xCCu;
	cc[12] = 0x01u;
	cc[13] = 0x00u;
	cc[14] = (uint8_t)c->h.clk_off;
	cc[15] = (uint8_t)((c->h.clk_off >> 8) | 0x80u);
	cc[16] = 0x00u;
	send_h4(c, cc, sizeof(cc));
	run_until(any_conn_end, 12000u);
	print_diag("page");
	CHECK(both_conn(), "no connection (central status 0x%02X)", c->h.conn_status);
	CHECK(p->h.conn_req, "the peripheral's host got no Connection_Request");
	printf("  page                                         ok    %.2f s\n", (double)(W.now - t_page) / 1e9);
	return 0;
}

static int start_enc(void);

/* Local change (--paced): an encrypted link with 3-slot packets both ways that music goes over, from either side. */
static int run_paced(int central, int periph)
{
	C = central;
	P = periph;
	const uint8_t three = 3u;
	if (link_up() != 0) {
		return 1;
	}
	send_vendor(&W.n[C], BR_VS_SET_TX_SLOTS, &three, 1u);
	send_vendor(&W.n[C], BR_VS_SET_RX_SLOTS, &three, 1u);
	send_vendor(&W.n[P], BR_VS_SET_TX_SLOTS, &three, 1u);
	const uint32_t refused = W.n[C].refused;
	if (start_enc() || paced(C, 60u, "central -> peripheral") || paced(P, 60u, "peripheral -> central")) {
		return 1;
	}
	if (W.pair_lead_us != 0u) {
		printf("  the shorter lead for %u pairs, %u of the central's items refused\n", (unsigned)W.pairs_close,
				(unsigned)(W.n[C].refused - refused));
		CHECK(W.pairs_close > 1000u, "--pair-lead made no difference: %u pairs", (unsigned)W.pairs_close);
		CHECK(W.n[C].refused == refused, "the central's radio refused %u", (unsigned)(W.n[C].refused - refused));
	}
	return 0;
}

static int run_roles(int central, int periph, uint32_t stream_n)
{
	C = central;
	P = periph;
	node_t *c = &W.n[C];
	node_t *p = &W.n[P];
	printf("run: node %d central, node %d peripheral\n", C, P);
	if (link_up() != 0) {
		return 1;
	}

	/* LMP both ways */
	const uint8_t ver[5] = { (uint8_t)(37u << 1), 0x0Au, 0x3Fu, 0x00u, 0x01u };
	lmp_mark = p->h.lmp_rx;
	send_lmp(c, ver, 5u);
	CHECK(run_until(p_lmp, 2000u), "LMP central -> peripheral");
	CHECK(p->h.last_lmp_len == 5u && memcmp(p->h.last_lmp, ver, 5) == 0, "LMP central -> peripheral bytes");
	const uint8_t ver2[5] = { (uint8_t)((38u << 1) | 1u), 0x0Au, 0x3Fu, 0x00u, 0x02u };
	lmp_mark = c->h.lmp_rx;
	send_lmp(p, ver2, 5u);
	CHECK(run_until(c_lmp, 2000u), "LMP peripheral -> central");
	CHECK(c->h.last_lmp_len == 5u && memcmp(c->h.last_lmp, ver2, 5) == 0, "LMP peripheral -> central bytes");
	printf("  LMP both ways                                ok\n");

	if (W.idle_ms > 0u) {
		/* local change: an idle link, the central's POLLs only (every 24 slots), longer than the supervision timeout. A
		 * peripheral that can listen only every second central slot or less (the C3: one exchange at a time, 872 us
		 * ahead) must not settle on the slots the central never uses (rows C and D, 2026-12-22: links ended with 0x08
		 * in their first seconds) */
		br_slave_diag_t d0, d1;
		br_engine_get_slave_diag(p->eng, &d0);
		run_until(p_disc, W.idle_ms);
		br_engine_get_slave_diag(p->eng, &d1);
		printf("  idle link, %u ms: %u windows, %u heard, longest run without a packet %u windows\n", (unsigned)W.idle_ms,
				(unsigned)(d1.exchanges - d0.exchanges), (unsigned)(d1.heard - d0.heard), (unsigned)d1.miss_run_max);
		CHECK(!p->h.disconn && !c->h.disconn, "the idle link ended (reason 0x%02X)",
				p->h.disconn ? p->h.disc_reason : c->h.disc_reason);
	}

	/* L2CAP frames, 1-slot packets */
	if (stream(40u, 300u, 0u, 0u, 5000u, "1-slot, central -> peripheral") ||
	    stream(0u, 0u, 40u, 300u, 5000u, "1-slot, peripheral -> central") ||
	    stream(40u, 200u, 40u, 200u, 8000u, "1-slot, both ways")) {
		print_diag("1-slot");
		return 1;
	}

	/* 3-slot packets: the central may send them, then the peripheral too */
	const uint8_t three = 3u;
	send_vendor(c, BR_VS_SET_TX_SLOTS, &three, 1u);
	if (stream(60u, 600u, 0u, 0u, 8000u, "3-slot, central -> peripheral")) {
		print_diag("3-slot");
		return 1;
	}
	send_vendor(c, BR_VS_SET_RX_SLOTS, &three, 1u);
	send_vendor(p, BR_VS_SET_TX_SLOTS, &three, 1u);
	if (stream(0u, 0u, 60u, 600u, 8000u, "3-slot, peripheral -> central") ||
	    stream(40u, 600u, 40u, 600u, 12000u, "3-slot, both ways")) {
		print_diag("3-slot");
		return 1;
	}
	if (W.c3) {
		/* local change: the C3 central took the peripheral's 3-slot packets through windows one byte on */
		printf("  [c3] central windows one byte on that heard a packet: %u, 3-slot %u\n", W.c3_long, W.c3_long_3slot);
		CHECK(W.c3_long_3slot > 0u, "no 3-slot packet into the C3 central (%u)", W.c3_long);
	}
	if (W.c6) {
		printf("  [c6] 3-slot packets taken by the cut: %u\n", W.c6_cut);
	}

	/* encryption: the central starts it, the peripheral's host answers */
	for (int i = 0; i < 16; i++) {
		c->h.kc[i] = (uint8_t)(0xA5u ^ (uint8_t)(i * 7));
	}
	memcpy(p->h.kc, c->h.kc, 16);
	p->h.answer_enc = true;
	uint8_t se[42] = { 0x00u, 0x0Bu };
	memcpy(&se[34], k_iv, 8);
	for (int i = 0; i < 16; i++) {
		se[2 + i] = (uint8_t)rnd();
	}
	memcpy(&se[18], c->h.kc, 16);
	send_vendor(c, BR_VS_START_ENC, se, g_aes ? 42u : 34u);
	CHECK(run_until(enc_both, 3000u), "encryption did not start on both sides (central %d, peripheral %d)",
			(int)c->h.enc_on, (int)p->h.enc_on);
	if (stream(40u, 600u, 40u, 600u, 12000u, "encrypted, 3-slot, both ways")) {
		print_diag("encrypted");
		return 1;
	}

	/* AFH: 40 of 79 channels, from an instant 200 ms ahead */
	uint8_t afh[13] = { 0x00u, 0x0Bu, 1u }; /* handle, mode, 10-byte map */
	for (int ch = 0; ch < 79; ch += 2) {
		afh[3 + ch / 8] = (uint8_t)(afh[3 + ch / 8] | (1u << (ch % 8)));
	}
	send_vendor(c, BR_VS_SET_AFH, afh, sizeof(afh));
	CHECK(c->h.last_status == 0u, "BR_VS_SET_AFH refused (0x%02X)", c->h.last_status);
	if (stream(80u, 600u, 80u, 600u, 15000u, "AFH (40 channels), both ways")) {
		print_diag("afh");
		return 1;
	}

	/* a long stream, central to peripheral, as audio would be */
	if (stream_n > 0u) {
		char what[64];
		/* 668 B of payload: with its basic header the 672 B an ACL packet of the engine takes */
		snprintf(what, sizeof(what), "stream of %u frames of 668 B", (unsigned)stream_n);
		if (stream(stream_n, 668u, 0u, 0u, stream_n * 40u + 5000u, what)) {
			print_diag("stream");
			return 1;
		}
	}
	print_diag("end");

	/* the central goes away: the peripheral's supervision timeout, here 2 s as if the central had said so (local change;
	 * run_page_then_scan has the 5 s of a new link), then it scans again */
	const uint8_t lsto[2] = { (uint8_t)(3200u & 0xFFu), (uint8_t)(3200u >> 8) };
	send_vendor(p, BR_VS_SET_LSTO, lsto, sizeof(lsto));
	run_until(NULL, 20u);
	c->deaf = true;
	const int64_t t_gone = W.now;
	CHECK(run_until(p_disc, 8000u), "no supervision timeout on the peripheral");
	CHECK(p->h.disc_reason == 0x08u, "disconnect reason 0x%02X, not Connection Timeout", p->h.disc_reason);
	CHECK(W.now - t_gone > 1900000000 && W.now - t_gone < 2100000000, "a timeout of 2 s took %.2f s",
			(double)(W.now - t_gone) / 1e9);
	printf("  supervision timeout                          ok    %.2f s\n", (double)(W.now - t_gone) / 1e9);
	const uint8_t disc[] = { 0x01u, 0x06u, 0x04u, 0x03u, 0x00u, 0x0Bu, 0x13u };
	send_h4(c, disc, sizeof(disc));
	c->deaf = false;
	return 0;
}

static bool x_page_over(void) { return W.n[P].h.conn_status != 0xFFu; }
static bool both_gone(void) { return W.n[P].h.disconn && W.n[C].h.disconn; }

/* A device that is discoverable and connectable pages another that does not answer, gives up, and has to be found
 * and paged all the same (a sink that calls its last source first: first sink run on hardware, 2026-12-16). */
static int run_page_then_scan(int central, int periph)
{
	C = central;
	P = periph;
	node_t *c = &W.n[C];
	node_t *p = &W.n[P];
	uint8_t cbd[6], pbd[6];
	br_engine_get_bdaddr(c->eng, cbd);
	br_engine_get_bdaddr(p->eng, pbd);
	printf("run: node %d scans, pages in vain, then node %d pages it\n", P, C);
	const uint8_t scan[] = { 0x01u, 0x1Au, 0x0Cu, 0x01u, 0x03u };
	send_h4(p, scan, sizeof(scan));
	run_until(NULL, 50u);
	c->deaf = true;
	p->h.conn_status = 0xFFu;
	uint8_t cc[17] = { 0x01u, 0x05u, 0x04u, 13u };
	memcpy(&cc[4], cbd, 6);
	cc[10] = 0x18u;
	cc[11] = 0xCCu;
	cc[12] = 0x01u;
	send_h4(p, cc, sizeof(cc));
	CHECK(run_until(x_page_over, 15000u), "the page in vain never ended");
	CHECK(p->h.conn_status != 0u, "a page of a deaf node connected");
	printf("  page in vain                                 ok    status 0x%02X\n", p->h.conn_status);
	/* local change, fix-voice: its next page is answered, and the other side is gone at once (a board reset while
	 * the link was being set up): the link times out (0x08) on both */
	c->deaf = false;
	send_h4(c, scan, sizeof(scan)); /* this time it answers */
	run_until(NULL, 50u);
	p->h.conn_status = 0xFFu;
	c->h.conn_status = 0xFFu;
	const int64_t t_try = W.now;
	send_h4(p, cc, sizeof(cc));
	CHECK(run_until(x_page_over, 15000u) && p->h.conn_status == 0u, "the second page did not connect (0x%02X)",
			p->h.conn_status);
	run_until(NULL, 200u);
	c->deaf = true;
	p->h.disconn = c->h.disconn = false;
	CHECK(run_until(both_gone, 8000u) && p->h.disc_reason == 0x08u, "the link of the gone side did not time out");
	printf("  its own link lost at once                    ok    0x%02X after %.2f s\n", p->h.disc_reason,
			(double)(W.now - t_try) / 1e9);
	c->deaf = false;
	p->h.conn_status = 0xFFu;
	c->h.conn_status = 0xFFu;
	memcpy(&cc[4], pbd, 6);
	const int64_t t0 = W.now;
	send_h4(c, cc, sizeof(cc));
	run_until(any_conn_end, 12000u);
	print_diag("page after a page");
	CHECK(both_conn(), "the scanner did not answer after its own page (central status 0x%02X)", c->h.conn_status);
	printf("  found and paged after its own page           ok    %.2f s\n", (double)(W.now - t0) / 1e9);
	/* both page each other (a sink's own page of its source, the source paging it): neither scans meanwhile; the
	 * page of the one that started first ends, it scans (the host's window between two pages, 5.2 s), and the other,
	 * which pages again and again as a host does, gets it */
	{
		const uint8_t off[] = { 0x01u, 0x06u, 0x04u, 0x03u, 0x00u, 0x0Bu, 0x13u };
		const uint8_t noscan[] = { 0x01u, 0x1Au, 0x0Cu, 0x01u, 0x00u };
		p->h.disconn = c->h.disconn = false;
		send_h4(c, off, sizeof(off));
		CHECK(run_until(both_gone, 8000u), "the link was not closed (%u %u)", p->h.disconn, c->h.disconn);
		send_h4(c, noscan, sizeof(noscan));
		run_until(NULL, 50u);
		p->h.conn_status = c->h.conn_status = 0xFFu;
		p->h.conn = c->h.conn = false;
		uint8_t pc[17];
		memcpy(pc, cc, sizeof(pc));
		memcpy(&pc[4], cbd, 6);
		send_h4(p, pc, sizeof(pc));
		run_until(NULL, 2000u);
		send_h4(c, cc, sizeof(cc));
		CHECK(run_until(x_page_over, 8000u) && p->h.conn_status != 0u, "the first page was answered (0x%02X)",
				p->h.conn_status);
		const int64_t t_w = W.now;
		bool in = false;
		while (!in && W.now - t_w < 5200LL * 1000000LL) {
			in = run_until(both_conn, 20u);
			if (!in && c->h.conn_status != 0xFFu && c->h.conn_status != 0u) {
				c->h.conn_status = 0xFFu; /* its page timed out: the next one */
				send_h4(c, cc, sizeof(cc));
			}
		}
		printf("  the other's page in the window after its own   %s    %.2f s\n", in ? "ok" : "--",
				(double)(W.now - t_w) / 1e9);
		CHECK(in, "the other's pages did not get in within 5.2 s of the end of its own (central status 0x%02X)",
				c->h.conn_status);
	}
	/* the link the other side opened stays past every deadline of the failed attempt (three pages of 5.5 s and the
	 * 12 s of its setup, from its start), with frames both ways */
	p->h.disconn = c->h.disconn = false;
	if (stream(20u, 300u, 20u, 300u, 3000u, "frames on the link the other side opened")) {
		return 1;
	}
	const int64_t until = t_try + 30000LL * 1000000LL;
	if (W.now < until) {
		run_until(NULL, (uint32_t)((until - W.now) / 1000000LL));
	}
	CHECK(!p->h.disconn && !c->h.disconn && both_conn(), "the link was closed (0x%02X)", p->h.disc_reason);
	if (stream(20u, 300u, 20u, 300u, 3000u, "frames after the failed attempt's deadlines")) {
		return 1;
	}
	printf("  the link stays past the attempt's deadlines  ok    %.1f s after it began\n",
			(double)(W.now - t_try) / 1e9);
	return 0;
}

/* ==== Role switch (local change, --switch) ==== */

static int g_si, g_so;            /* initiator and responder of the switch in flight */
static uint32_t g_ei, g_eo;       /* their role event counts before it */
static uint16_t g_ai, g_ao;       /* their armed counts before it */
static uint16_t g_fhs;            /* the responder's (or initiator's) FHS count before it */
static int g_new_p;               /* the node that becomes the new peripheral */

static bool sw_events(void) { return W.n[g_si].h.role_evt > g_ei && W.n[g_so].h.role_evt > g_eo; }
static uint16_t sw_armed(int k)
{
	br_switch_diag_t d;
	br_engine_get_switch_diag(W.n[k].eng, &d);
	return d.armed;
}
static uint16_t sw_fhs_rx(int k)
{
	br_switch_diag_t d;
	br_engine_get_switch_diag(W.n[k].eng, &d);
	return d.fhs_rx;
}
static bool sw_both_armed(void) { return sw_armed(g_si) > g_ai && sw_armed(g_so) > g_ao; }
static bool sw_fhs_taken(void) { return sw_fhs_rx(g_new_p) > g_fhs; }

/* deaf: 0 nobody, 1 the responder from the moment both agreed, 2 the new peripheral once it has taken the FHS */
static int switch_once(int init, int deaf, bool *ok)
{
	node_t *i = &W.n[init];
	node_t *o = &W.n[1 - init];
	g_si = init;
	g_so = 1 - init;
	g_ei = i->h.role_evt;
	g_eo = o->h.role_evt;
	g_ai = sw_armed(g_si);
	g_ao = sw_armed(g_so);
	g_new_p = i->h.periph ? g_so : g_si;
	g_fhs = sw_fhs_rx(g_new_p);
	const bool i_was_p = i->h.periph;
	const uint8_t a[3] = { 0x00u, 0x0Bu, (uint8_t)(i->h.periph ? 1u : 0u) };
	send_vendor(i, BR_VS_SWITCH_REQ, a, 3u);
	CHECK(i->h.last_status == 0u, "BR_VS_SWITCH_REQ refused (0x%02X)", i->h.last_status);
	if (deaf == 1) {
		CHECK(run_until(sw_both_armed, 2000u), "the switch was not agreed");
		o->deaf = true;
	} else if (deaf == 2) {
		if (run_until(sw_fhs_taken, 2000u)) {
			W.n[g_new_p].deaf = true;
		}
	}
	const bool got = run_until(sw_events, 3000u);
	i->deaf = false;
	o->deaf = false;
	CHECK(got, "no HCI_Role_Change on both sides (%u %u)", (unsigned)(i->h.role_evt - g_ei),
			(unsigned)(o->h.role_evt - g_eo));
	CHECK(i->h.role_status == o->h.role_status, "the two sides disagree: status 0x%02X and 0x%02X",
			i->h.role_status, o->h.role_status);
	*ok = (i->h.role_status == 0u);
	if (*ok) {
		CHECK(i->h.periph == !i_was_p && o->h.periph == i_was_p, "roles not exchanged");
	} else {
		CHECK(i->h.role_status == 0x35u, "status 0x%02X", i->h.role_status);
		CHECK(i->h.periph == i_was_p && o->h.periph == !i_was_p, "roles changed after a failed switch");
	}
	C = W.n[0].h.periph ? 1 : 0;
	P = 1 - C;
	return 0;
}

/* A switch that has to work: tried again after a failure (a lost FHS acknowledgement fails it, as in the spec). */
static int switch_roles(int init, const char *what)
{
	const int64_t t0 = W.now;
	for (int n = 0; n < 4; n++) {
		bool ok = false;
		if (switch_once(init, 0, &ok)) {
			return 1;
		}
		if (ok) {
			br_switch_diag_t d;
			br_engine_get_switch_diag(W.n[init].eng, &d);
			printf("  %-44s ok    %.2f s, %d tries, FHS slot %u; node %d central\n", what,
					(double)(W.now - t0) / 1e9, n + 1, (unsigned)d.last_k, C);
			return 0;
		}
		run_until(NULL, 30u);
	}
	CHECK(0, "%s: the switch failed four times", what);
}

static int three_slots(void)
{
	const uint8_t three = 3u;
	send_vendor(&W.n[C], BR_VS_SET_TX_SLOTS, &three, 1u);
	send_vendor(&W.n[C], BR_VS_SET_RX_SLOTS, &three, 1u);
	send_vendor(&W.n[P], BR_VS_SET_TX_SLOTS, &three, 1u);
	return 0;
}

static int both_ways(const char *label)
{
	char w1[64], w2[64];
	snprintf(w1, sizeof(w1), "%s, 1-slot both ways", label);
	snprintf(w2, sizeof(w2), "%s, 3-slot both ways", label);
	if (stream(30u, 200u, 30u, 200u, 8000u, w1)) {
		return 1;
	}
	three_slots();
	return stream(40u, 600u, 40u, 600u, 12000u, w2);
}

static bool enc_off_both(void) { return !W.n[C].h.enc_on && !W.n[P].h.enc_on; }

static int start_enc(void)
{
	for (int k = 0; k < NODES; k++) {
		for (int j = 0; j < 16; j++) {
			W.n[k].h.kc[j] = (uint8_t)(0x3Cu ^ (uint8_t)(j * 11));
		}
		W.n[k].h.answer_enc = true;
	}
	uint8_t se[42] = { 0x00u, 0x0Bu };
	memcpy(&se[34], k_iv, 8);
	for (int j = 0; j < 16; j++) {
		se[2 + j] = (uint8_t)rnd();
	}
	memcpy(&se[18], W.n[C].h.kc, 16);
	send_vendor(&W.n[C], BR_VS_START_ENC, se, g_aes ? 42u : 34u);
	CHECK(W.n[C].h.last_status == 0u, "BR_VS_START_ENC refused");
	if (W.n[C].h.clear_mode) {
		const uint8_t none[2] = { (uint8_t)(15u << 1), 0u };
		W.n[C].h.clear_mode = false;
		send_lmp(&W.n[C], none, 2u);
	}
	CHECK(run_until(enc_both, 3000u), "encryption did not start (central %d, peripheral %d)", (int)W.n[C].h.enc_on,
			(int)W.n[P].h.enc_on);
	return 0;
}

/* Local change: frames of both hosts that wait while encryption is off, or about to go off; none may arrive. */
static uint32_t g_held[NODES];

static int hold_begin(const char *what)
{
	for (int k = 0; k < NODES; k++) {
		g_held[k] = W.n[1 - k].h.sdu_rx + 3u;
		for (int i = 0; i < 3; i++) {
			CHECK(send_sdu(&W.n[k], 300u), "%s: no room for a frame", what);
		}
	}
	run_until(NULL, 400u);
	for (int k = 0; k < NODES; k++) {
		CHECK(W.n[1 - k].h.sdu_rx + 3u == g_held[k], "%s: node %d sent a frame", what, k);
	}
	return 0;
}

static bool sniff_quiet(void);
static bool held_arrived(void) { return W.n[1].h.sdu_rx == g_held[0] && W.n[0].h.sdu_rx == g_held[1]; }

static int stop_enc(void)
{
	const uint8_t h2[2] = { 0x00u, 0x0Bu };
	/* the hosts have agreed on it, and an answer comes after the packet in flight (4.2.5.1, 4.2.5.5) */
	CHECK(run_until(sniff_quiet, 1000u), "a packet without an end");
	send_vendor(&W.n[C], BR_VS_STOP_ENC_LMP, h2, 2u);
	CHECK(W.n[C].h.last_status == 0u, "BR_VS_STOP_ENC_LMP refused (0x%02X)", W.n[C].h.last_status);
	CHECK(run_until(enc_off_both, 3000u), "encryption did not stop (central %d, peripheral %d)", (int)W.n[C].h.enc_on,
			(int)W.n[P].h.enc_on);
	return 0;
}

/* Encryption is off and starts again, and the central sends LMP_encryption_mode_req for none behind its
 * LMP_start_encryption_req, in clear as it is not on there yet (or it is someone else's): it holds nothing back once the
 * link is encrypted. In cipher, when it has to be sent again or our answer was faster, it does until it is refused. */
static int hold_in_clear(void)
{
	host_t *h = &W.n[P].h;
	uint32_t hits = 0u;
	for (uint32_t w = 0; w < 24u && hits < 3u; w++) {
		if (hold_begin("(d) before a start")) {
			return 1;
		}
		const uint32_t all = h->modes, clear = h->modes_in_clear;
		h->enc_wait_us      = (w % 6u) * 625u;
		W.n[C].h.clear_mode = true;
		if (start_enc()) {
			return 1;
		}
		run_until(NULL, 100u);
		CHECK(h->modes == all + 1u, "(d) the request did not arrive");
		if (h->modes_in_clear == clear) {
			const uint8_t no[3] = { (uint8_t)(4u << 1), 15u, 0x25u };
			send_lmp(&W.n[P], no, 3u);
		} else {
			hits++;
		}
		CHECK(run_until(held_arrived, 3000u), "(d) a request in %s, the host %u us late: the frames do not go on",
				h->modes_in_clear == clear ? "cipher" : "clear", (unsigned)h->enc_wait_us);
		if (stop_enc()) {
			return 1;
		}
	}
	CHECK(hits != 0u, "(d) no request came in clear");
	h->enc_wait_us = 0u;
	return 0;
}

/* One side asks for a pause (or for no encryption), the other one refuses: nothing goes out in between, then all does. */
static int hold_refused(int by)
{
	static const uint8_t ask[2][2]  = { { (127u << 1), 23u }, { (15u << 1), 0u } };
	static const uint8_t no[2][5]   = { { (127u << 1), 2u, 127u, 23u, 0x23u }, { (4u << 1), 15u, 0x25u } };
	const uint8_t tid = (uint8_t)(by == C ? 0u : 1u);
	for (int i = 0; i < 2; i++) {
		uint8_t a[2] = { (uint8_t)(ask[i][0] | tid), ask[i][1] }, r[5];
		memcpy(r, no[i], 5);
		r[0] = (uint8_t)(r[0] | tid);
		send_lmp(&W.n[by], a, 2u);
		run_until(NULL, 150u); /* the other side has it, also if a packet or two are lost: until then it may send */
		if (hold_begin(i ? "(d) no encryption asked for" : "(d) a pause asked for")) {
			return 1;
		}
		send_lmp(&W.n[1 - by], r, i ? 3u : 5u);
		CHECK(run_until(held_arrived, 3000u), "(d) refused: the frames did not go on");
	}
	return 0;
}

/* Node b opens the link to node a; then the switches, both ways, with streams in between. */
static int run_switch(int b, int a)
{
	C = b;
	P = a;
	node_t *c = &W.n[C];
	node_t *p = &W.n[P];
	uint8_t pbd[6];
	br_engine_get_bdaddr(p->eng, pbd);
	printf("run: role switch, node %d opens the link to node %d\n", b, a);
	const uint8_t scan[] = { 0x01u, 0x1Au, 0x0Cu, 0x01u, 0x02u };
	send_h4(p, scan, sizeof(scan));
	c->h.conn_status = 0xFFu;
	uint8_t cc[17] = { 0x01u, 0x05u, 0x04u, 13u };
	memcpy(&cc[4], pbd, 6);
	cc[10] = 0x18u;
	cc[11] = 0xCCu;
	cc[12] = 0x01u;
	send_h4(c, cc, sizeof(cc));
	run_until(any_conn_end, 15000u);
	CHECK(both_conn(), "no connection (central status 0x%02X)", c->h.conn_status);
	for (int k = 0; k < NODES; k++) {
		W.n[k].h.auto_switch = true;
	}
	if (both_ways("before")) {
		return 1;
	}
	if (W.no_reply) {
		/* (f) the central's radio has no peripheral role (as the ESP32-C3's): its controller refuses the switch its
		 * host agreed to (0x11), the peripheral sends its FHS in vain and goes back (0x35), the old link goes on */
		g_si = P;
		g_so = C;
		g_ei = p->h.role_evt;
		g_eo = c->h.role_evt;
		const uint8_t req[3] = { 0x00u, 0x0Bu, 1u };
		send_vendor(p, BR_VS_SWITCH_REQ, req, 3u);
		CHECK(p->h.last_status == 0u, "BR_VS_SWITCH_REQ refused (0x%02X)", p->h.last_status);
		CHECK(run_until(sw_events, 3000u), "no HCI_Role_Change on both sides");
		CHECK(c->h.role_status == 0x11u && p->h.role_status == 0x35u, "status 0x%02X (central), 0x%02X (peripheral)",
				c->h.role_status, p->h.role_status);
		CHECK(p->h.periph && !c->h.periph, "roles changed");
		br_switch_diag_t d;
		br_engine_get_switch_diag(p->eng, &d);
		CHECK(d.fhs_tx > 0u && d.failed == 1u, "FHS sent %u, failed %u", (unsigned)d.fhs_tx, (unsigned)d.failed);
		printf("  (f) the central cannot be a peripheral        ok    0x11 and 0x35, %u FHS sent, node %d central\n",
				(unsigned)d.fhs_tx, C);
		return both_ways("after (f)");
	}

	/* (a) the peripheral of a link the other side opened asks, and becomes the central */
	if (switch_roles(P, "(a) the peripheral asks") || both_ways("after (a)")) {
		print_diag("switch a");
		return 1;
	}
	/* (b) the central asks (as a phone may), the peripheral accepts and becomes the central */
	if (switch_roles(C, "(b) the central asks") || both_ways("after (b)")) {
		print_diag("switch b");
		return 1;
	}
	/* (c) the other side goes deaf: both go back to the old piconet, which goes on */
	bool ok = true;
	if (switch_once(P, 1, &ok)) {
		return 1;
	}
	CHECK(!ok, "(c) a switch with a deaf responder went through");
	printf("  (c) responder deaf from the agreement        ok    both back, node %d central\n", C);
	if (stream(30u, 300u, 30u, 300u, 8000u, "after (c), both ways")) {
		return 1;
	}
	if (switch_once(C, 2, &ok)) {
		return 1;
	}
	printf("  (c) new peripheral deaf after the FHS        ok    %s, node %d central\n", ok ? "went through" : "both back", C);
	if (stream(30u, 300u, 30u, 300u, 8000u, "after (c2), both ways")) {
		return 1;
	}

	/* (d) encryption: stopped by the central, the switch, started again by the new central; no frame in clear */
	const uint8_t none[2] = { (15u << 1), 0u }, on[2] = { (15u << 1), 1u };
	send_lmp(&W.n[C], none, 2u);
	if (stream(3u, 300u, 3u, 300u, 3000u, "(d) no encryption asked for, without any") || start_enc()) {
		return 1;
	}
	send_lmp(&W.n[C], on, 2u);
	if (stream(30u, 600u, 30u, 600u, 10000u, "(d) encrypted before")) {
		return 1;
	}
	if (hold_refused(C) || hold_refused(P) || stop_enc() || hold_in_clear() || hold_begin("(d) after the stop") ||
	    switch_roles(P, "(d) the switch") || start_enc()) {
		print_diag("switch d");
		return 1;
	}
	CHECK(run_until(held_arrived, 3000u), "(d) the frames that waited did not arrive");
	printf("  (d) frames from before the switch            ok    after it, encrypted\n");
	if (both_ways("(d) encrypted by the new central")) {
		print_diag("switch d");
		return 1;
	}

	/* (e) AFH: the central's map, the switch on its channels (encryption off for it), then the new central's map */
	uint8_t afh[13] = { 0x00u, 0x0Bu, 1u };
	for (int ch = 0; ch < 79; ch += 2) {
		afh[3 + ch / 8] = (uint8_t)(afh[3 + ch / 8] | (1u << (ch % 8)));
	}
	send_vendor(&W.n[C], BR_VS_SET_AFH, afh, sizeof(afh));
	CHECK(W.n[C].h.last_status == 0u, "BR_VS_SET_AFH refused (0x%02X)", W.n[C].h.last_status);
	if (stream(40u, 600u, 40u, 600u, 12000u, "(e) AFH on 40 channels")) {
		return 1;
	}
	if (stop_enc() || switch_roles(C, "(e) the switch under AFH") || start_enc() || stream(20u, 300u, 20u, 300u, 8000u, "(e) after, no AFH")) {
		print_diag("switch e");
		return 1;
	}
	memset(&afh[3], 0, 10);
	for (int ch = 1; ch < 79; ch += 3) {
		afh[3 + ch / 8] = (uint8_t)(afh[3 + ch / 8] | (1u << (ch % 8)));
	}
	send_vendor(&W.n[C], BR_VS_SET_AFH, afh, sizeof(afh));
	CHECK(W.n[C].h.last_status == 0u, "BR_VS_SET_AFH of the new central refused (0x%02X)", W.n[C].h.last_status);
	if (both_ways("(e) the new central's map (26 channels)")) {
		print_diag("switch e2");
		return 1;
	}
	for (int k = 0; k < NODES; k++) {
		br_switch_diag_t d;
		br_engine_get_switch_diag(W.n[k].eng, &d);
		printf("  node %d: switches agreed %u, done %u, failed %u, FHS sent %u, FHS heard %u, POLLs %u\n", k,
				(unsigned)d.armed, (unsigned)d.done, (unsigned)d.failed, (unsigned)d.fhs_tx, (unsigned)d.fhs_rx,
				(unsigned)d.polls);
	}
	print_diag("switch end");
	return 0;
}

/* ==== Voice (local change) ==== */

static int v_mode; /* 0 off, 1 sco, 2 esco, 3 esco with a window */
static bool g_acl_second; /* --acl-second */
static bool g_afh_change; /* --afh-change */
static bool g_clear;      /* --clear: a link without encryption */
static uint32_t g_voice_late; /* --voice-late: ms */
static uint32_t g_voice_end;  /* --voice-end: rounds */
static uint8_t g_pool = 4u;

static void voice_counts(host_t *h, uint32_t *rx, uint32_t *good)
{
	*rx   = h->v_rx;
	*good = h->v_good;
}

static void print_sco(const char *label)
{
	for (int k = 0; k < NODES; k++) {
		br_sco_diag_t d;
		br_engine_get_sco_diag(W.n[k].eng, &d);
		const host_t *h = &W.n[k].h;
		printf("  [%s] node %d (%s): instances %u, good %u (in the window %u), crc failed %u, none %u; sent %u "
				"(again in the window %u), acked %u, windows skipped %u, missed %u, yielded %u, underruns %u, dropped dup %u | "
				"host: %u packets, %u good, %u wrong bytes, %u flagged bad, %u lost, %u out of order\n", label, k,
				k == C ? "central" : "peripheral", (unsigned)d.instances, (unsigned)d.rx_ok, (unsigned)d.rx_window,
				(unsigned)d.rx_bad, (unsigned)d.rx_none, (unsigned)d.tx, (unsigned)d.tx_retx, (unsigned)d.tx_acked,
				(unsigned)d.win_skipped, (unsigned)d.missed, (unsigned)d.yielded, (unsigned)d.underruns, (unsigned)d.dup,
				(unsigned)h->v_rx, (unsigned)h->v_good, (unsigned)h->v_corrupt, (unsigned)h->v_bad,
				(unsigned)h->v_lost, (unsigned)h->v_dup);
	}
}

/* Voice for ms milliseconds, L2CAP frames both ways meanwhile if acl. */
static int voice_phase(uint32_t ms, bool acl, const char *what)
{
	uint32_t rx0[NODES], good0[NODES];
	for (int k = 0; k < NODES; k++) {
		voice_counts(&W.n[k].h, &rx0[k], &good0[k]);
	}
	const int64_t t0 = W.now;
	br_sco_diag_t y0;
	br_engine_get_sco_diag(W.n[C].eng, &y0);
	const bool gap = W.c3; /* the central yields instances to the ACL (br_sco.c): fewer frames, fewer good packets */
	if (acl) {
		if (stream(gap ? 12u : 60u, 200u, gap ? 12u : 60u, 200u, ms, what)) {
			print_sco("acl");
			return 1;
		}
	} else {
		run_until(NULL, ms);
	}
	br_sco_diag_t y1;
	br_engine_get_sco_diag(W.n[C].eng, &y1);
	const double s = (double)(W.now - t0) / 1e9;
	const double want = s / 0.00375; /* instances in that time */
	/* A packet is lost with loss_pct each way, and the peripheral answers only what it heard: about 2 * loss lost.
	 * An HV3 has no CRC: the simulator's bit errors (1 in 50 packets) reach the host as wrong bytes. With the
	 * window (a central with 6 items or more) an EV3 goes again. */
	const double loss  = (double)W.loss_pct / 100.0;
	const double twice = 2.0 * loss + 0.02; /* one try fails: either way lost, or a bit wrong */
	const double yshare = (double)(y1.yielded - y0.yielded) / want;
	const bool   win    = v_mode == 3 && g_pool >= 6u && !gap; /* a gap radio queues no windows */
	const double floor  = (win ? 0.995 - 2.0 * twice * twice : 0.96 - 2.5 * loss) - yshare;
	if (gap) {
		printf("  %-44s central yielded %u instances to the ACL (%.1f %%; its packet still sent in %u), %u items lost "
				"to the busy radio\n", what, (unsigned)(y1.yielded - y0.yielded), 100.0 * yshare,
				(unsigned)(y1.yield_tx - y0.yield_tx), (unsigned)W.n[C].gap_hits);
		CHECK(W.n[C].gap_hits == 0u, "%s: %u items of the central would have stalled its schedule", what,
				(unsigned)W.n[C].gap_hits);
		/* --acl-second: an instance given to the ACL takes the next one with it */
		CHECK(yshare <= (acl ? (g_acl_second ? 0.42 : 0.26) : (g_acl_second ? 0.03 : 0.02)),
				"%s: %.1f %% of the instances yielded", what, 100.0 * yshare);
	}
	for (int k = 0; k < NODES; k++) {
		const host_t *h = &W.n[k].h;
		const uint32_t rx = h->v_rx - rx0[k], good = h->v_good - good0[k];
		const double share = rx ? (double)good / (double)rx : 0.0;
		printf("  %-44s node %d: %u packets (%.0f instances), %.2f %% good\n", what, k, (unsigned)rx, want,
				100.0 * share);
		CHECK((double)rx > want * 0.97 && (double)rx < want * 1.03, "%s: node %d got %u packets in %.0f instances",
				what, k, (unsigned)rx, want);
		CHECK(share >= floor, "%s: node %d: %.2f %% good, below %.0f %%", what, k, 100.0 * share, 100.0 * floor);
		CHECK(h->v_dup == 0u, "%s: node %d: a packet twice or out of order", what, k);
	}
	return 0;
}

/* Local change: encryption off and on during a call (a new key): the voice goes on, but silent as long as it is in clear.
 * What comes meanwhile counts as lost: an HV3 has no CRC, and one side may still use the cipher and the other not; an EV3
 * in clear may be anyone's. */
static int voice_pause(void)
{
	if (stop_enc()) {
		return 1;
	}
	run_until(NULL, 20u);
	uint32_t rx0[NODES], good0[NODES], lost0[NODES];
	for (int k = 0; k < NODES; k++) {
		voice_counts(&W.n[k].h, &rx0[k], &good0[k]);
		lost0[k] = W.n[k].h.v_lost;
	}
	run_until(NULL, 300u);
	for (int k = 0; k < NODES; k++) {
		const host_t *h = &W.n[k].h;
		const uint32_t rx = h->v_rx - rx0[k], silent = h->v_lost - lost0[k];
		CHECK(rx > 70u && h->v_good == good0[k], "a pause in a call: node %d heard %u packets of voice in clear", k,
				(unsigned)(h->v_good - good0[k]));
		CHECK(silent == rx,
				"a pause in a call: node %d: %u of %u packets silent", k, (unsigned)silent, (unsigned)rx);
	}
	if (start_enc()) {
		return 1;
	}
	run_until(NULL, 20u);
	printf("  encryption off and on in the call            ok    silent in clear\n");
	return voice_phase(2000u, false, "voice with the new key");
}

/* The packets start on node n: its host sends two, then one for each it gets. */
static void voice_on(node_t *n)
{
	if (n->h.voice) {
		return;
	}
	n->h.voice = true;
#if SIM_VOICE_AUDIO
	if (a_codec) {
		const int k = (int)(n - W.n);
		voice_audio_init(&g_va[k].tx, (voice_audio_codec_t)a_codec);
		voice_audio_init(&g_va[k].rx, (voice_audio_codec_t)a_codec);
		g_va[k].tx_pos = 0u;
		g_va[k].n      = 0u;
	}
#endif
	send_voice(n);
	send_voice(n);
}

/* ==== The link negotiated by LMP (local change, --lmp-peer): our LMP on node 0, a scripted peer on node 1 ==== */

enum { PEER_NONE = 0, PEER_INSIST_W2, PEER_OFFER_T12, PEER_REFUSE_ESCO, PEER_RACE };
static int g_peer_case;

#if SIM_LMP
#include "btc_lmp.h"

static const char *const g_peer_names[] = { "", "insist-w2", "offer-t12", "refuse-esco", "race" };

static struct {
	btc_lmp_t lmp;
	int       node;        /* ours: 0 */
	uint8_t   add_fail;    /* BR_VS_SCO_ADD refused (status), for btc_lmp_sync_add_failed after the PDU */
	int       outcomes;
	uint8_t   status;
	btc_lmp_sync_t link;
	int       removed;
	int       codec_fallbacks; /* our "HFP": mSBC refused, CVSD asked for next */
	uint8_t   air;
} g_us;

static struct {
	int      node;         /* 1 */
	bool     central;
	bool     asked;        /* its own transaction is under way */
	uint8_t  tid;
	uint8_t  offers;       /* its proposals in the transaction */
	uint8_t  prop[16];     /* its last eSCO proposal, taken when accepted */
	uint8_t  sco[7];       /* its last SCO request */
	bool     on;
	bool     esco;
	uint8_t  t, w;
	uint32_t pdus_rx;
} g_pe;

static void us_send(void *ctx, const uint8_t *pdu, uint8_t len)
{
	(void)ctx;
	send_lmp(&W.n[g_us.node], pdu, len);
}

static bool us_add(void *ctx, const btc_lmp_sync_t *p)
{
	(void)ctx;
	node_t *n = &W.n[g_us.node];
	const uint8_t add[10] = { 0x00u, 0x0Bu, p->esco ? 1u : 0u, p->lt_addr, p->t_slots, p->d_slots, p->w_slots,
	                          (uint8_t)(p->init2 ? 0x02u : 0x00u), p->len, 0x55u };
	send_vendor(n, BR_VS_SCO_ADD, add, 10u);
	if (n->h.last_status != 0u) {
		g_us.add_fail = n->h.last_status; /* as on the boards: the refusal comes later (btc_host.cpp) */
	} else {
		voice_on(n);
	}
	return true;
}

static void us_remove(void *ctx)
{
	(void)ctx;
	const uint8_t rem[2] = { 0x00u, 0x0Bu };
	W.n[g_us.node].h.voice = false;
	send_vendor(&W.n[g_us.node], BR_VS_SCO_REMOVE, rem, 2u);
}

static void us_outcome(void *ctx, uint8_t status, const btc_lmp_sync_t *p)
{
	(void)ctx;
	g_us.outcomes++;
	g_us.status = status;
	if (p) {
		g_us.link = *p;
	}
	if (!W.quiet) {
		printf("  our LMP: outcome 0x%02X (%s, T %u W %u, air mode %u)\n", status, p && p->esco ? "eSCO" : "SCO",
				p ? p->t_slots : 0u, p ? p->w_slots : 0u, p ? p->air_mode : 0u);
	}
}

static void us_removed(void *ctx, uint8_t reason)
{
	(void)ctx;
	(void)reason;
	g_us.removed++;
}

static void pe_send(const uint8_t *pdu, uint8_t len)
{
	send_lmp(&W.n[g_pe.node], pdu, len);
}

static void pe_add(bool esco, uint8_t lt, uint8_t t, uint8_t d, uint8_t w, uint8_t flags, uint8_t air)
{
	node_t *n = &W.n[g_pe.node];
	const uint8_t add[10] = { 0x00u, 0x0Bu, esco ? 1u : 0u, lt, t, d, w, flags, 30u, air == 2u ? 0x55u : 0x00u };
	send_vendor(n, BR_VS_SCO_ADD, add, 10u);
	if (n->h.last_status == 0u) {
		g_pe.on   = true;
		g_pe.esco = esco;
		g_pe.t    = t;
		g_pe.w    = w;
		voice_on(n);
	}
	g_pe.asked = false;
}

static void pe_esco_req(uint8_t tid, uint8_t handle, uint8_t lt, uint8_t d, uint8_t t, uint8_t w, uint8_t pkt,
		uint8_t len, uint8_t air, uint8_t neg)
{
	const uint8_t q[16] = { (uint8_t)((127u << 1) | tid), 12u, handle, lt, 0u, d, t, w, pkt, pkt, len, 0u, len, 0u,
	                        air, neg };
	memcpy(g_pe.prop, q, 16u);
	g_pe.tid = tid;
	g_pe.offers++;
	pe_send(q, 16u);
}

/* its own request, the way it asks first (offer-t12: 2-EV3 at Tesco 12; race: EV3 at Tesco 6 like ours) */
static void pe_start(uint8_t air)
{
	const uint8_t tid = (uint8_t)(g_pe.central ? 0u : 1u);
	const uint8_t h = (uint8_t)(g_pe.central ? 1u : 0u), lt = (uint8_t)(g_pe.central ? 2u : 0u),
	              d = (uint8_t)(g_pe.central ? 2u : 0u);
	g_pe.asked  = true;
	g_pe.offers = 0u;
	if (g_peer_case == PEER_OFFER_T12) {
		pe_esco_req(tid, h, lt, d, 12u, 4u, 0x26u /* 2-EV3 */, 60u, air, 0u);
	} else {
		pe_esco_req(tid, h, lt, d, 6u, 0u, 0x07u, 30u, air, 0u);
	}
}

static void pe_on_lmp(const uint8_t *q, uint8_t len)
{
	const uint8_t op = (uint8_t)(q[0] >> 1), tid = (uint8_t)(q[0] & 1u);
	g_pe.pdus_rx++;
	if (op == 127u && len >= 16u && q[1] == 12u) {
		/* an eSCO request: ours, or our answer or counter proposal to its own */
		const uint8_t handle = q[2], lt = q[3], flags = q[4], d = q[5], t = q[6], w = q[7], pkt = q[8], ln = q[10],
		              air = q[14];
		const bool mine = g_pe.asked && tid == g_pe.tid;
		if (g_pe.asked && !mine) {
			if (g_pe.central) {
				const uint8_t no[5] = { (uint8_t)((127u << 1) | tid), 2u, 127u, 12u, 0x23u };
				pe_send(no, 5u); /* the central's transaction goes on */
				return;
			}
			g_pe.asked = false; /* the peripheral's gives way */
		}
		if (!mine) {
			g_pe.offers = 0u;
		}
		if (g_peer_case == PEER_REFUSE_ESCO) {
			const uint8_t no[5] = { (uint8_t)((127u << 1) | tid), 2u, 127u, 12u, 0x1Au };
			pe_send(no, 5u);
			return;
		}
		const bool ev3 = pkt == 0x07u && ln == 30u && t == 6u && (w == 0u || w == 2u);
		if (g_peer_case == PEER_INSIST_W2 && (!ev3 || w != 2u || (g_pe.central && handle == 0u))) {
			/* its proposal: ours with a window (as the central, with the handle and LT_ADDR it gives) */
			pe_esco_req(tid, g_pe.central ? 1u : handle, g_pe.central ? 2u : lt, g_pe.central ? 2u : d, 6u, 2u, 0x07u,
					30u, air, 1u);
			g_pe.asked = true;
			return;
		}
		if (g_peer_case == PEER_OFFER_T12 && mine && g_pe.offers < 2u) {
			pe_esco_req(tid, handle, lt, d, 12u, 2u, 0x0Du /* EV5 */, 60u, air, 1u);
			return;
		}
		if (g_pe.central && handle == 0u) {
			/* a peripheral's request: the central answers with its own (handle 1, LT_ADDR 2) */
			pe_esco_req(tid, 1u, 2u, 2u, 6u, ev3 ? w : 0u, 0x07u, 30u, air, ev3 ? 0u : 4u);
			g_pe.asked = true;
			return;
		}
		if (!ev3) {
			pe_esco_req(tid, handle, lt, d, 6u, 0u, 0x07u, 30u, air, 4u);
			g_pe.asked = true;
			return;
		}
		const uint8_t acc[4] = { (uint8_t)((127u << 1) | tid), 1u, 127u, 12u };
		pe_add(true, lt, t, d, w, flags, air);
		pe_send(acc, 4u);
		return;
	}
	if (op == 127u && len >= 4u && q[1] == 1u && q[2] == 127u && q[3] == 12u) {
		/* its proposal accepted */
		if (g_pe.asked && tid == g_pe.tid) {
			pe_add(true, g_pe.prop[3], g_pe.prop[6], g_pe.prop[5], g_pe.prop[7], g_pe.prop[4], g_pe.prop[14]);
		}
		return;
	}
	if (op == 127u && len >= 5u && q[1] == 2u && q[2] == 127u && q[3] == 12u) {
		if (tid == g_pe.tid) {
			g_pe.asked = false; /* its proposal refused */
		}
		return;
	}
	if (op == 43u && len >= 7u) {
		/* an SCO request */
		if (g_pe.central && q[1] == 0u) {
			const uint8_t r[7] = { (uint8_t)((43u << 1) | tid), 1u, 0u, 2u, 6u, 2u, q[6] };
			memcpy(g_pe.sco, r, 7u);
			g_pe.asked = true;
			g_pe.tid   = tid;
			pe_send(r, 7u);
			return;
		}
		const uint8_t acc[2] = { (uint8_t)((3u << 1) | tid), 43u };
		pe_add(false, 0u, q[4], q[3], 0u, q[2], q[6]);
		pe_send(acc, 2u);
		return;
	}
	if (op == 3u && len >= 2u && q[1] == 43u && g_pe.asked && tid == g_pe.tid) {
		pe_add(false, 0u, g_pe.sco[4], g_pe.sco[3], 0u, g_pe.sco[2], g_pe.sco[6]);
		return;
	}
	if ((op == 127u && len >= 4u && q[1] == 13u) || (op == 44u && len >= 3u)) {
		/* removal */
		const uint8_t rem[2] = { 0x00u, 0x0Bu };
		send_vendor(&W.n[g_pe.node], BR_VS_SCO_REMOVE, rem, 2u);
		W.n[g_pe.node].h.voice = false;
		g_pe.on = false;
		if (op == 127u) {
			const uint8_t acc[4] = { (uint8_t)((127u << 1) | tid), 1u, 127u, 13u };
			pe_send(acc, 4u);
		} else {
			const uint8_t acc[2] = { (uint8_t)((3u << 1) | tid), 44u };
			pe_send(acc, 2u);
		}
	}
}

static void lmp_rx(node_t *n, const uint8_t *pdu, uint8_t len)
{
	if (g_peer_case == PEER_NONE || len == 0u) {
		return;
	}
	const uint8_t op = (uint8_t)(pdu[0] >> 1);
	if (op == 17u || op == 18u) {
		return; /* encryption on and off is answered in host_event, before our LMP has its link (lmp_negotiate) */
	}
	if ((int)(n - W.n) == g_us.node) {
		btc_lmp_on_pdu(&g_us.lmp, pdu, len);
		if (g_us.add_fail != 0u) {
			const uint8_t st = g_us.add_fail;
			g_us.add_fail = 0u;
			btc_lmp_sync_add_failed(&g_us.lmp, st);
		}
	} else {
		pe_on_lmp(pdu, len);
	}
}

static bool lmp_settled(void)
{
	return g_us.outcomes > 0 && (g_us.status == 0u ? g_pe.on : g_us.lmp.sync_state == BTC_SYNC_IDLE);
}

/* Negotiates the link; returns the voice mode it came to (1 SCO, 2 eSCO without a window, 3 with one), 0 on failure. */
static int lmp_negotiate(void)
{
	memset(&g_us, 0, sizeof(g_us));
	memset(&g_pe, 0, sizeof(g_pe));
	g_us.node    = 0;
	g_pe.node    = 1;
	g_pe.central = (C == 1);
	const bool us_central = (C == 0);
	btc_lmp_ops_t ops = {};
	ops.send_lmp        = us_send;
	ops.sync_add        = us_add;
	ops.sync_remove     = us_remove;
	ops.on_sync         = us_outcome;
	ops.on_sync_removed = us_removed;
	uint8_t bd[6];
	br_engine_get_bdaddr(W.n[0].eng, bd);
	btc_lmp_init(&g_us.lmp, &ops, bd, "sim", "0000");
	btc_lmp_set_voice(&g_us.lmp, true);
	btc_lmp_set_peripheral(&g_us.lmp, !us_central);
	btc_lmp_set_voice_radio(&g_us.lmp, W.c3 && us_central);
	g_us.lmp.encrypted = true; /* by start_enc, before this LMP had its link; no voice without it */
	uint8_t air = 2u;
#if SIM_VOICE_AUDIO
	air = a_codec == VOICE_AUDIO_MSBC ? 3u : 2u;
#endif
	g_us.air = air;
	printf("  LMP: our node %d (%s), peer node %d: %s, our request %s\n", g_us.node, us_central ? "central" : "peripheral",
			g_pe.node, g_peer_names[g_peer_case], g_peer_case == PEER_OFFER_T12 ? "none" : air == 3u ? "mSBC" : "CVSD");
	if (g_peer_case == PEER_OFFER_T12) {
		pe_start(air);
	} else {
		CHECK(btc_lmp_sync_open2(&g_us.lmp, BTC_SYNC_EV3 | BTC_SYNC_HV3, air), "our LMP asked for nothing");
		if (g_peer_case == PEER_RACE) {
			pe_start(air);
		}
	}
	for (int round = 0; round < 3; round++) {
		CHECK(run_until(lmp_settled, 4000u), "the negotiation did not end (state %u, peer pdus %u, outcomes %d)",
				g_us.lmp.sync_state, (unsigned)g_pe.pdus_rx, g_us.outcomes);
		if (g_us.status == 0u) {
			break;
		}
		/* refused: our "HFP" goes to CVSD (eSCO, then SCO) after mSBC, as softbr_voice does */
		CHECK(g_us.air == 3u, "the link was refused (0x%02X) and nothing was left to try", g_us.status);
		g_us.air = 2u;
		g_us.codec_fallbacks++;
		g_us.outcomes = 0;
#if SIM_VOICE_AUDIO
		if (a_codec) {
			a_codec = VOICE_AUDIO_CVSD;
		}
#endif
		CHECK(btc_lmp_sync_open2(&g_us.lmp, BTC_SYNC_EV3 | BTC_SYNC_HV3, 2u), "CVSD not asked for");
	}
	CHECK(g_us.status == 0u && g_us.lmp.sync_state == BTC_SYNC_ON && g_pe.on, "no link (0x%02X)", g_us.status);
	br_sco_diag_t d0, d1;
	br_engine_get_sco_diag(W.n[0].eng, &d0);
	br_engine_get_sco_diag(W.n[1].eng, &d1);
	CHECK(d0.on && d1.on && d0.esco == d1.esco && d0.t_slots == d1.t_slots && d0.w_slots == d1.w_slots,
			"the engines differ (on %u/%u, eSCO %u/%u, T %u/%u, W %u/%u)", d0.on, d1.on, d0.esco, d1.esco, d0.t_slots,
			d1.t_slots, d0.w_slots, d1.w_slots);
	CHECK(g_us.link.esco == (d0.esco != 0u) && g_us.link.t_slots == d0.t_slots && g_us.link.w_slots == d0.w_slots,
			"LMP and the engine differ");
	/* what each case has to come to */
	const bool hold = W.c3 && us_central;
	bool want_esco = true;
	uint8_t want_w = hold ? 0u : 2u;
	switch (g_peer_case) {
	case PEER_INSIST_W2:
		want_esco = !hold;
		break;
	case PEER_REFUSE_ESCO:
		want_esco = false;
		break;
	case PEER_RACE:
		want_w = us_central ? (hold ? 0u : 2u) : 0u; /* the central's request */
		break;
	default:
		break;
	}
	/* mSBC asked for against a peer that refuses eSCO: CVSD next (our "HFP"), from either role */
	CHECK(g_peer_case != PEER_REFUSE_ESCO || air != 3u || (g_us.codec_fallbacks == 1 && g_us.link.air_mode == 2u),
			"refuse-esco: mSBC asked for, %d codec fallbacks, air mode %u", g_us.codec_fallbacks, g_us.link.air_mode);
	CHECK((d0.esco != 0u) == want_esco && (!want_esco || d0.w_slots == want_w),
			"%s: came to %s W %u, not %s W %u", g_peer_names[g_peer_case], d0.esco ? "eSCO" : "SCO", d0.w_slots,
			want_esco ? "eSCO" : "SCO", want_w);
	printf("  LMP: %s, T %u W %u, air mode %u; our SCO fallbacks %u, our codec fallbacks %d, peer PDUs %u, "
			"%.2f s\n", d0.esco ? "eSCO EV3" : "SCO HV3", d0.t_slots, d0.w_slots, g_us.link.air_mode,
			g_us.lmp.sync_fallbacks, g_us.codec_fallbacks, (unsigned)g_pe.pdus_rx, (double)W.now / 1e9);
	return !d0.esco ? 1 : d0.w_slots ? 3 : 2;
}

static bool lmp_closed(void)
{
	return g_us.lmp.sync_state == BTC_SYNC_IDLE && !g_pe.on;
}

static void lmp_close(void)
{
	if (btc_lmp_sync_close(&g_us.lmp, 0x13u)) {
		const int64_t t0 = W.now;
		run_until(lmp_closed, 3000u);
		printf("  LMP: removed in %.0f ms (our state %u, peer's link %s)\n", (double)(W.now - t0) / 1e6,
				g_us.lmp.sync_state, g_pe.on ? "on" : "off");
	}
}
#else
static void lmp_rx(node_t *n, const uint8_t *pdu, uint8_t len)
{
	(void)n;
	(void)pdu;
	(void)len;
}
#endif

/* Local change (--afh-change): voice without loss for ms, then the same with six map changes, one every ms / 6. */
static int afh_phase(uint32_t ms)
{
	const uint32_t loss = W.loss_pct;
	W.loss_pct = 0u;
	br_sco_diag_t c0, c1, c2;
	uint32_t l0[NODES], l1[NODES], l2[NODES];
	br_engine_get_sco_diag(W.n[C].eng, &c0);
	for (int k = 0; k < NODES; k++) {
		l0[k] = W.n[k].h.v_lost;
	}
	run_until(NULL, ms);
	br_engine_get_sco_diag(W.n[C].eng, &c1);
	for (int k = 0; k < NODES; k++) {
		l1[k] = W.n[k].h.v_lost;
	}
	static const uint8_t full[10] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x7Fu };
	uint8_t maps[3][10];
	memcpy(maps[0], full, 10u);
	memset(maps[1], 0, 10u);
	memset(maps[2], 0, 10u);
	for (int ch = 0; ch < 79; ch++) {
		if (ch < 20 || ch > 58) {
			maps[1][ch >> 3] = (uint8_t)(maps[1][ch >> 3] | (1u << (ch & 7))); /* a Wi-Fi network on 20..58 */
		}
		if ((ch & 1) == 0) {
			maps[2][ch >> 3] = (uint8_t)(maps[2][ch >> 3] | (1u << (ch & 7))); /* 40 even channels */
		}
	}
	static const int order[6] = { 1, 2, 0, 2, 1, 0 };
	uint32_t txs = 0u, off = 0u;
	for (int i = 0; i < 6; i++) {
		uint8_t afh[13] = { 0x00u, 0x0Bu, 1u };
		memcpy(&afh[3], maps[order[i]], 10u);
		send_vendor(&W.n[C], BR_VS_SET_AFH, afh, sizeof(afh));
		CHECK(W.n[C].h.last_status == 0u, "BR_VS_SET_AFH refused (0x%02X)", W.n[C].h.last_status);
		/* the instant is 200 ms ahead: checked from 210 ms on to the next change */
		g_afh.on   = true;
		g_afh.from = W.now + 210LL * 1000000LL;
		g_afh.to   = W.now + (int64_t)(ms / 6u) * 1000000LL;
		g_afh.txs  = g_afh.off = 0u;
		memcpy(g_afh.map, maps[order[i]], 10u);
		run_until(NULL, ms / 6u);
		txs += g_afh.txs;
		off += g_afh.off;
		g_afh.on = false;
	}
	/* a second map before the first one's instant is refused (Core Spec Vol 2 Part C 4.1) */
	uint8_t afh[13] = { 0x00u, 0x0Bu, 1u };
	memcpy(&afh[3], maps[1], 10u);
	send_vendor(&W.n[C], BR_VS_SET_AFH, afh, sizeof(afh));
	const uint8_t st1 = W.n[C].h.last_status;
	memcpy(&afh[3], maps[0], 10u);
	send_vendor(&W.n[C], BR_VS_SET_AFH, afh, sizeof(afh));
	const uint8_t st2 = W.n[C].h.last_status;
	run_until(NULL, 400u);
	br_engine_get_sco_diag(W.n[C].eng, &c2);
	for (int k = 0; k < NODES; k++) {
		l2[k] = W.n[k].h.v_lost;
	}
	W.loss_pct = loss;
	for (int k = 0; k < NODES; k++) {
		/* instances the central gave to the ACL are not the map's doing: the peer's packet is lost in each (to the
		 * central), the central's only where it did not still send it (to the peripheral: yield_tx) */
		const uint32_t y1 = (c1.yielded - c0.yielded) - (k == C ? 0u : c1.yield_tx - c0.yield_tx);
		const uint32_t y2 = (c2.yielded - c1.yielded) - (k == C ? 0u : c2.yield_tx - c1.yield_tx);
		const int64_t before = (int64_t)(l1[k] - l0[k]) - (int64_t)y1;
		const int64_t during = (int64_t)(l2[k] - l1[k]) - (int64_t)y2;
		printf("  hop map changes, node %d (%s): lost without changes %lld, with six changes %lld (yielded %u, %u; "
				"lost to it %u, %u)\n", k, k == C ? "central" : "peripheral", (long long)before, (long long)during,
				(unsigned)(c1.yielded - c0.yielded), (unsigned)(c2.yielded - c1.yielded), (unsigned)y1, (unsigned)y2);
		CHECK(before >= 0 && during >= 0, "node %d: fewer packets lost (%lld, %lld) than the yields explain", k,
				(long long)before, (long long)during);
		CHECK(during <= before + 1, "node %d: %lld packets lost with the map changes, %lld without", k,
				(long long)during, (long long)before);
	}
	printf("  hop map changes: %u transmissions after the instants, %u off the map; a map before the last one's "
			"instant 0x%02X\n", (unsigned)txs, (unsigned)off, st2);
	CHECK(txs > 1000u && off == 0u, "%u of %u transmissions off the map in force", (unsigned)off, (unsigned)txs);
	CHECK(st1 == 0u && st2 == 0x0Cu, "a second map before the instant: 0x%02X, 0x%02X", st1, st2);
	return 0;
}

/* The end of a call: the peripheral has let go of the voice slots and its answer (LMP_accepted_ext) is on its way, the
 * central knows nothing of it. How long until it gets it. */
static int voice_end(uint32_t rounds)
{
	const uint8_t esco = v_mode >= 2 ? 1u : 0u;
	const uint8_t add[10] = { 0x00u, 0x0Bu, esco, 2u, 6u, 2u, (v_mode == 3 && !W.c3) ? 2u : 0u, 0u, BR_SCO_PKT_BYTES,
		0x55u };
	int64_t sum = 0, most = 0;
	for (uint32_t i = 0; i < rounds; i++) {
		W.n[P].h.voice = false;
		send_vendor(&W.n[P], BR_VS_SCO_REMOVE, add, 2u);
		const int64_t t0 = W.now;
		if (stream(0u, 0u, 1u, 16u, 6000u, "the peripheral's answer after its voice")) {
			return 1;
		}
		const int64_t t = W.now - t0;
		sum += t;
		most = t > most ? t : most;
		W.n[C].h.voice = false;
		send_vendor(&W.n[C], BR_VS_SCO_REMOVE, add, 2u);
		run_until(NULL, 100u + 7u * i);
		for (int k = NODES - 1; k >= 0; k--) {
			node_t *n = &W.n[k];
			send_vendor(n, BR_VS_SCO_ADD, add, 10u);
			CHECK(n->h.last_status == 0u, "BR_VS_SCO_ADD refused on node %d (0x%02X)", k, n->h.last_status);
			voice_on(n);
		}
		run_until(NULL, 700u + 11u * i);
	}
	printf("  voice let go by the peripheral first: its answer comes after %.0f ms, %.0f ms at most (%u rounds)\n",
			(double)sum / 1e6 / rounds, (double)most / 1e6, (unsigned)rounds);
	if (W.p_build_us != 0u) { /* it finds the central's slot by chance, one time in two or so */
		CHECK(sum < 250LL * 1000000LL * rounds, "%.0f ms on average until the central got the answer",
				(double)sum / 1e6 / rounds);
	}
	CHECK(most < (W.p_build_us != 0u ? 1200LL : 400LL) * 1000000LL, "%.0f ms until the central got the answer",
			(double)most / 1e6);
	return 0;
}

static int run_voice(int central, int periph)
{
	C = central;
	P = periph;
	node_t *c = &W.n[C];
	node_t *p = &W.n[P];
	static const char *const names[] = { "", "SCO, HV3", "eSCO, EV3, no window", "eSCO, EV3, 2-slot window" };
	printf("run: voice (%s), node %d central (radio items %u), node %d peripheral (8)\n",
			g_peer_case ? "negotiated" : names[v_mode], C, (unsigned)g_pool, P);
	if (link_up() != 0 || (!g_clear && start_enc() != 0)) {
		return 1;
	}
	if (stream(20u, 300u, 20u, 300u, 5000u, "frames both ways before voice")) {
		return 1;
	}
#if SIM_LMP
	if (g_peer_case) {
		const int m = lmp_negotiate();
		if (m == 0) {
			return 1;
		}
		v_mode = m;
		printf("  negotiated: %s\n", names[v_mode]);
	}
#endif
	for (uint8_t d = 0u; g_voice_late != 0u && d < 6u; d += 2u) {
		const uint8_t esco = v_mode >= 2 ? 1u : 0u;
		const uint8_t add[10] = { 0x00u, 0x0Bu, esco, 2u, 6u, d, 0u, 0u, BR_SCO_PKT_BYTES, 0x55u };
		const uint8_t rem[2]  = { 0x00u, 0x0Bu };
		send_vendor(p, BR_VS_SCO_ADD, add, 10u);
		CHECK(p->h.last_status == 0u, "BR_VS_SCO_ADD refused on the peripheral (0x%02X)", p->h.last_status);
		run_until(NULL, g_voice_late);
		printf("  the peripheral %u ms ahead with voice at offset %u: link %s\n", (unsigned)g_voice_late, d,
				both_conn() ? "up" : "lost");
		CHECK(both_conn(), "the link did not outlive a peripheral with voice at offset %u and an idle central", d);
		send_vendor(p, BR_VS_SCO_REMOVE, rem, 2u);
		run_until(NULL, 50u);
	}
	if (!g_peer_case) {
		/* what LMP would have agreed on: Tsco 6, Dsco 2, initialization 1, LT_ADDR 2 for eSCO */
		const uint8_t esco = v_mode >= 2 ? 1u : 0u;
		uint8_t add[12] = { 0x00u, 0x0Bu, esco, 2u, 6u, 2u, v_mode == 3 ? 2u : 0u, 0u, BR_SCO_PKT_BYTES, 0x55u };
		if (W.c3 && v_mode == 3) {
			/* a central that holds the slot after a reception takes no window (LMP offers none: btc_lmp.cpp) */
			send_vendor(c, BR_VS_SCO_ADD, add, 10u);
			CHECK(c->h.last_status == 0x12u, "BR_VS_SCO_ADD with a window not refused by the C3 central (0x%02X)",
					c->h.last_status);
			add[6] = 0u;
			printf("  a window refused by the C3 central: eSCO without one\n");
		}
		for (int k = 0; k < NODES; k++) {
			node_t *n = &W.n[k];
			add[7] = (k == C && g_acl_second) ? BR_SCO_FLAG_ACL_SECOND : 0u;
			send_vendor(n, BR_VS_SCO_ADD, add, 10u);
			CHECK(n->h.last_status == 0u, "BR_VS_SCO_ADD refused on node %d (0x%02X)", k, n->h.last_status);
			voice_on(n);
		}
	}
	if (voice_phase(3000u, false, "voice alone") || voice_phase(6000u, true, "voice with frames both ways") ||
	    voice_phase(2000u, false, "voice alone again")) {
		print_sco("fail");
		print_diag("fail");
		return 1;
	}
#if SIM_VOICE_AUDIO
	const bool tones = a_codec != 0; /* the tones are looked at whole */
#else
	const bool tones = false;
#endif
	if (!tones && !g_clear && voice_pause()) {
		print_sco("fail");
		return 1;
	}
	if (g_afh_change && afh_phase(6000u)) {
		print_sco("fail");
		return 1;
	}
	print_sco("voice");
	if (g_voice_end != 0u && voice_end(g_voice_end)) {
		print_sco("fail");
		return 1;
	}
	if (g_acl_second || g_afh_change) {
		for (int k = 0; k < NODES; k++) {
			br_sco_diag_t d;
			br_engine_get_sco_diag(W.n[k].eng, &d);
			printf("  ACL next to voice, node %d (%s): first free slot %u (heard %u), second %u (heard %u)\n", k,
					k == C ? "central, pairs" : "peripheral, exchanges", (unsigned)d.acl_first,
					(unsigned)d.acl_heard_first, (unsigned)d.acl_second, (unsigned)d.acl_heard_second);
		}
	}
	if (g_acl_second) {
		/* the test where there is a second free central slot (the C3 central's instances given up whole, or no
		 * window); else declined (at T 6 with a window the ACL would never have room) and the first slot used */
		br_sco_diag_t dc, dp;
		br_engine_get_sco_diag(c->eng, &dc);
		br_engine_get_sco_diag(p->eng, &dp);
		const bool second = W.c3 || dc.w_slots == 0u;
		CHECK(dc.test_acl_second == (second ? 1u : 0u), "--acl-second: the test %s (T %u W %u)",
				dc.test_acl_second ? "on" : "off", dc.t_slots, dc.w_slots);
		const uint32_t used = second ? dc.acl_second : dc.acl_first, other = second ? dc.acl_first : dc.acl_second;
		const uint32_t heard = second ? dp.acl_heard_second : dp.acl_heard_first;
		/* one in the other: the pair that was on its way when the voice link came */
		CHECK(used >= 100u && other <= 1u, "--acl-second: the central's pairs in the %s free slot %u, in the %s %u",
				second ? "second" : "first", (unsigned)used, second ? "first" : "second", (unsigned)other);
		CHECK((double)heard >= 0.9 * (double)used, "--acl-second: the peripheral heard %u of the central's %u pairs",
				(unsigned)heard, (unsigned)used);
	}
#if SIM_VOICE_AUDIO
	if (a_codec) {
		for (int k = 0; k < NODES; k++) {
			const v_audio_t *a  = &g_va[k];
			const double     fs = voice_audio_rate(&a->rx);
			const size_t     skip = (size_t)(fs / 5.0); /* the first 200 ms: the link starting */
			double amp = 0.0;
			const double snr = a->n > skip + 1000u ? a_snr(&a->pcm[skip], a->n - skip, a_freq(1 - k), fs, &amp) : 0.0;
			printf("  audio to node %d (%s) from node %d: %s, %.0f Hz at -12 dBFS, %.1f s: SNR %.1f dB, level %.0f of "
					"%.0f; packets %u, lost or bad %u; frames ok %u, lost %u, bad %u; %.2f %% concealed\n", k,
					k == C ? "central" : "peripheral", 1 - k, a_codec == VOICE_AUDIO_MSBC ? "mSBC" : "CVSD",
					a_freq(1 - k), (double)a->n / fs, snr, amp, A_LEVEL, (unsigned)a->rx.pkts_rx,
					(unsigned)a->rx.pkts_lost, (unsigned)a->rx.frames_ok, (unsigned)a->rx.frames_lost,
					(unsigned)a->rx.frames_bad, a->n ? 100.0 * (double)a->rx.samples_concealed / (double)a->n : 0.0);
			/* CVSD alone gives about 35 dB (an HV3 plays the simulator's bit errors), mSBC 55 to 75; a tone through
			 * the concealment of a fifth of the frames (5 % loss each way, no window) still gives 20 dB, of a third
			 * (the same with a C3 central's instances given to the ACL) 18 */
			const double share = a->n ? (double)a->rx.samples_concealed / (double)a->n : 1.0;
			const double floor = share > 0.30 ? 18.0 : share > 0.01 ? 20.0 : a_codec == VOICE_AUDIO_MSBC ? 45.0 : 28.0;
			CHECK(snr >= floor, "audio to node %d: SNR %.1f dB, below %.0f dB", k, snr, floor);
			CHECK(amp > 0.85 * A_LEVEL && amp < 1.15 * A_LEVEL, "audio to node %d: level %.0f", k, amp);
		}
	}
#endif
	if (v_mode == 3 && g_pool >= 6u && !W.c3) {
		br_sco_diag_t dc, dp;
		br_engine_get_sco_diag(c->eng, &dc);
		br_engine_get_sco_diag(p->eng, &dp);
		CHECK(dc.tx_retx > 0u && dp.tx_retx > 0u, "no retransmission in the window (%u, %u)", (unsigned)dc.tx_retx,
				(unsigned)dp.tx_retx);
		CHECK(dc.rx_window > 0u && dp.rx_window > 0u, "nothing recovered in the window (%u, %u)",
				(unsigned)dc.rx_window, (unsigned)dp.rx_window);
	}
#if SIM_LMP
	if (g_peer_case) {
		lmp_close();
		CHECK(g_us.lmp.sync_state == BTC_SYNC_IDLE && !g_pe.on && g_us.removed == 1, "the link not removed by LMP");
	}
#endif
	const uint8_t rem[2] = { 0x00u, 0x0Bu };
	for (int k = 0; k < NODES; k++) {
		W.n[k].h.voice = false;
		send_vendor(&W.n[k], BR_VS_SCO_REMOVE, rem, 2u);
	}
	const uint8_t three = 3u;
	send_vendor(c, BR_VS_SET_TX_SLOTS, &three, 1u);
	if (stream(40u, 600u, 40u, 600u, 8000u, "frames both ways after voice, 3-slot")) {
		return 1;
	}
	print_diag("voice");
	c->deaf = true;
	CHECK(run_until(p_disc, 8000u), "no supervision timeout on the peripheral");
	const uint8_t disc[] = { 0x01u, 0x06u, 0x04u, 0x03u, 0x00u, 0x0Bu, 0x13u };
	send_h4(c, disc, sizeof(disc));
	c->deaf = false;
	return 0;
}

static void node_init(node_t *n, int id, const uint8_t seed[6], int64_t off_us, int32_t drift_ppb)
{
	memset(n, 0, sizeof(*n));
	n->id        = id;
	n->off_us    = off_us;
	n->drift_ppb = drift_ppb;
	n->pool      = g_pool;
	br_platform_ops_t ops = {
		.ctx               = n,
		.schedule_tx       = op_tx,
		.schedule_rx       = op_rx,
		.schedule_tx_rx    = op_tx_rx,
		.schedule_rx_reply = (W.no_reply && id == 1) ? NULL : op_rx_reply,
		.cancel_all        = op_cancel,
		.radio_caps        = op_caps,
		.hci_to_host       = host_event,
		.now_us            = op_now,
		.random            = op_random,
		.timer_start       = op_tstart,
		.timer_stop        = op_tstop,
	};
	n->eng = br_engine_init(n->mem, sizeof(n->mem), &ops, seed);
}

static void reset_hosts(void);

static bool x_gone(void) { return W.n[C].h.disconn && W.n[P].h.disconn; }

/* Local change: a host that ends the link says so on the air (LMP_detach, Core Spec Vol 2 Part C 4.1.2): the other side
 * hears its reason at once, in either role, instead of finding out from its supervision timeout (first seen between two
 * boards, 2026-12-23). A side that has gone deaf does not hold the disconnection up. */
static int run_detach(int central, int periph)
{
	static const uint8_t off[] = { 0x01u, 0x06u, 0x04u, 0x03u, 0x00u, 0x0Bu, 0x13u };
	C = central;
	P = periph;
	printf("run: node %d central, node %d peripheral, the link ended by either side\n", C, P);
	for (int k = 0; k < 3; k++) {
		reset_hosts();
		run_until(NULL, 100u);
		if (link_up() != 0) {
			return 1;
		}
		node_t *by = &W.n[(k == 1) ? P : C];    /* the side whose host disconnects */
		node_t *of = &W.n[(k == 1) ? C : P];
		run_until(NULL, 200u);
		of->deaf = (k == 2);
		const int64_t t0 = W.now;
		send_h4(by, off, sizeof(off));
		CHECK(by->h.last_status == 0u, "HCI_Disconnect refused (0x%02X)", by->h.last_status);
		if (k == 2) {
			run_until(NULL, 400u);
			CHECK(by->h.disconn, "HCI_Disconnect of a link whose other side is gone did not end in 0.4 s");
			CHECK(by->h.disc_reason == 0x16u, "own disconnection: reason 0x%02X", by->h.disc_reason);
			of->deaf = false;
			CHECK(run_until(x_gone, 8000u), "the deaf side kept its link");
			printf("  HCI_Disconnect, the other side gone          ok\n");
			continue;
		}
		CHECK(run_until(x_gone, 400u), "the %s's disconnection was not heard in 0.4 s (own end %u, the other's %u)",
				k == 1 ? "peripheral" : "central", by->h.disconn, of->h.disconn);
		CHECK(by->h.disc_reason == 0x16u && of->h.disc_reason == 0x13u, "reasons 0x%02X and 0x%02X, not 0x16 and 0x13",
				by->h.disc_reason, of->h.disc_reason);
		printf("  HCI_Disconnect by the %-22s ok    both ends within %.0f ms\n", k == 1 ? "peripheral" : "central",
				(double)(W.now - t0) / 1e6);
	}
	return 0;
}

/* --no-report PCT (local change): frames and LMP PDUs both ways while the peripheral's radio loses reports of exchanges that
 * its interrupt has answered: what it acknowledged has to be taken, and what it sent keeps its SEQN, so that nothing is
 * missing and nothing comes twice. `calls`: a call's slots are taken off and added again in that moment, which gives up
 * what is queued (br_sco_add); with 1-slot packets, as a longer one that a call leaves no room for may come twice
 * (flush_if_too_long). */
static int run_reports(int central, int periph, uint32_t percent, uint32_t s, bool calls)
{
	C = central;
	P = periph;
	const uint8_t three = 3u, slots = calls ? 1u : 3u;
	W.no_report = 0u;
	reset_hosts();
	run_until(NULL, 100u);
	if (link_up() != 0) {
		return 1;
	}
	send_vendor(&W.n[C], BR_VS_SET_TX_SLOTS, &three, 1u);
	send_vendor(&W.n[C], BR_VS_SET_RX_SLOTS, &three, 1u);
	send_vendor(&W.n[P], BR_VS_SET_TX_SLOTS, &three, 1u);
	if (start_enc()) {
		return 1;
	}
	send_vendor(&W.n[C], BR_VS_SET_TX_SLOTS, &slots, 1u);
	send_vendor(&W.n[P], BR_VS_SET_TX_SLOTS, &slots, 1u);
	W.no_report  = percent;
	W.no_reports = 0u;
	uint32_t sent[NODES] = { 0u, 0u }, lmps[NODES] = { 0u, 0u }, first[NODES], got[NODES];
	for (int k = 0; k < NODES; k++) {
		first[k] = W.n[k].h.sdu_rx;
		W.n[k].h.lmp_cnt = W.n[k].h.lmp_bad = 0u;
	}
	const int64_t end = W.now + (int64_t)s * 1000000000LL;
	int64_t next = W.now, voice = W.now;
	uint32_t again = 0u;
	const uint8_t rem[2] = { 0x00u, 0x0Bu }, add[10] = { 0x00u, 0x0Bu, 1u, 3u, 6u, 2u, 0u, 0u, 30u, 0x55u };
	while (W.now < end && step()) {
		const br_xchg_t *x = &W.n[P].eng->sl.x;
		if (calls && W.now >= voice && x->armed && x->picked && x->res.crc_ok) {
			voice = W.now + (int64_t)(rnd() % 400000u) * NS;
			for (int k = 0; k < NODES; k++) {
				send_vendor(&W.n[k], BR_VS_SCO_REMOVE, rem, 2u);
				again += k == P && br_sco_busy(W.n[k].eng) ? 1u : 0u;
				send_vendor(&W.n[k], BR_VS_SCO_ADD, add, 10u);
				CHECK(W.n[k].h.last_status == 0u, "BR_VS_SCO_ADD refused (0x%02X)", W.n[k].h.last_status);
			}
		}
		if (W.now < next) {
			continue;
		}
		next = W.now + (int64_t)(rnd() % 30000u) * NS;
		const int k = (int)(rnd() & 1u);
		if (rnd() % 3u == 0u) {
			const uint8_t q[2] = { 1u << 1, (uint8_t)lmps[k] };
			send_lmp(&W.n[k], q, 2u);
			lmps[k]++;
		} else if (send_sdu(&W.n[k], (uint16_t)(20u + rnd() % 300u))) {
			sent[k]++;
		}
	}
	W.no_report = 0u;
	for (int k = 0; k < NODES && calls; k++) {
		send_vendor(&W.n[k], BR_VS_SCO_REMOVE, rem, 2u);
	}
	run_until(sniff_quiet, 5000u);
	printf("  reports lost: %u, voice added again %u times; ", (unsigned)W.no_reports, (unsigned)again);
	for (int k = 0; k < NODES; k++) {
		got[k] = W.n[1 - k].h.sdu_rx - first[1 - k];
		printf("%s sent %u frames, %u came, and %u PDUs, %u came\n", k == C ? "central" : "  peripheral", (unsigned)sent[k],
				(unsigned)got[k], (unsigned)lmps[k], (unsigned)W.n[1 - k].h.lmp_cnt);
	}
	CHECK(W.no_reports > 20u && (!calls || again > 20u), "too few lost reports");
	for (int k = 0; k < NODES; k++) {
		CHECK(got[k] == sent[k] && W.n[1 - k].h.sdu_bad == 0u, "lost reports: node %d: frames missing, twice or wrong", k);
		CHECK(W.n[1 - k].h.lmp_cnt == lmps[k] && W.n[1 - k].h.lmp_bad == 0u, "lost reports: node %d: LMP missing or twice", k);
	}
	print_diag("lost reports");
	static const uint8_t off[] = { 0x01u, 0x06u, 0x04u, 0x03u, 0x00u, 0x0Bu, 0x13u };
	send_h4(&W.n[C], off, sizeof(off));
	CHECK(run_until(x_gone, 1000u), "the link did not end");
	return 0;
}

/* Local change: a device that knows no key. As the central it sends LMP_start_encryption_req, as the peripheral the
 * LMP_accepted for ours, and goes on in clear: the engine never reports the link encrypted. */
static int run_impostor(int central, int periph)
{
	C = central;
	P = periph;
	printf("run: node %d central, node %d peripheral, one of them without the key\n", C, P);
	for (int k = 0; k < 2; k++) {
		reset_hosts();
		run_until(NULL, 100u);
		if (link_up() != 0) {
			return 1;
		}
		node_t *bad = &W.n[k ? P : C];
		node_t *us  = &W.n[k ? C : P];
		if (k == 0) {
			/* an L2CAP length that wraps in 16 bits: nothing of it reaches the host */
			const uint8_t wrap[13] = { 0x02u, 0x0Bu, 0x20u, 8u, 0u, 0xFFu, 0xFFu, 1u, 0u, 1u, 2u, 3u, 4u };
			send_h4(bad, wrap, sizeof(wrap));
			run_until(NULL, 100u);
			CHECK(us->h.sdu_bad == 0u, "a frame said to have 65535 bytes came through");
			us->h.answer_enc = true;
			/* and more in clear at once, with our host faster or slower: also in the slot our engine had ready, for a
			 * clear packet, when encryption was turned on */
			for (uint32_t w = 0; w < 48u; w++) {
				us->h.enc_wait_us = w * 625u;
				const uint8_t start[17] = { (uint8_t)(17u << 1), 1u, 2u, 3u };
				send_lmp(bad, start, sizeof(start));
				for (int i = 0; i < 4; i++) {
					const uint8_t next[1] = { (uint8_t)(35u << 1) };
					send_lmp(bad, next, 1u);
				}
				run_until(NULL, 80u);
				CHECK(!us->h.enc_on, "in clear, %u us before encryption: the link is reported encrypted", w * 625u);
				const uint8_t off[19] = { 0x00u, 0x0Bu, 0u };
				send_vendor(us, BR_VS_SLAVE_ENC, off, sizeof(off));
				run_until(NULL, 20u);
			}
			us->h.enc_wait_us = 0u;
			const uint8_t start[17] = { (uint8_t)(17u << 1), 1u, 2u, 3u };
			send_lmp(bad, start, sizeof(start));
		} else {
			const uint8_t se[34] = { 0x00u, 0x0Bu, 1u, 2u, 3u };
			send_vendor(us, BR_VS_START_ENC, se, sizeof(se));
		}
		run_until(NULL, 100u);
		for (int i = 0; i < 50; i++) {
			const uint8_t clear[2] = { (uint8_t)((k ? 3u : 35u) << 1), 17u };
			send_lmp(bad, clear, k ? 2u : 1u);
			run_until(NULL, 40u);
			CHECK(!us->h.enc_on, "a %s without the key: the link is reported encrypted", k ? "peripheral" : "central");
		}
		printf("  a %-10s without the key                 ok    not encrypted\n", k ? "peripheral" : "central");
	}
	reset_hosts();
	run_until(NULL, 100u);
	return 0;
}

static void reset_hosts(void)
{
	for (int k = 0; k < NODES; k++) {
		node_t *n = &W.n[k];
		memset(&n->h, 0, sizeof(n->h));
		n->sent_seq = 0u;
		n->sdu_sent = 0u;
		const uint8_t rst[] = { 0x01u, 0x03u, 0x0Cu, 0x00u };
		send_h4(n, rst, sizeof(rst));
		op_cancel(n);
		n->timer_on = false;
	}
	memset(W.d, 0, sizeof(W.d));
}

/* Local change: --sniff */
static uint32_t g_sniff[3];
static uint32_t g_sniff_n;
static bool sniff_changed(void) { return W.n[C].h.sniffs >= g_sniff_n && W.n[P].h.sniffs >= g_sniff_n; }
/* nothing left that waits for an acknowledgement, on either side */
static bool sniff_quiet(void)
{
	for (int k = 0; k < NODES; k++) {
		const br_engine_t *e = W.n[k].eng;
		if (e->lmp_count != 0u || e->arq_waiting_ack || e->acl_count != 0u || e->sniff.due) {
			return false;
		}
	}
	return true;
}

/* What the hosts do on a new link: 20 s of supervision, the default of the specification. With the 5 s of a new link an
 * interval of 840 ms ends after six lost meetings in a row. */
static void sniff_host(void)
{
	static const uint8_t lsto[2] = { 0x00u, 0x7Du }; /* slots */
	for (int k = 0; k < NODES; k++) {
		W.n[k].h.sniff = true;
		send_vendor(&W.n[k], BR_VS_SET_LSTO, lsto, sizeof(lsto));
	}
}

static int sniff_enter(node_t *by, uint16_t d, uint32_t ms)
{
	g_sniff_n = W.n[C].h.sniffs + 1u;
	const uint8_t s[13] = { 0x00u, 0x0Bu, BR_SNIFF_ASK, by->h.periph ? 1u : 0u, 0u, (uint8_t)d, (uint8_t)(d >> 8),
	                        (uint8_t)g_sniff[0], (uint8_t)(g_sniff[0] >> 8), (uint8_t)g_sniff[1], 0u,
	                        (uint8_t)g_sniff[2], 0u };
	g_sn.d = d;
	send_vendor(by, BR_VS_SNIFF, s, sizeof(s));
	CHECK(by->h.last_status == 0u, "BR_VS_SNIFF refused (0x%02X)", by->h.last_status);
	CHECK(run_until(sniff_changed, ms) && run_until(sniff_quiet, ms), "no Sniff mode in %u ms", ms);
	CHECK(W.n[C].eng->sniff.mode == SNIFF_ON && W.n[P].eng->sniff.mode == SNIFF_ON, "modes %u and %u",
			W.n[C].eng->sniff.mode, W.n[P].eng->sniff.mode);
	const uint8_t flags = (by == &W.n[C] ? &W.n[P] : &W.n[C])->h.sniff_flags;
	const bool    top   = (W.n[C].eng->clk_ref & 0x08000000u) != 0u;
	CHECK((W.n[C].eng->clk_ref & 0x07FFFFFFu) < 0x8000u || ((flags & 2u) != 0u) == top,
			"initialization %u with CLK27 %u", (unsigned)(flags >> 1), top); /* it may have turned over meanwhile */
	g_sn.on = true;
	return 0;
}

/* The central asks, and the answer takes 20 intervals: "poll the Peripheral at least once in the sniff attempt transmit
 * slots starting at each sniff anchor point" */
static int sniff_transition(node_t *c, uint16_t d)
{
	const uint8_t s[13] = { 0x00u, 0x0Bu, BR_SNIFF_TRANSITION, 0u, 0u, (uint8_t)d, (uint8_t)(d >> 8),
	                        (uint8_t)g_sniff[0], (uint8_t)(g_sniff[0] >> 8), (uint8_t)g_sniff[1], 0u,
	                        (uint8_t)g_sniff[2], 0u };
	g_sn.d = d;
	send_vendor(c, BR_VS_SNIFF, s, sizeof(s));
	CHECK(c->h.last_status == 0u, "BR_VS_SNIFF refused (0x%02X)", c->h.last_status);
	run_until(NULL, 2u * g_sniff[0]); /* over two intervals */
	g_sn.trans = true;
	const uint32_t w0 = g_sn.windows, l0 = g_sn.late;
	run_until(NULL, (20u * g_sniff[0] * 5u + 7u) / 8u);
	const uint32_t idle = g_sn.windows - w0;
	if (stream(40u, 300u, 40u, 300u, 20000u, "in Sniff Transition mode, both ways") != 0) {
		return 1;
	}
	g_sn.trans = false;
	printf("  Sniff Transition mode: %u of %u anchor points with a packet\n", (unsigned)(g_sn.windows - w0 - (g_sn.late - l0)),
			(unsigned)(g_sn.windows - w0));
	CHECK(g_sn.late == l0 && idle >= 19u, "%u anchor points in Sniff Transition mode, %u without a packet",
			(unsigned)(g_sn.windows - w0), (unsigned)(g_sn.late - l0));
	const uint8_t off[13] = { 0x00u, 0x0Bu, BR_SNIFF_ACTIVE };
	send_vendor(c, BR_VS_SNIFF, off, sizeof(off));
	return 0;
}

static int sniff_leave(node_t *by, uint32_t ms)
{
	g_sniff_n = W.n[C].h.sniffs + 1u;
	g_sn.on   = false;
	if (!by->h.periph) {
		const uint8_t s[13] = { 0x00u, 0x0Bu, BR_SNIFF_TRANSITION };
		send_vendor(by, BR_VS_SNIFF, s, sizeof(s));
	}
	const uint8_t un[1] = { (uint8_t)((24u << 1) | (by->h.periph ? 1u : 0u)) };
	send_lmp(by, un, 1u);
	const int64_t t0 = W.now;
	CHECK(run_until(sniff_changed, ms) && run_until(sniff_quiet, ms), "still in Sniff mode after %u ms", ms);
	CHECK(W.n[C].eng->sniff.mode == SNIFF_OFF && W.n[P].eng->sniff.mode == SNIFF_OFF, "modes %u and %u",
			W.n[C].eng->sniff.mode, W.n[P].eng->sniff.mode);
	printf("  LMP_unsniff_req by the %-10s            ok    %.0f ms\n", by->h.periph ? "peripheral" : "central",
			(double)(W.now - t0) / 1e6);
	return 0;
}

static int run_sniff(int central, int periph)
{
	C = central;
	P = periph;
	const uint32_t t_ms = g_sniff[0] * 5u / 8u; /* one interval */
	const uint32_t tries = 1u + W.loss_pct / 5u; /* meetings that an exchange may take */
	printf("run: node %d central, node %d peripheral, Sniff mode: T %u, attempt %u, timeout %u slots\n", C, P,
			(unsigned)g_sniff[0], (unsigned)g_sniff[1], (unsigned)g_sniff[2]);
	reset_hosts();
	run_until(NULL, 100u);
	if (link_up() != 0) {
		return 1;
	}
	node_t *c = &W.n[C], *p = &W.n[P];
	sniff_host();
	memset(&g_sn, 0, sizeof(g_sn));
	g_sn.t = g_sniff[0], g_sn.a = g_sniff[1], g_sn.o = g_sniff[2];
	if ((c->eng->clk_ref & 0x08000000u) == 0u && sniff_transition(c, (uint16_t)((g_sniff[0] / 4u) * 2u)) != 0) {
		return 1; /* with initialization 1 */
	}
	for (int k = 0; k < 4; k++) {
		node_t *by = (k & 1) ? p : c;
		if (sniff_enter(by, (uint16_t)((rnd() % (g_sniff[0] / 2u)) * 2u), 6u * t_ms * tries + 500u) != 0) {
			return 1;
		}
		br_slave_diag_t d0, d1;
		br_engine_get_slave_diag(p->eng, &d0);
		const uint32_t s0 = g_sn.sent, w0 = g_sn.windows, m0 = g_sn.met, idle = 40u * t_ms;
		run_until(p_disc, idle);
		br_engine_get_slave_diag(p->eng, &d1);
		const uint32_t sent = g_sn.sent - s0, wins = g_sn.windows - w0;
		printf("  asked by the %-10s, idle for %5.1f s    %u meetings, %u packets of the central, %u of %u windows heard\n",
				(k & 1) ? "peripheral" : "central", (double)idle / 1e3, (unsigned)wins, (unsigned)sent,
				(unsigned)(d1.heard - d0.heard), (unsigned)(d1.exchanges - d0.exchanges));
		CHECK(!p->h.disconn && !c->h.disconn, "the link ended");
		CHECK(wins >= (g_sniff[0] < 40u ? 35u : 38u) && wins <= 41u, "%u meetings in 40 intervals", (unsigned)wins);
		CHECK(sent <= wins * (W.loss_pct == 0u ? 1u : 3u) + 2u, "%u packets for %u meetings", (unsigned)sent, (unsigned)wins);
		CHECK(g_sniff[1] < 4u || g_sniff[0] < 100u || W.p_lead_us != 0u || (g_sn.met - m0) * 100u >= wins * 95u,
				"%u of %u windows with an answer", (unsigned)(g_sn.met - m0), (unsigned)wins);
		/* (one meeting more than counted: the time can begin or end within one) */
		CHECK(W.loss_pct > 0u || d1.exchanges - d0.exchanges <= (wins + 1u) * g_sniff[1] + 2u + g_sniff[2],
				"the peripheral listened %u times", (unsigned)(d1.exchanges - d0.exchanges));
		if (k < 2) { /* five meetings in a row lost, up to 4.2 s: found again, with clocks 250 ppm apart as well */
			p->deaf = true;
			run_until(NULL, 5u * t_ms);
			p->deaf = false;
			run_until(NULL, 2u * t_ms);
			const uint32_t m1 = g_sn.met, w1 = g_sn.windows;
			run_until(NULL, 10u * t_ms);
			CHECK((g_sn.met - m1) * 2u >= g_sn.windows - w1 && g_sn.windows - w1 >= 8u,
					"after five lost meetings %u of %u windows with an answer", (unsigned)(g_sn.met - m1),
					(unsigned)(g_sn.windows - w1));
		}
		/* with a timeout of 0 a packet of 27 bytes at a time, one per interval; with 8 slots one goes after the other */
		const uint32_t most = (g_sniff[2] >= 8u && W.loss_pct <= 1u) ? 6u * t_ms + 100u : 100u * t_ms * tries + 500u;
		if (stream(6u, 300u, 0u, 0u, most, "in Sniff mode, central -> peripheral") ||
		    stream(0u, 0u, 6u, 300u, most, "in Sniff mode, peripheral -> central") ||
		    stream(6u, 200u, 6u, 200u, most, "in Sniff mode, both ways")) {
			print_diag("sniff");
			return 1;
		}
		/* 3-slot packets one after the other also with a timeout of four slots, which counts from their last slot */
		if (g_sniff[2] >= 4u && W.loss_pct == 0u) {
			static const uint8_t three = 3u, one = 1u;
			send_vendor(c, BR_VS_SET_TX_SLOTS, &three, 1u);
			if (stream(12u, 170u, 0u, 0u, 4u * t_ms + 100u, "in Sniff mode, 12 long packets")) {
				return 1;
			}
			send_vendor(c, BR_VS_SET_TX_SLOTS, &one, 1u);
		}
#if SOFTBR_WITH_ROLE_SWITCH
		{
			const uint8_t rs[8] = { 0x00u, 0x0Bu, 0x00u, 0x10u, 0x00u, 0x00u, 0x00u, 0x00u };
			const uint32_t r0 = by->h.role_evt;
			send_vendor(by, BR_VS_ROLE_SWITCH, rs, sizeof(rs));
			CHECK(by->h.last_status == 0x0Cu && by->eng->rs.phase == RS_NONE && by->h.role_evt == r0 + 1u,
					"a role switch in Sniff mode: 0x%02X", by->h.last_status);
		}
#endif
		if (k < 2) {
			uint8_t afh[13] = { 0x00u, 0x0Bu, 1u };
			for (int ch = k; ch < 79; ch += 2) {
				afh[3 + ch / 8] = (uint8_t)(afh[3 + ch / 8] | (1u << (ch % 8)));
			}
			send_vendor(c, BR_VS_SET_AFH, afh, sizeof(afh));
			CHECK(c->h.last_status == 0u, "BR_VS_SET_AFH refused (0x%02X)", c->h.last_status);
			run_until(NULL, 7u * t_ms + 300u);
			if (stream(6u, 200u, 6u, 200u, most, "... after a new hop map")) {
				return 1;
			}
		}
		CHECK(g_sn.bad == 0u, "%u packets of the central when the peripheral did not listen", (unsigned)g_sn.bad);
		if (k < 2) {
			if (sniff_leave(by, 6u * t_ms * tries + 500u) != 0 ||
			    stream(40u, 300u, 40u, 300u, 8000u, "Active mode again, both ways")) {
				return 1;
			}
			continue;
		}
		static const uint8_t off[] = { 0x01u, 0x06u, 0x04u, 0x03u, 0x00u, 0x0Bu, 0x13u };
		const int64_t t0 = W.now;
		g_sn.on = false;
		send_h4(by, off, sizeof(off));
		/* four meetings, then it is over without an acknowledgement: at a loss of 10 % in 1 of 200 cases, and the other
		 * side finds out by its supervision timeout */
		CHECK(run_until(x_gone, 6u * t_ms * tries + 400u + (W.loss_pct >= 10u ? 21000u : 0u)), "ended by the %s in Sniff mode: not heard", by == p ? "peripheral" : "central");
		CHECK(by->h.disc_reason == 0x16u, "own disconnection: reason 0x%02X", by->h.disc_reason);
		printf("  HCI_Disconnect in Sniff mode, by the %-10s ok %.0f ms\n", by == p ? "peripheral" : "central",
				(double)(W.now - t0) / 1e6);
		reset_hosts();
		run_until(NULL, 100u);
		if (k == 2) {
			if (link_up() != 0) {
				return 1;
			}
			sniff_host();
		}
	}
	printf("  packets of the central in Sniff mode: %u, all in slots that are listened in; %u of %u windows not begun in"
	       " their first slot\n", (unsigned)g_sn.sent, (unsigned)g_sn.late, (unsigned)g_sn.windows);
	/* with windows as long as the interval a pair may lie across the anchor point */
	CHECK(g_sn.late * 20u <= g_sn.windows || (g_sniff[1] + g_sniff[2]) * 4u >= g_sniff[0], "too many windows begun late");
	memset(&g_sn, 0, sizeof(g_sn));
	return 0;
}

int main(int argc, char **argv)
{
	uint32_t seed = 0x2545F491u, stream_n = 400u, search_n = 0u;
	int64_t clock_start = 1000000;
	uint32_t clk = 0u;
	int32_t drift = 20;
	uint32_t foreign_seed = 0u;
	bool do_switch = false;
	uint32_t no_report = 0u;
	W.loss_pct   = 1u;
	W.turn_us    = 0u;
	W.lead_us    = 192u;
	W.latency_us = 50u;
	W.early_us   = 80u;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--loss") && i + 1 < argc) {
			W.loss_pct = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--c6")) {
			W.c6 = true;
		} else if (!strcmp(argv[i], "--c3")) {
			W.c3 = true;
		} else if (!strcmp(argv[i], "--foreign") && i + 1 < argc) {
			W.foreign = true;
			foreign_seed = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--turn") && i + 1 < argc) {
			W.turn_us = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--drift") && i + 1 < argc) {
			drift = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--aes")) {
			g_aes = true; /* local change: AES-CCM (Secure Connections) where the runs encrypt */
		} else if (!strcmp(argv[i], "--no-report") && i + 1 < argc) {
			no_report = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--paced") && i + 1 < argc) {
			g_paced = (uint32_t)atoi(argv[++i]);
			const char *x = strchr(argv[i], 'x');
			g_paced_len = x ? (uint32_t)atoi(x + 1) : g_paced_len;
		} else if (!strcmp(argv[i], "--back") && i + 1 < argc) {
			g_back_len = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--stream") && i + 1 < argc) {
			stream_n = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--seed") && i + 1 < argc) {
			seed = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--clk") && i + 1 < argc) {
			clk = (uint32_t)strtoul(argv[++i], NULL, 0) & 0x0FFFFFFCu;
		} else if (!strcmp(argv[i], "--clock-start") && i + 1 < argc) {
			clock_start = (int64_t)strtoull(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--quiet")) {
			W.quiet = true;
		} else if (!strcmp(argv[i], "--switch")) {
			do_switch = true;
		} else if (!strcmp(argv[i], "--voice") && i + 1 < argc) {
			++i;
			v_mode = !strcmp(argv[i], "sco") ? 1 : !strcmp(argv[i], "esco") ? 2 : !strcmp(argv[i], "esco-w") ? 3 : 0;
			if (v_mode == 0) {
				fprintf(stderr, "--voice sco | esco | esco-w\n");
				return 2;
			}
		} else if (!strcmp(argv[i], "--p-lead") && i + 1 < argc) {
			W.p_lead_us = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--c-lead") && i + 1 < argc) {
			W.c_lead_us = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--pair-lead") && i + 1 < argc) {
			W.pair_lead_us = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--c3-periph")) {
			/* the C3 peripheral listens every second central slot at best (872 us of lead, its answers built first:
			 * 1300 us from an empty window's report); the C6 central with work to do sends every second slot */
			W.c3p       = true;
			W.p_lead_us = 1300u;
			W.c_lead_us = 1000u;
			W.idle_ms   = 8000u;
		} else if (!strcmp(argv[i], "--p-window") && i + 1 < argc) {
			W.p_win_us = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--p-null") && i + 1 < argc) {
			W.p_null_us = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--p-slow") && i + 1 < argc) {
			W.p_slow_us = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--p-gap") && i + 1 < argc) {
			W.p_gap_us = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--p-build") && i + 1 < argc) {
			W.p_build_us = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--idle") && i + 1 < argc) {
			W.idle_ms = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--pool") && i + 1 < argc) {
			g_pool = (uint8_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--search") && i + 1 < argc) {
			search_n = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--sniff") && i + 3 < argc) {
			g_sniff[0] = (uint32_t)atoi(argv[++i]);
			g_sniff[1] = (uint32_t)atoi(argv[++i]);
			g_sniff[2] = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--clear")) {
			g_clear = true;
		} else if (!strcmp(argv[i], "--acl-second")) {
			g_acl_second = true;
		} else if (!strcmp(argv[i], "--afh-change")) {
			g_afh_change = true;
		} else if (!strcmp(argv[i], "--voice-end") && i + 1 < argc) {
			g_voice_end = (uint32_t)atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--voice-late") && i + 1 < argc) {
			g_voice_late = (uint32_t)atoi(argv[++i]);
#if SIM_LMP
		} else if (!strcmp(argv[i], "--lmp-peer") && i + 1 < argc) {
			++i;
			for (int c = 1; c <= PEER_RACE; c++) {
				if (!strcmp(argv[i], g_peer_names[c])) {
					g_peer_case = c;
				}
			}
			if (g_peer_case == PEER_NONE) {
				fprintf(stderr, "--lmp-peer insist-w2 | offer-t12 | refuse-esco | race\n");
				return 2;
			}
#endif
#if SIM_VOICE_AUDIO
		} else if (!strcmp(argv[i], "--audio") && i + 1 < argc) {
			++i;
			a_codec = !strcmp(argv[i], "cvsd") ? VOICE_AUDIO_CVSD : !strcmp(argv[i], "msbc") ? VOICE_AUDIO_MSBC : 0;
			if (a_codec == 0) {
				fprintf(stderr, "--audio cvsd | msbc\n");
				return 2;
			}
#endif
		} else if (!strcmp(argv[i], "--switch-no-reply")) {
			do_switch  = true; /* local change: case (f) only, the central without a peripheral role */
			W.no_reply = true;
		} else {
			fprintf(stderr, "usage: %s [--loss PCT] [--turn US] [--drift PPM] [--stream N] [--seed S] [--clock-start US] [--quiet]\n",
					argv[0]);
			return 2;
		}
	}
#if SIM_VOICE_AUDIO
	if (a_codec == VOICE_AUDIO_MSBC && v_mode == 1) {
		fprintf(stderr, "--audio msbc needs eSCO (transparent data with a CRC)\n");
		return 2;
	}
#endif
	W.prng = seed ? seed : 1u;
	uint32_t foreign_lap[2] = { 0u, 0u };
	if (W.foreign) {
		/* local change: random LAPs that are not ours and that br_pick_offsets finds a 3-slot offset in */
		uint32_t fx = foreign_seed ? foreign_seed : 1u;
		for (int k = 0; k < 2; k++) {
			br_offsets_t of;
			do {
				fx = fx * 1664525u + 1013904223u;
				foreign_lap[k] = (fx >> 8) & 0xFFFFFFu;
				br_pick_offsets_for(br_syncword_from_lap(foreign_lap[k]), g_aes ? 203u : 197u, &of);
			/* both nodes are our engines: as the central each receives with its own access code at offset 0, which
			 * needs a length byte there of at least a 1-slot packet (a phone's radio does not) */
			} while (!of.has_long || br_lap_takes_3slot(foreign_lap[k]) || (foreign_lap[k] & 0xFFFFC0u) == 0x9E8B00u ||
			         br_offset_len(br_syncword_from_lap(foreign_lap[k]), 0u) < (g_aes ? BR_RX_LEN_MIC_SIM : BR_SHORT_LEN_MIN));
			printf("node %d: LAP 0x%06X, offsets long %u (length %u%s) short %u (length %u%s)\n", k,
			       (unsigned)foreign_lap[k], of.k_long, of.len_long, of.cut_long ? ", cut" : "", of.k_short,
			       of.len_short, of.cut_short ? ", early look" : "");
		}
	}
	if (W.turn_us == 0u) {
		W.turn_us = g_aes ? 190u : 200u; /* a reception that takes a DM3 with a MIC ends 199 us before the answer */
	}
	g_eir_turn = seed;
	printf("sim_duplex: loss %u%%, answer turnaround %u us, drift %d ppm, seed 0x%08X\n", (unsigned)W.loss_pct,
			(unsigned)W.turn_us, (int)drift, (unsigned)seed);
	const uint8_t s0[6] = { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u };
	const uint8_t s1[6] = { 0x9Au, 0x8Bu, 0x7Cu, 0x6Du, 0x5Eu, 0x4Fu };
	node_init(&W.n[0], 0, s0, clock_start, 0);
	node_init(&W.n[1], 1, s1, clock_start + (int64_t)(rnd() % 1000000u) + 4000000, drift * 1000);
	if (clk != 0u) {
		W.n[0].eng->clk_ref = W.n[1].eng->clk_ref = clk;
	}
	if (!W.n[0].eng || !W.n[1].eng) {
		fprintf(stderr, "SIM FAIL: br_engine_init\n");
		return 1;
	}
	if (W.foreign) {
		for (int k = 0; k < 2; k++) {
			uint8_t bd[7];
			br_engine_get_bdaddr(W.n[k].eng, bd);
			bd[0] = (uint8_t)foreign_lap[k];
			bd[1] = (uint8_t)(foreign_lap[k] >> 8);
			bd[2] = (uint8_t)(foreign_lap[k] >> 16);
			bd[6] = 0u; /* taken as it is */
			send_vendor(&W.n[k], BR_VS_SET_BD_ADDR, bd, 7u);
		}
	}
	W.now = 1000000LL;
	if (g_peer_case != PEER_NONE && v_mode == 0) {
		v_mode = 2; /* the negotiation decides */
	}
	if (v_mode != 0) {
		/* local change: voice, each node once as the central (with --lmp-peer and --c3: node 0, ours, only) */
		g_strict_pool = true;
		const int mode = v_mode;
#if SIM_VOICE_AUDIO
		const int codec = a_codec; /* --lmp-peer: a refusal of mSBC makes it CVSD for the rest of the run */
#endif
		if (run_voice(0, 1) != 0) {
			return 1;
		}
		if (!(g_peer_case != PEER_NONE && W.c3)) {
			reset_hosts();
			run_until(NULL, 100u);
			v_mode = mode;
#if SIM_VOICE_AUDIO
			a_codec = codec;
#endif
			if (run_voice(1, 0) != 0) {
				return 1;
			}
		}
		if (guess_check() != 0) {
			return 1;
		}
		printf("SIM PASS: voice, both roles on both nodes, %.1f s simulated\n", (double)W.now / 1e9);
		return g_fail;
	}
	if (search_n != 0u) {
		C = 0;
		P = 1;
		if (run_search(search_n) != 0) {
			return 1;
		}
		printf("SIM PASS: search, %.1f s simulated\n", (double)W.now / 1e9);
		return g_fail;
	}
	if (no_report != 0u) {
		if (run_reports(0, 1, no_report, 60u, false) != 0 ||
		    (!W.c3p && (run_reports(1, 0, no_report, 60u, false) != 0 || run_reports(0, 1, no_report, 60u, true) != 0 ||
		                run_reports(1, 0, no_report, 60u, true) != 0))) {
			print_diag("fail");
			return 1;
		}
		printf("SIM PASS: lost reports, both roles on both nodes, %.1f s simulated\n", (double)W.now / 1e9);
		return g_fail;
	}
	if (g_paced != 0u) {
		if (run_paced(0, 1) != 0) {
			return 1;
		}
		printf("SIM PASS: a paced stream, %.1f s simulated\n", (double)W.now / 1e9);
		return g_fail;
	}
	if (do_switch) {
		/* local change: the role switch cases instead of the usual script */
		if (run_switch(1, 0) != 0) {
			print_diag("fail");
			return 1;
		}
		if (guess_check() != 0) {
			return 1;
		}
		printf("SIM PASS: role switch, %.1f s simulated\n", (double)W.now / 1e9);
		return g_fail;
	}
	if (g_sniff[0] != 0u) {
		if (run_sniff(0, 1) != 0 || (!W.c3p && run_sniff(1, 0) != 0)) {
			print_diag("fail");
			return 1;
		}
		if (guess_check() != 0) {
			return 1;
		}
		printf("SIM PASS: Sniff mode, %.1f s simulated\n", (double)W.now / 1e9);
		return g_fail;
	}
	if (run_roles(0, 1, stream_n) != 0) {
		print_diag("fail");
		return 1;
	}
	if (run_detach(0, 1) != 0 || (!W.c3p && run_detach(1, 0) != 0)) {
		print_diag("fail");
		return 1;
	}
	if (run_impostor(0, 1) != 0 || (!W.c3p && run_impostor(1, 0) != 0)) {
		print_diag("fail");
		return 1;
	}
	if (W.c3p) {
		if (guess_check() != 0) {
			return 1;
		}
		printf("SIM PASS: the C3 as peripheral, %.1f s simulated\n", (double)W.now / 1e9);
		return g_fail;
	}
	reset_hosts();
	run_until(NULL, 100u);
	if (run_roles(1, 0, stream_n / 4u) != 0) {
		print_diag("fail");
		return 1;
	}
	reset_hosts();
	run_until(NULL, 100u);
	if (run_page_then_scan(0, 1) != 0) {
		print_diag("fail");
		return 1;
	}
	if (guess_check() != 0) {
		return 1;
	}
	printf("SIM PASS: both roles on both nodes, %.1f s simulated\n", (double)W.now / 1e9);
	return g_fail;
}
