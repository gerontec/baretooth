/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * End-to-End Discrete-Event Over-the-Air Simulator for Soft-BR (`br_ll`).
 *
 * Models a realistic off-the-shelf Bluetooth Classic A2DP Speaker (Inquiry Scan -> Page Scan ->
 * Slave Page Response -> Active ACL Slave with E0 encryption, AFH, and L2CAP/AVDTP media sink)
 * communicating over a noisy 79-channel 1-MHz physical medium (packet drops, single-bit RF errors,
 * BLE coexistence slot preemptions, and crystal bit-slip) against `br_engine` running C6 Mode-0 framing!
 *
 * Stage 3 paging simulator: derived from br_ll/sim/sim_br.c (MIT, see third_party/softbr/LICENSE). The radio is a
 * model of what an ESP32-C3 adapter might give the engine; every knob is an assumption about the real radio:
 *   --lead N      minimum time between queueing a pair and its first air start, us
 *   --pipe N      TX/RX pairs the radio holds at once (the speculative FHS needs 2)
 *   --grid N      slot start times are rounded to N us; an error over --tol loses the pair
 *   --tol N       timing error the peer tolerates, us (Core Spec: +-10)
 *   --lat N       the engine hears of a finished pair N us after its RX window ends
 *   --even-only   the radio can't tune odd MHz: those packets go nowhere
 *   --n1          the speaker takes the FHS at N=1 only (seen with a headset on the C6 bench)
 *   --alias       the speaker's page scan answers any packet with its access code, an FHS too
 *   --spec 0|1    the engine's speculative N=1 FHS (default 1)
 *   --scan-win N  the speaker's page scan window, slots of each 256 (default 18 = 11.25 ms)
 *   --ks 0|1      the engine's keystream ahead (M1, default 1)
 *   --fast 0|1    the engine's slot pick for a ready keystream (M3, default 1)
 */
#include "br_engine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void c3_report(FILE *f);

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "SIM FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
		c3_report(stderr); \
		return 1; \
	} \
} while (0)

typedef enum {
	SPK_SCANNING = 0,
	SPK_PAGE_WAIT_FHS,
	SPK_CONNECTED,
} spk_state_t;

typedef struct {
	spk_state_t state;
	uint8_t     bd_addr[6];
	uint32_t    lap;
	uint8_t     uap;
	uint16_t    nap;
	uint32_t    ulap;
	uint64_t    dac_sw;
	uint32_t    clkn_offset_ticks; /* Speaker free-running clock offset relative to Master */
	uint32_t    frozen_clkn;
	uint8_t     n_prs;

	/* Master piconet parameters learned from FHS */
	uint8_t     master_bdaddr[6];
	uint32_t    master_lap;
	uint8_t     master_uap;
	uint32_t    master_ulap;
	uint64_t    master_cac_sw;
	int32_t     master_clk_diff;
	uint8_t     lt_addr;

	/* Active ACL Slave ARQ + Encryption + AFH */
	uint8_t     last_master_seqn;
	uint8_t     arqn_to_master;
	uint8_t     tx_seqn;
	bool        enc_on;
	uint8_t     kc_prime[16];
	br_afh_state_t afh;
	bool        afh_pending;
	uint32_t    afh_instant_clk;
	uint8_t     afh_map[10];

	bool        has_pending_lmp_reply;
	uint8_t     pending_lmp[17];
	uint8_t     pending_lmp_len;

	uint32_t    l2cap_bytes_rx;
	uint32_t    l2cap_pkts_rx;
	uint32_t    multislot_rx;   /* new 3-slot packets taken from the Central */
	bool        deaf_to_3_slot; /* as the speaker of sound trials 3 to 6 looked: a 3-slot packet gets no answer */
	bool        acks_polls;     /* breaks the ARQN rule: every POLL is answered with ACK */
	uint16_t    reasm_expected;
	uint16_t    reasm_got;
	bool        n1_only;        /* takes the FHS in the first master slot after its ID answer only */
	bool        alias;          /* page scan answers any packet that starts with its access code, an FHS too */
	bool        r1;             /* page scan window every 1.28 s instead of every 160 ms */
	uint16_t    scan_win;       /* page scan window, slots of each 256 */
} sim_speaker_t;

/* One TX/RX pair in the modelled radio: queued, then on air (results kept), then reported to the engine. */
#define C3_QMAX 8
typedef struct {
	bool              used;
	bool              aired;
	br_radio_tx_req_t tx;
	br_radio_rx_req_t rx;
	uint32_t          done_at_us;
	bool              tx_skipped;
	br_radio_rx_ind_t ind;
	uint8_t           raw[256];
} c3_pair_t;

typedef struct {
	uint16_t lead_us;
	uint8_t  pipe_pairs;
	uint16_t grid_us;
	uint16_t tol_us;
	uint16_t lat_us;
	bool     even_only;
	uint32_t refused_late;
	uint32_t refused_full;
	uint32_t lost_grid;
	uint32_t lost_odd;
	uint32_t aired;
	uint8_t  max_in_flight;
} c3_model_t;

typedef struct {
	uint32_t          now_us;
	uint32_t          prng;
	uint8_t           drop_pct;      /* Simulated packet loss / Wi-Fi collision rate */
	uint8_t           coex_skip_pct; /* Simulated BLE scheduler preemption rate */
	int8_t            bit_slip;

	c3_pair_t         q[C3_QMAX];
	c3_model_t        m;
	bool              has_timer;
	uint32_t          timer_fire_us;
	/* Sound trial 8, 2026-11-11: after nine seconds of 3-slot packets the link fell to short 1-slot packets and
	 * stayed there. Two things that are not the peer refusing a packet size: nothing gets through in either
	 * direction for a while, and the radio does not take the engine's pairs for a while. */
	bool              outage;          /* between outage_from_us and outage_until_us the speaker hears nothing */
	uint32_t          outage_from_us;
	uint32_t          outage_until_us;
	uint32_t          refuse_left;     /* pairs the radio still refuses */
	/* The stutter of 2026-11-12: a link that carried 3-slot packets fell to 1-slot ones 100 s into a stream and
	 * stayed there, too slow for the sound. The counters of the healthy link show how: about twice a second twelve
	 * transmissions in a row go unanswered and the POLL after them is answered, because the stretches without an
	 * answer are about as long as twelve transmissions take. Two such stretches back to back looked like a speaker
	 * that does not take the packet size. `slice_stage`: 0 none, 1 the first stretch (ends at the engine's POLL),
	 * 2 back for that POLL, 3 the second stretch, as many pairs as the first. Nothing else is lost meanwhile. */
	uint8_t           slice_stage;
	uint16_t          slice_pairs;
	uint16_t          slice_left;
	/* A speaker that takes no 3-slot packet for a while (range, interference) and then takes them again. */
	bool              fade;
	uint32_t          fade_until_us;

	/* Host event tracking */
	bool              got_inq_result;
	uint8_t           found_bdaddr[6];
	uint16_t          found_clk_off;
	bool              got_inq_complete;
	bool              got_conn_complete;
	uint8_t           conn_status;
	bool              got_enc_on;
	uint32_t          nocp_credits_returned;
	uint32_t          lmp_rx_events;

	sim_speaker_t     spk;
} sim_world_t;

/* On a target (a bench build, not included), SIM_CYCLES names a CPU cycle counter: the engine's time inside each callback is real
 * CPU time, its clock moves on by it (so its own build-time allowance sees the chip), and it is counted per phase. */
#define CB_PHASES 8
static struct { uint32_t n, max_us; uint64_t sum_us; } g_cb[CB_PHASES];
#ifdef SIM_CYCLES
uint32_t SIM_CYCLES(void);
#ifndef SIM_MHZ
#define SIM_MHZ 160u
#endif
static uint32_t g_cb_t0;
static bool g_in_cb;
static uint32_t cb_elapsed_us(void) { return g_in_cb ? (SIM_CYCLES() - g_cb_t0) / SIM_MHZ : 0u; }
static void cb_begin(void) { g_cb_t0 = SIM_CYCLES(); g_in_cb = true; }
#else
static uint32_t cb_elapsed_us(void) { return 0u; }
static void cb_begin(void) {}
#endif

static sim_world_t *g_w;

/* Ends a timed engine callback: its CPU time moves the clock on and is counted under phase (tag >> 28; 0 = timer). */
static void cb_end(uint32_t *now_us, uint8_t phase)
{
	uint32_t dt = cb_elapsed_us();
#ifdef SIM_CYCLES
	g_in_cb = false;
#endif
	*now_us += dt;
	phase = (uint8_t)(phase % CB_PHASES);
	g_cb[phase].n++;
	g_cb[phase].sum_us += dt;
	if (dt > g_cb[phase].max_us) {
		g_cb[phase].max_us = dt;
	}
}
static br_engine_t *g_eng;
static uint32_t g_page_ms = 0xFFFFFFFFu;

static void c3_report(FILE *f)
{
	if (!g_w) {
		return;
	}
	const c3_model_t *m = &g_w->m;
	fprintf(f, "model: lead %u pipe %u grid %u tol %u lat %u%s%s | aired %u refused late %u full %u | lost grid %u odd %u"
			" | max in flight %u",
			(unsigned)m->lead_us, (unsigned)m->pipe_pairs, (unsigned)m->grid_us, (unsigned)m->tol_us,
			(unsigned)m->lat_us, m->even_only ? " even-only" : "", g_w->spk.n1_only ? " n1-speaker" : "",
			(unsigned)m->aired, (unsigned)m->refused_late, (unsigned)m->refused_full, (unsigned)m->lost_grid,
			(unsigned)m->lost_odd, (unsigned)m->max_in_flight);
	if (g_page_ms != 0xFFFFFFFFu) {
		fprintf(f, " | page->connected %u ms", (unsigned)g_page_ms);
	}
	if (g_eng) {
		br_page_progress_t pp;
		br_engine_get_page_progress(g_eng, &pp);
		fprintf(f, " | spec tx %u refused %u hits %u | ahead tx %u refused %u answers %u", (unsigned)pp.spec_tx,
				(unsigned)pp.spec_refused, (unsigned)pp.spec_hits, (unsigned)pp.ahead_tx, (unsigned)pp.ahead_refused,
				(unsigned)pp.ahead_answers);
	}
	fprintf(f, "\n");
#ifdef SIM_CYCLES
	static const char *const names[CB_PHASES] = {"timer", "inquiry", "page", "page rsp", "new conn", "acl", "inq eir",
			"host"};
	for (int i = 0; i < CB_PHASES; i++) {
		if (g_cb[i].n) {
			fprintf(f, "cpu %-8s %6u calls  avg %4u us  max %5u us\n", names[i], (unsigned)g_cb[i].n,
					(unsigned)(g_cb[i].sum_us / g_cb[i].n), (unsigned)g_cb[i].max_us);
		}
	}
	if (g_eng) {
		br_build_times_t bt;
		br_engine_get_build_times(g_eng, &bt);
		fprintf(f, "engine build: longest %u us, allowance now %u us\n", (unsigned)bt.longest_us,
				(unsigned)bt.allowance_us);
	}
#endif
	if (g_eng) {
		br_build_times_t bt;
		br_engine_get_build_times(g_eng, &bt);
		fprintf(f, "keystream ahead: %u hits, %u misses\n", (unsigned)bt.ks_hits, (unsigned)bt.ks_misses);
		br_turnaround_t ta;
		br_engine_get_turnaround(g_eng, &ta);
		fprintf(f, "sent after the answer: 1 slot %u, 3 %u, 5 %u, 7 %u, 9+ %u | fast picks %u (allowance %u us), late %u\n",
				(unsigned)ta.gap_slots[0], (unsigned)ta.gap_slots[1], (unsigned)ta.gap_slots[2],
				(unsigned)ta.gap_slots[3], (unsigned)ta.gap_slots[4], (unsigned)ta.fast_picks,
				(unsigned)ta.fast_allowance_us, (unsigned)bt.late_pairs);
	}
	if (f == stderr && g_eng) {
		br_page_progress_t pp;
		br_engine_get_page_progress(g_eng, &pp);
		fprintf(f, "engine state %d, now %u us, timer %s | id answers %u, fhs tx %u, fhs acks %u, spec hits %u\n",
				(int)br_engine_get_state(g_eng), (unsigned)g_w->now_us, g_w->has_timer ? "armed" : "off",
				(unsigned)pp.id_answers, (unsigned)pp.fhs_tx, (unsigned)pp.fhs_acks, (unsigned)pp.spec_hits);
		for (int i = 0; i < C3_QMAX; i++) {
			const c3_pair_t *p = &g_w->q[i];
			if (p->used) {
				fprintf(f, "  queued pair: aired %d tx anchor %u rx anchor %u done at %u\n", p->aired,
						(unsigned)p->tx.anchor_us, (unsigned)p->rx.anchor_us, (unsigned)p->done_at_us);
			}
		}
	}
}

static uint32_t sim_rand32(sim_world_t *w)
{
	uint32_t x = w->prng;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	w->prng = x;
	return x;
}

static void spk_e0_cb(void *ctx, uint8_t *buf, size_t len)
{
	/* Re-use e0 context layout: [0]=kc_prime, [1]=master_bd, [2]=clk */
	void **arr = (void **)ctx;
	uint32_t clk = *(uint32_t *)arr[2];
	br_crypto_e0_xor((const uint8_t *)arr[0], (const uint8_t *)arr[1], clk, buf, len);
}

static int sim_sched_tx(void *ctx, const br_radio_tx_req_t *tx) { (void)ctx; (void)tx; return 0; }
static int sim_sched_rx(void *ctx, const br_radio_rx_req_t *rx) { (void)ctx; (void)rx; return 0; }
static uint8_t c3_in_flight(const sim_world_t *w)
{
	uint8_t n = 0u;
	for (uint8_t i = 0; i < C3_QMAX; i++) {
		n = (uint8_t)(n + (w->q[i].used ? 1u : 0u));
	}
	return n;
}

static int sim_sched_tx_rx(void *ctx, const br_radio_tx_req_t *tx, const br_radio_rx_req_t *rx)
{
	sim_world_t *w = (sim_world_t *)ctx;
	if (w->refuse_left > 0u) {
		w->refuse_left--;
		return -1;
	}
	if ((int32_t)(tx->anchor_us - tx->lead_us - w->now_us) < (int32_t)w->m.lead_us) {
		w->m.refused_late++;
		return -1;
	}
	uint8_t n = c3_in_flight(w);
	if (n >= w->m.pipe_pairs) {
		w->m.refused_full++;
		return -1;
	}
	for (uint8_t i = 0; i < C3_QMAX; i++) {
		if (!w->q[i].used) {
			memset(&w->q[i], 0, sizeof(w->q[i]));
			w->q[i].used = true;
			w->q[i].tx   = *tx;
			w->q[i].rx   = *rx;
			if (n + 1u > w->m.max_in_flight) {
				w->m.max_in_flight = (uint8_t)(n + 1u);
			}
			return 0;
		}
	}
	w->m.refused_full++;
	return -1;
}
static void sim_cancel(void *ctx)
{
	sim_world_t *w = (sim_world_t *)ctx;
	for (uint8_t i = 0; i < C3_QMAX; i++) {
		w->q[i].used = false;
	}
}
static void sim_caps(void *ctx, br_radio_caps_t *out)
{
	sim_world_t *w = (sim_world_t *)ctx;
	out->sched_lead_us        = w->m.lead_us;
	out->max_pipelined_slots  = (uint8_t)(w->m.pipe_pairs * 2u);
	out->supports_gauss_scale = false;
}
static uint32_t sim_now(void *ctx) { return ((sim_world_t *)ctx)->now_us + cb_elapsed_us(); }
static void sim_random(void *ctx, uint8_t *buf, uint16_t len)
{
	sim_world_t *w = (sim_world_t *)ctx;
	for (uint16_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)(sim_rand32(w) & 0xFFu);
	}
}
static void sim_tstart(void *ctx, uint32_t delay_us)
{
	sim_world_t *w = (sim_world_t *)ctx;
	w->has_timer     = true;
	w->timer_fire_us = w->now_us + delay_us;
}
static void sim_tstop(void *ctx) { ((sim_world_t *)ctx)->has_timer = false; }

static void sim_hci_to_host(void *ctx, const uint8_t *h4, uint16_t len)
{
	sim_world_t *w = (sim_world_t *)ctx;
	if (len < 3u || h4[0] != BR_H4_EVT) {
		return;
	}
	uint8_t evt = h4[1];
	const uint8_t *p = &h4[3];
	if (evt == BR_HCI_EVT_INQUIRY_RESULT_RSSI && h4[2] >= 15u) {
		w->got_inq_result = true;
		memcpy(w->found_bdaddr, &p[1], 6);
		w->found_clk_off = (uint16_t)((uint16_t)p[12] | ((uint16_t)p[13] << 8));
	} else if (evt == BR_HCI_EVT_INQUIRY_COMPLETE) {
		w->got_inq_complete = true;
	} else if (evt == BR_HCI_EVT_CONN_COMPLETE && h4[2] >= 11u) {
		w->got_conn_complete = true;
		w->conn_status       = p[0];
	} else if (evt == BR_HCI_EVT_NUM_COMP_PKTS && h4[2] >= 5u) {
		uint16_t c = (uint16_t)((uint16_t)p[3] | ((uint16_t)p[4] << 8));
		w->nocp_credits_returned += c;
	} else if (evt == BR_HCI_EVT_VENDOR && h4[2] >= 6u &&
	           p[0] == 'B' && p[1] == 'R' && p[2] == 'C' && p[3] == '6') {
		if (p[4] == BR_VSEVT_LMP_RX) {
			w->lmp_rx_events++;
		} else if (p[4] == BR_VSEVT_ENC_STATE && h4[2] >= 9u) {
			w->got_enc_on = (p[7] == 0u && p[8] == 1u);
		}
	}
}

/* Whether the staged stretches without an answer hide this packet of the Central from the speaker. */
static bool slice_hides(sim_world_t *w, bool is_poll)
{
	switch (w->slice_stage) {
	case 1u:
		if (!is_poll) {
			w->slice_pairs++;
			return true;
		}
		w->slice_stage = 2u;
		return false;
	case 2u:
		if (is_poll) {
			return false;
		}
		w->slice_stage = 3u;
		w->slice_left  = w->slice_pairs;
		/* fallthrough */
	case 3u:
		if (w->slice_left > 0u) {
			w->slice_left--;
			return true;
		}
		w->slice_stage = 0u;
		return false;
	default:
		return false;
	}
}

/* A real 68-bit ID packet: nothing on the air after the access code (an FHS carries ~300 bits more). */
static bool tx_is_id(const br_radio_tx_req_t *tx)
{
	uint8_t air[300];
	size_t air_bits = 0;
	return br_air_tx_to_bitstream(tx, air, sizeof(air), &air_bits) != 0u && air_bits < 160u;
}

/* Decode full air packet at speaker receiver (no 46B single-slot limit on speaker side!) */
static bool speaker_decode_master_tx(const br_radio_tx_req_t *tx, uint64_t sw, uint8_t uap, uint8_t whiten_seed,
		br_payload_cipher_fn dec_fn, void *dec_ctx, br_rx_decoded_t *out)
{
	uint8_t air[300];
	size_t air_bits = 0;
	if (br_air_tx_to_bitstream(tx, air, sizeof(air), &air_bits) == 0u) {
		return false;
	}
	/* Locate 32-bit AA = sw[31:0] in air bitstream */
	uint32_t aa = (uint32_t)(sw & 0xFFFFFFFFULL);
	for (size_t pos = 0; pos + 32u <= air_bits; pos++) {
		uint32_t v = 0;
		for (uint8_t i = 0; i < 32u; i++) {
			size_t p = pos + i;
			if ((air[p >> 3] >> (p & 7u)) & 1u) {
				v |= (1u << i);
			}
		}
		if (v == aa) {
			size_t rem_bits = air_bits - (pos + 32u);
			size_t rem_bytes = (rem_bits + 7u) / 8u;
			if (rem_bytes < 2u) {
				return false;
			}
			uint8_t cap[260] = {0};
			for (size_t i = 0; i < rem_bits && (i >> 3) < sizeof(cap); i++) {
				size_t p = pos + 32u + i;
				if ((air[p >> 3] >> (p & 7u)) & 1u) {
					cap[i >> 3] |= (uint8_t)(1u << (i & 7u));
				}
			}
			br_radio_rx_ind_t ind = {
				.skipped = false, .sync_matched = true, .rssi_dbm = -48,
				.rx_timestamp_us = tx->anchor_us,
				.rx_hdr = cap[0], .rx_len = cap[1],
				.raw_len = (uint16_t)(rem_bytes - 2u),
				.raw_payload = &cap[2],
			};
			return br_air_extract_rx(sw, uap, whiten_seed, false, dec_fn, dec_ctx, &ind, out);
		}
	}
	return false;
}

/* Puts one queued pair on the air. The speaker reacts now; the engine hears of it at p->done_at_us. */
static void step_air_pair(sim_world_t *w, c3_pair_t *p)
{
	br_radio_tx_req_t tx = p->tx;
	br_radio_rx_req_t rx = p->rx;
	p->aired = true;
	w->m.aired++;
	if ((int32_t)(tx.anchor_us - tx.lead_us - w->now_us) > 0) {
		w->now_us = tx.anchor_us - tx.lead_us;
	}

	/* RX completion time depends on whether AA correlated (on C6 hardware, sch+28 rx_sync_win_us closes empty RX
	 * windows immediately after rx_sync_win_us!). */
	p->done_at_us = rx.anchor_us + (uint32_t)rx.rx_sync_win_us + 20u + w->m.lat_us;

	br_radio_rx_ind_t ind;
	memset(&ind, 0, sizeof(ind));

	/* Simulate occasional BLE coexistence preemption */
	if (w->coex_skip_pct > 0u && (sim_rand32(w) % 100u) < w->coex_skip_pct) {
		p->tx_skipped = true;
		ind.skipped   = true;
		p->ind        = ind;
		return;
	}

	sim_speaker_t *s = &w->spk;
	uint32_t spk_clkn_tx = (((tx.anchor_us / 625u) * 2u) + s->clkn_offset_ticks) & 0x0FFFFFFFu;

	ind.rssi_dbm = -47;
	uint8_t *raw_rx_buf = p->raw;
	memset(raw_rx_buf, 0, sizeof(p->raw));

	bool drop_tx = (w->drop_pct > 0u && (sim_rand32(w) % 100u) < w->drop_pct);
	bool drop_rx = (w->drop_pct > 0u && (sim_rand32(w) % 100u) < w->drop_pct);
	/* A-GRID: the radio starts the slot on its own time grid; off by more than the peer allows, the pair is lost. */
	bool grid_lost = false;
	if (w->m.grid_us > 1u) {
		uint32_t e = tx.anchor_us % w->m.grid_us;
		uint32_t err = e < w->m.grid_us - e ? e : w->m.grid_us - e;
		grid_lost = err > w->m.tol_us;
	}
	/* A-ODD: a radio that can't tune odd MHz sends and listens elsewhere. */
	bool odd_tx = w->m.even_only && (tx.chan_1mhz & 1u);
	bool odd_rx = w->m.even_only && (rx.chan_1mhz & 1u);
	if (grid_lost) {
		w->m.lost_grid++;
	}
	if (odd_tx || odd_rx) {
		w->m.lost_odd++;
	}
	const bool hw_drop_tx = grid_lost || odd_tx;
	const bool hw_drop_rx = grid_lost || odd_rx;
	if (w->outage && (int32_t)(tx.anchor_us - w->outage_from_us) >= 0 &&
	    (int32_t)(tx.anchor_us - w->outage_until_us) < 0) {
		drop_tx = true;
	}
	if (w->slice_stage != 0u) {
		drop_tx = false; /* the staged stretches decide alone what gets through */
		drop_rx = false;
	}
	drop_tx = drop_tx || hw_drop_tx;
	drop_rx = drop_rx || hw_drop_rx;

	/* The speaker's ARQN bit (Core Spec Vol 2 Part B 7.6.1): "If, in any receive slot in the Peripheral ... no access
	 * code is detected ... then the ARQN bit shall be set to NAK"; a packet without CRC, a POLL too, leaves it "as it
	 * was prior to reception". Until sound trial 8 this model answered every POLL with ACK, which would acknowledge
	 * a packet the speaker never took as soon as the engine sends a POLL in its place. */
	bool spk_heard_header = false;
	if (!drop_tx) {
		if (s->state == SPK_SCANNING) {
			/* Speaker opens 11.25 ms R1 Inquiry Scan & Page Scan windows periodically */
			uint32_t slot_mod = (spk_clkn_tx >> 1) % 256u; /* Fast R0/R1 scan window in sim */
			/* --r1: page scan as a real R1 device in pairing mode, 18 slots (11.25 ms) every 2048 (1.28 s) */
			uint32_t page_mod = s->r1 ? (spk_clkn_tx >> 1) % 2048u : slot_mod;
			uint64_t giac_sw = br_syncword_from_lap(BR_LAP_GIAC);
			br_rx_decoded_t mdec;

			/* Check Inquiry Scan */
			uint8_t inq_ch = br_hop_inquiry_scan(br_ulap(BR_LAP_GIAC, BR_DCI_UAP), spk_clkn_tx, 0u);
			if (slot_mod < 18u && tx.chan_1mhz == inq_ch &&
			    speaker_decode_master_tx(&tx, giac_sw, BR_DCI_UAP, 0x7Fu, NULL, NULL, &mdec) &&
			    mdec.is_id_pkt) {
				uint8_t xir = 0;
				uint8_t rsp_ch = br_hop_inquiry_rsp(br_ulap(BR_LAP_GIAC, BR_DCI_UAP), spk_clkn_tx, 0u, &xir);
				if (rsp_ch == rx.chan_1mhz && !drop_rx) {
					br_fhs_t fhs = {
						.parity34 = s->dac_sw & 0x3FFFFFFFFULL,
						.lap = s->lap, .eir = false, .sr = 1u, .sp = 2u,
						.uap = s->uap, .nap = s->nap,
						.class_of_device = 0x240414u, /* Loudspeaker */
						.lt_addr = 0u,
						.clk27_2 = ((spk_clkn_tx + 2u) >> 2) & 0x03FFFFFFu,
						.page_scan_mode = 0u,
					};
					uint8_t fhs18[18];
					br_fhs_pack(&fhs, fhs18);
					br_pkt_hdr_t fhdr = {.lt_addr = 0, .type = BR_PKT_FHS, .flow = 1, .arqn = 0, .seqn = 0};
					br_radio_tx_req_t stx;
					br_air_build_packet_tx(giac_sw, BR_DCI_UAP, br_whiten_seed_x(xir),
							&fhdr, fhs18, 18u, NULL, NULL, rsp_ch, rx.anchor_us, BR_TX_MODE_IN_PAYLOAD, &stx);
					uint8_t air[300];
					size_t air_bits = 0;
					br_air_tx_to_bitstream(&stx, air, sizeof(air), &air_bits);
					if (br_air_bitstream_to_c6_rx(air, air_bits, giac_sw, false, w->bit_slip,
							&ind.rx_hdr, &ind.rx_len, raw_rx_buf, &ind.raw_len)) {
						ind.sync_matched = true;
						ind.raw_payload  = raw_rx_buf;
					}
				}
			}

			/* Check Page Scan */
			uint8_t pg_ch = br_hop_page_scan(s->ulap, spk_clkn_tx);
			if (page_mod >= 32u && page_mod < 32u + s->scan_win && tx.chan_1mhz == pg_ch &&
			    speaker_decode_master_tx(&tx, s->dac_sw, s->uap, 0x7Fu, NULL, NULL, &mdec) &&
			    mdec.is_id_pkt && (s->alias || tx_is_id(&tx))) {
				s->frozen_clkn = spk_clkn_tx & ~0x03u;
				uint8_t rsp_ch = br_hop_slave_page_rsp(s->ulap, s->frozen_clkn | 2u, 0u);
				if (rsp_ch == rx.chan_1mhz && !drop_rx) {
					br_radio_tx_req_t stx;
					br_air_build_id_tx(s->dac_sw, rsp_ch, rx.anchor_us, BR_TX_MODE_IN_PAYLOAD, false, &stx);
					uint8_t air[300];
					size_t air_bits = 0;
					br_air_tx_to_bitstream(&stx, air, sizeof(air), &air_bits);
					if (br_air_bitstream_to_c6_rx(air, air_bits, s->dac_sw, true, w->bit_slip,
							&ind.rx_hdr, &ind.rx_len, raw_rx_buf, &ind.raw_len)) {
						ind.sync_matched = true;
						ind.raw_payload  = raw_rx_buf;
						s->state         = SPK_PAGE_WAIT_FHS;
						s->n_prs         = 1u;
					}
				}
			}
		} else if (s->state == SPK_PAGE_WAIT_FHS) {
			uint32_t frames_since_id = ((spk_clkn_tx - s->frozen_clkn) & 0x0FFFFFFFu) >> 2;
			if (frames_since_id > 8u) {
				/* Core Spec §8.4.3.1 pagerespTO = 8 slots/frames: return to Page Scan */
				s->state = SPK_SCANNING;
			} else {
				s->n_prs = (uint8_t)(frames_since_id & 0x1Fu);
				uint8_t exp_ch = br_hop_slave_page_rsp(s->ulap, s->frozen_clkn, s->n_prs);
				uint8_t xprs   = (uint8_t)((((s->frozen_clkn >> 12) & 0x1Fu) + s->n_prs) & 0x1Fu);
				br_rx_decoded_t mdec;
				if (tx.chan_1mhz == exp_ch && (!s->n1_only || frames_since_id == 1u) &&
				    speaker_decode_master_tx(&tx, s->dac_sw, s->uap, br_whiten_seed_x(xprs), NULL, NULL, &mdec) &&
				    mdec.crc_ok && mdec.hdr.type == BR_PKT_FHS && mdec.body_len == 18u) {
					br_fhs_t fhs;
					br_fhs_unpack(mdec.body, &fhs);
					br_parts_to_bdaddr(fhs.lap, fhs.uap, fhs.nap, s->master_bdaddr);
					s->master_lap      = fhs.lap;
					s->master_uap      = fhs.uap;
					s->master_ulap     = br_ulap(fhs.lap, fhs.uap);
					s->master_cac_sw   = br_syncword_from_lap(fhs.lap);
					s->lt_addr         = fhs.lt_addr;
					uint32_t m_clk     = (fhs.clk27_2 << 2);
					s->master_clk_diff = (int32_t)(m_clk - spk_clkn_tx);

					uint8_t ack_ch = br_hop_slave_page_rsp(s->ulap, s->frozen_clkn | 2u, s->n_prs);
					if (ack_ch == rx.chan_1mhz && !drop_rx) {
						br_radio_tx_req_t stx;
						br_air_build_id_tx(s->dac_sw, ack_ch, rx.anchor_us, BR_TX_MODE_IN_PAYLOAD, false, &stx);
						uint8_t air[300];
						size_t air_bits = 0;
						br_air_tx_to_bitstream(&stx, air, sizeof(air), &air_bits);
						if (br_air_bitstream_to_c6_rx(air, air_bits, s->dac_sw, true, w->bit_slip,
								&ind.rx_hdr, &ind.rx_len, raw_rx_buf, &ind.raw_len)) {
							ind.sync_matched     = true;
							ind.raw_payload      = raw_rx_buf;
							s->state             = SPK_CONNECTED;
							if (getenv("SIMDBG")) {
								fprintf(stderr, "dbg %u: speaker takes FHS at N=%u (fhs clk %08x, spk clk %08x)\n",
										(unsigned)w->now_us, (unsigned)frames_since_id, (unsigned)m_clk,
										(unsigned)spk_clkn_tx);
							}
							s->last_master_seqn  = 0xFFu;
							s->arqn_to_master    = 0u;
							s->tx_seqn           = 0u;
						}
					}
				}
			}
		} else if (s->state == SPK_CONNECTED) {
			uint32_t m_clk_tx = ((uint32_t)((int32_t)spk_clkn_tx + s->master_clk_diff)) & 0x0FFFFFFCu;
			if (s->afh_pending && ((int32_t)((m_clk_tx - s->afh_instant_clk) << 4) >> 4) >= 0) {
				s->afh_pending = false;
				(void)br_afh_init(&s->afh, s->afh_map);
			}
			uint8_t exp_ch = br_hop_connection(s->master_ulap, m_clk_tx, &s->afh);
			static unsigned dbg_n;
			if (getenv("SIMDBG") && dbg_n < 8u) {
				dbg_n++;
				fprintf(stderr, "dbg %u: connected speaker, master clk %08x expects ch %u, got tx ch %u (tag clk %08x)\n",
						(unsigned)w->now_us, (unsigned)m_clk_tx, (unsigned)exp_ch, (unsigned)tx.chan_1mhz,
						(unsigned)(tx.slot_tag & 0x0FFFFFFFu));
			}
			if (tx.chan_1mhz == exp_ch) {
				void *e0_arr[3] = {s->kc_prime, s->master_bdaddr, &m_clk_tx};
				br_rx_decoded_t mdec;
				bool ok = speaker_decode_master_tx(&tx, s->master_cac_sw, s->master_uap,
						br_whiten_seed_clk(m_clk_tx),
						s->enc_on ? spk_e0_cb : NULL, s->enc_on ? e0_arr : NULL, &mdec);
				const bool fading = w->fade && (int32_t)(tx.anchor_us - w->fade_until_us) < 0;
				if (ok && mdec.hec_ok && (s->deaf_to_3_slot || fading) && br_pkt_is_multislot(mdec.hdr.type)) {
					ok = false;
				}
				if (ok && mdec.hec_ok && w->slice_stage != 0u && slice_hides(w, mdec.hdr.type == BR_PKT_POLL)) {
					ok = false;
				}
				if (ok && mdec.hec_ok && mdec.hdr.lt_addr == s->lt_addr) {
					bool send_reply = false;
					spk_heard_header = true;
					if (!br_pkt_has_crc(mdec.hdr.type)) {
						if (mdec.hdr.type == BR_PKT_POLL) {
							send_reply = true;
							if (s->acks_polls) {
								s->arqn_to_master = 1u;
							}
						}
					} else if (!mdec.crc_ok) {
						s->arqn_to_master = 0u;
						send_reply = true;
					} else {
						s->arqn_to_master = 1u;
						send_reply = true;
						if (mdec.hdr.seqn != s->last_master_seqn) {
							s->last_master_seqn = mdec.hdr.seqn;
							bool ms = br_pkt_is_multislot(mdec.hdr.type);
							if (ms) {
								s->multislot_rx++;
							}
							uint8_t llid = 0, fl = 0, hb = 0;
							uint16_t plen = 0;
							if (br_acl_hdr_unpack(ms, mdec.body, mdec.body_len, &llid, &fl, &plen, &hb)) {
								const uint8_t *pay = &mdec.body[hb];
								if (llid == BR_LLID_LMP && plen >= 1u) {
									uint8_t op = (uint8_t)(pay[0] >> 1);
									if (op == 17u && plen == 17u) {
										/* LMP_start_encryption_req: Slave enables E0 and replies LMP_accepted(17) encrypted! */
										s->enc_on = true;
										s->pending_lmp[0] = (uint8_t)((3u << 1) | 0u);
										s->pending_lmp[1] = 17u;
										s->pending_lmp_len = 2u;
										s->has_pending_lmp_reply = true;
									} else if (op == 60u && plen == 16u) {
										uint32_t inst27 = (uint32_t)pay[1] | ((uint32_t)pay[2] << 8) |
										                  ((uint32_t)pay[3] << 16) | ((uint32_t)pay[4] << 24);
										s->afh_instant_clk = (inst27 << 1) & 0x0FFFFFFCu;
										memcpy(s->afh_map, &pay[6], 10);
										s->afh_pending = (pay[5] != 0u);
									} else {
										s->pending_lmp[0] = (uint8_t)((3u << 1) | 0u);
										s->pending_lmp[1] = op;
										s->pending_lmp_len = 2u;
										s->has_pending_lmp_reply = true;
									}
								} else if (llid == BR_LLID_L2CAP_START && plen >= 4u) {
									uint16_t l2 = (uint16_t)((uint16_t)pay[0] | ((uint16_t)pay[1] << 8));
									s->reasm_expected = (uint16_t)(4u + l2);
									s->reasm_got      = plen;
									if (s->reasm_got >= s->reasm_expected) {
										s->l2cap_pkts_rx++;
										s->l2cap_bytes_rx += l2;
									}
								} else if (llid == BR_LLID_L2CAP_CONT) {
									s->reasm_got = (uint16_t)(s->reasm_got + plen);
									if (s->reasm_expected > 0u && s->reasm_got >= s->reasm_expected) {
										s->l2cap_pkts_rx++;
										s->l2cap_bytes_rx += (uint32_t)(s->reasm_expected - 4u);
										s->reasm_expected = 0u;
									}
								}
							}
						}
					}

					uint8_t slots = br_pkt_slot_count(mdec.hdr.type);
					uint32_t m_clk_rx = (m_clk_tx + (uint32_t)slots * 2u) & 0x0FFFFFFFu;
					/* Same channel mechanism of AFH (Core Spec Vol 2 Part B 2.6.4.7): "the Peripheral responds with
					 * its packet on the same RF channel that was used by the Central to address that Peripheral",
					 * after a 3-slot packet too. Until the sixth sound trial this model, like the engine, took the
					 * channel of the Central slot just before the answer, which is another one after a 3-slot
					 * packet: the engine listened where no speaker answers. */
					uint8_t rsp_ch = s->afh.enabled ? exp_ch : br_hop_connection(s->master_ulap, m_clk_rx, &s->afh);

					if (send_reply && rsp_ch == rx.chan_1mhz && !drop_rx) {
						br_radio_tx_req_t stx;
						if (s->has_pending_lmp_reply) {
							s->has_pending_lmp_reply = false;
							s->tx_seqn ^= 1u;
							uint8_t body[20];
							uint8_t ah[2];
							br_acl_hdr_pack(false, BR_LLID_LMP, 1u, s->pending_lmp_len, ah);
							body[0] = ah[0];
							memcpy(&body[1], s->pending_lmp, s->pending_lmp_len);
							br_pkt_hdr_t sh = {
								.lt_addr = s->lt_addr, .type = BR_PKT_DM1,
								.flow = 1u, .arqn = s->arqn_to_master, .seqn = s->tx_seqn,
							};
							void *e0_r[3] = {s->kc_prime, s->master_bdaddr, &m_clk_rx};
							br_air_build_packet_tx(s->master_cac_sw, s->master_uap,
									br_whiten_seed_clk(m_clk_rx), &sh,
									body, (uint16_t)(1u + s->pending_lmp_len),
									s->enc_on ? spk_e0_cb : NULL, s->enc_on ? e0_r : NULL,
									rsp_ch, rx.anchor_us, BR_TX_MODE_IN_PAYLOAD, &stx);
						} else {
							br_pkt_hdr_t sh = {
								.lt_addr = s->lt_addr, .type = BR_PKT_NULL,
								.flow = 1u, .arqn = s->arqn_to_master, .seqn = s->tx_seqn,
							};
							br_air_build_packet_tx(s->master_cac_sw, s->master_uap,
									br_whiten_seed_clk(m_clk_rx), &sh,
									NULL, 0u, NULL, NULL,
									rsp_ch, rx.anchor_us, BR_TX_MODE_IN_PAYLOAD, &stx);
						}
						uint8_t air[300];
						size_t air_bits = 0;
						br_air_tx_to_bitstream(&stx, air, sizeof(air), &air_bits);
						/* Flip 1 random RF bit to exercise C6 FEC1/3 & FEC2/3 error correction! */
						if (air_bits > 160u) {
							air[15] ^= 0x02u;
						}
						if (br_air_bitstream_to_c6_rx(air, air_bits, s->master_cac_sw, false, w->bit_slip,
								&ind.rx_hdr, &ind.rx_len, raw_rx_buf, &ind.raw_len)) {
							ind.sync_matched = true;
							ind.raw_payload  = raw_rx_buf;
						}
					}
				}
			}
		}
	}

	if (s->state == SPK_CONNECTED && !spk_heard_header) {
		s->arqn_to_master = 0u;
	}
	if (ind.sync_matched) {
		p->done_at_us = rx.anchor_us + (rx.id_only ? 90u : 430u) + w->m.lat_us;
	}
	p->ind = ind;
}

/* A packet from the host, timed like the radio's reports (phase 7). */
static bool hci_in(sim_world_t *w, br_engine_t *eng, const uint8_t *h4, uint16_t len)
{
	cb_begin();
	bool ok = br_engine_hci_from_host(eng, h4, len);
	cb_end(&w->now_us, 7u);
	return ok;
}

/* Reports a pair that has been on the air to the engine. */
static void deliver_pair(sim_world_t *w, br_engine_t *eng, c3_pair_t *p)
{
	c3_pair_t done = *p;
	p->used = false;
	static unsigned dbg_d;
	if (getenv("SIMDBG") && w->spk.state != SPK_CONNECTED && (done.tx.slot_tag >> 28) >= 2u && dbg_d < 400u) {
		dbg_d++;
		fprintf(stderr, "dbg %u: report tx tag %x/%07x ch %u, rx tag %x/%07x ch %u sync %d skip %d | spk state %d\n",
				(unsigned)done.done_at_us, (unsigned)(done.tx.slot_tag >> 28), (unsigned)(done.tx.slot_tag & 0x0FFFFFFFu),
				(unsigned)done.tx.chan_1mhz, (unsigned)(done.rx.slot_tag >> 28),
				(unsigned)(done.rx.slot_tag & 0x0FFFFFFFu), (unsigned)done.rx.chan_1mhz, done.ind.sync_matched,
				done.ind.skipped, (int)w->spk.state);
	}
	if ((int32_t)(done.done_at_us - w->now_us) > 0) {
		w->now_us = done.done_at_us;
	}
	if (done.ind.sync_matched) {
		done.ind.raw_payload = done.raw;
	}
	cb_begin();
	br_engine_on_tx_done(eng, done.tx.slot_tag, done.tx_skipped);
	br_engine_on_rx_done(eng, done.rx.slot_tag, &done.ind);
	cb_end(&w->now_us, (uint8_t)(done.tx.slot_tag >> 28));
}

/* Runs the next event: a queued pair's air time, a finished pair's report, or the engine's timer. */
static void pump_until(sim_world_t *w, br_engine_t *eng, uint32_t max_steps, const bool *stop_flag)
{
	/* upstream counted a pair (air + report) as one step; here they are two events, plus timers */
	for (uint32_t step = 0; step < max_steps * 3u; step++) {
		if (stop_flag && *stop_flag) {
			return;
		}
		int best = -1;
		uint32_t best_at = 0u;
		for (int i = 0; i < C3_QMAX; i++) {
			c3_pair_t *p = &w->q[i];
			if (!p->used) {
				continue;
			}
			uint32_t at = p->aired ? p->done_at_us : p->tx.anchor_us - p->tx.lead_us;
			if (best < 0 || (int32_t)(at - best_at) < 0) {
				best    = i;
				best_at = at;
			}
		}
		if (w->has_timer && (best < 0 || (int32_t)(w->timer_fire_us - best_at) < 0)) {
			if ((int32_t)(w->timer_fire_us - w->now_us) > 0) {
				w->now_us = w->timer_fire_us;
			}
			w->has_timer = false;
			cb_begin();
			br_engine_on_timer(eng);
			cb_end(&w->now_us, 0u);
		} else if (best >= 0) {
			if (w->q[best].aired) {
				deliver_pair(w, eng, &w->q[best]);
			} else {
				step_air_pair(w, &w->q[best]);
			}
		} else {
			break;
		}
	}
}

int main(int argc, char **argv)
{
	static sim_world_t w; /* static: ~6 KB, too much for a small target stack */
	memset(&w, 0, sizeof(w));
	memset(g_cb, 0, sizeof(g_cb));
	g_page_ms = 0xFFFFFFFFu;
	/* the C6 adapter's figures as the baseline; each option changes one assumption */
	const char *scen = "";
	bool spec = true;
	bool stage3_only = false; /* inquiry on the C6-like radio, the model from Create_Connection on */
	bool stream_only = false; /* inquiry, paging and encryption on the C6-like radio, the model for the stream */
	bool page_only   = false; /* stop once connected */
	bool ahead       = true;  /* engine knob page_ahead (M2) */
	bool adaptive    = false; /* engine knob spec_adaptive (implies --spec 0) */
	int  attempts    = 1;     /* Create_Connection tries, like a host retrying after Page Timeout */
	bool ks_ahead    = true;  /* engine knob ks_ahead (M1) */
	bool fast_pick   = true;  /* engine knob fast_pick (M3) */
	uint32_t seed    = 0u;    /* 0: upstream's fixed clock offset and loss pattern */
	w.m.lead_us    = 192u;
	w.m.pipe_pairs = 2u;
	w.m.grid_us    = 1u;
	w.m.tol_us     = 10u;
	w.spk.scan_win = 18u;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : "0";
		if (strcmp(a, "--lead") == 0) { w.m.lead_us = (uint16_t)atoi(v); i++; }
		else if (strcmp(a, "--pipe") == 0) { w.m.pipe_pairs = (uint8_t)atoi(v); i++; }
		else if (strcmp(a, "--grid") == 0) { w.m.grid_us = (uint16_t)atoi(v); i++; }
		else if (strcmp(a, "--tol") == 0) { w.m.tol_us = (uint16_t)atoi(v); i++; }
		else if (strcmp(a, "--lat") == 0) { w.m.lat_us = (uint16_t)atoi(v); i++; }
		else if (strcmp(a, "--scan-win") == 0) { w.spk.scan_win = (uint16_t)atoi(v); i++; }
		else if (strcmp(a, "--spec") == 0) { spec = atoi(v) != 0; i++; }
		else if (strcmp(a, "--even-only") == 0) { w.m.even_only = true; }
		else if (strcmp(a, "--n1") == 0) { w.spk.n1_only = true; }
		else if (strcmp(a, "--alias") == 0) { w.spk.alias = true; }
		else if (strcmp(a, "--ahead") == 0) { ahead = atoi(v) != 0; i++; }
		else if (strcmp(a, "--adaptive") == 0) { adaptive = true; spec = false; }
		else if (strcmp(a, "--attempts") == 0) { attempts = atoi(v); i++; }
		else if (strcmp(a, "--ks") == 0) { ks_ahead = atoi(v) != 0; i++; }
		else if (strcmp(a, "--fast") == 0) { fast_pick = atoi(v) != 0; i++; }
		else if (strcmp(a, "--stage3-only") == 0) { stage3_only = true; }
		else if (strcmp(a, "--stream-only") == 0) { stage3_only = true; stream_only = true; }
		else if (strcmp(a, "--r1") == 0) { w.spk.r1 = true; }
		else if (strcmp(a, "--page-only") == 0) { page_only = true; }
		else if (strcmp(a, "--seed") == 0) { seed = (uint32_t)strtoul(v, NULL, 0); i++; }
		else { scen = a; }
	}
	if (w.m.pipe_pairs < 1u || w.m.pipe_pairs > C3_QMAX) {
		fprintf(stderr, "--pipe 1..%d\n", C3_QMAX);
		return 2;
	}
	const c3_model_t tested = w.m;
	if (stage3_only) {
		w.m.lead_us    = 192u;
		w.m.pipe_pairs = 2u;
		w.m.grid_us    = 1u;
		w.m.lat_us     = 0u;
		w.m.even_only  = false;
	}
	/* "no-3-slot": the speaker allows 3-slot packets and then answers none of them. The stream has to reach it
	 * all the same, in 1-slot packets, after the engine has given the 3-slot ones up. */
	/* "no-3-slot-poll-ack": the same speaker, and it answers every POLL with ACK against the rule. Not one frame may
	 * be lost for that. */
	/* "no-3-slot-long": the same speaker for four seconds of stream. The engine tries the full size again after a
	 * while, finds the speaker as deaf as before and waits longer before the next try. */
	const bool poll_ack  = (strcmp(scen,"no-3-slot-poll-ack") == 0);
	const bool deaf_long = (strcmp(scen,"no-3-slot-long") == 0);
	const bool no_3_slot = poll_ack || deaf_long || (strcmp(scen,"no-3-slot") == 0);
	w.spk.deaf_to_3_slot = no_3_slot;
	w.spk.acks_polls     = poll_ack;
	/* "outage": 400 ms in which the speaker hears nothing at all. "busy-radio": the radio refuses 40 pairs in a
	 * row. Neither says anything about 3-slot packets, and the stream must go on in them afterwards. */
	const bool outage     = (strcmp(scen,"outage") == 0);
	const bool busy_radio = (strcmp(scen,"busy-radio") == 0);
	/* "slices": two stretches without an answer back to back, the first ending just as the engine asks whether the
	 * speaker is there (see slice_stage). The speaker takes 3-slot packets; the stream must stay in them. */
	const bool slices = (strcmp(scen,"slices") == 0);
	/* "3-slot-fade": half a second in which the speaker takes no 3-slot packet. The stream goes on in 1-slot
	 * packets and returns to 3-slot ones afterwards. */
	const bool fade = (strcmp(scen,"3-slot-fade") == 0);
	w.now_us        = 50000u;
	w.prng          = 0xC0FFEE11u;
	w.drop_pct      = 5u;  /* 5% random RF packet loss */
	w.coex_skip_pct = 4u;  /* 4% BLE scheduler preemption */
	w.bit_slip      = 1;   /* +1 bit crystal sampling offset */

	/* Configure the simulated Bluetooth Classic speaker */
	const uint8_t spk_mac[6] = {0x5C, 0xFB, 0x7C, 0x33, 0x44, 0x02};
	memcpy(w.spk.bd_addr, spk_mac, 6);
	br_bdaddr_to_parts(spk_mac, &w.spk.lap, &w.spk.uap, &w.spk.nap);
	w.spk.ulap              = br_ulap(w.spk.lap, w.spk.uap);
	w.spk.dac_sw            = br_syncword_from_lap(w.spk.lap);
	w.spk.clkn_offset_ticks = 0x00027410u;
	if (seed) {
		/* another speaker clock (so another page scan phase and channel) and another loss pattern */
		w.prng = 0xC0FFEE11u ^ (seed * 0x9E3779B9u);
		w.spk.clkn_offset_ticks = sim_rand32(&w) & 0x0FFFFFFFu;
	}

	br_platform_ops_t ops = {
		.ctx            = &w,
		.schedule_tx    = sim_sched_tx,
		.schedule_rx    = sim_sched_rx,
		.schedule_tx_rx = sim_sched_tx_rx,
		.cancel_all     = sim_cancel,
		.radio_caps     = sim_caps,
		.hci_to_host    = sim_hci_to_host,
		.now_us         = sim_now,
		.random         = sim_random,
		.timer_start    = sim_tstart,
		.timer_stop     = sim_tstop,
	};

	static uint64_t eng_mem[24576u / 8u];
	const uint8_t c6_seed[6] = {0x60, 0x55, 0xF9, 0x12, 0x34, 0x56};
	br_engine_t *eng = br_engine_init(eng_mem, sizeof(eng_mem), &ops, c6_seed);
	CHECK(eng != NULL, "br_engine_init");
	g_w   = &w;
	g_eng = eng;
	/* Local change: the speculative N=1 FHS is the engine default since 2026-11-27 (an N=1-only headset connects on the
	 * bench). This simulator holds one TX+RX pair at a time and its speaker scans in a fixed 11.25 ms window that the
	 * halved page-ID rate can miss forever, so its scenarios keep upstream's paging; they test what follows it. */
	CHECK(br_engine_set_spec_fhs(eng, spec), "speculative FHS as asked");
	CHECK(br_engine_set_page_ahead(eng, ahead), "page lookahead as asked");
	CHECK(br_engine_set_spec_adaptive(eng, adaptive), "adaptive speculative FHS as asked");
	br_engine_set_ks_ahead(eng, ks_ahead);
	br_engine_set_fast_pick(eng, fast_pick);

	/* Phase 1: Over-the-Air GIAC Inquiry -> Speaker discovery */
	const uint8_t hci_inq[] = {0x01, 0x01, 0x04, 0x05, 0x33, 0x8B, 0x9E, 0x04, 0x01};
	CHECK(hci_in(&w, eng,hci_inq, sizeof(hci_inq)), "Start Inquiry");
	pump_until(&w, eng, 8000u, &w.got_inq_complete);
	CHECK(w.got_inq_result && memcmp(w.found_bdaddr, spk_mac, 6) == 0,
	      "Speaker discovered over the air via GIAC Inquiry + FHS");

	/* Phase 2: Over-the-Air Page (using discovered BD_ADDR + clock_offset) -> FHS -> POLL -> Connected! */
	uint8_t hci_conn[17] = {0x01, 0x05, 0x04, 13u};
	memcpy(&hci_conn[4], w.found_bdaddr, 6);
	hci_conn[10] = 0x18u;
	hci_conn[11] = 0xCCu; /* DM1/DH1/DM3/DH3 */
	hci_conn[12] = 0x01u; /* R1 */
	hci_conn[13] = 0x00u;
	uint16_t clk_off_valid = (uint16_t)(w.found_clk_off | 0x8000u);
	hci_conn[14] = (uint8_t)(clk_off_valid & 0xFFu);
	hci_conn[15] = (uint8_t)((clk_off_valid >> 8) & 0xFFu);
	hci_conn[16] = 0x00u;

	if (stage3_only && !stream_only) {
		w.m = tested;
	}
	if (seed) {
		/* the host pages a while after the scan (the user picks a device, or reconnects a bonded one): without this
		 * gap the page starts right after the inquiry window the speaker answered in, next to its page scan window */
		w.now_us += sim_rand32(&w) % 1280000u;
	}
	const uint32_t page_from_us = w.now_us;
	for (int att = 0; att < attempts; att++) {
		/* --attempts: like a host, page again after a Page Timeout */
		w.got_conn_complete = false;
		CHECK(hci_in(&w, eng, hci_conn, sizeof(hci_conn)), "Start Create_Connection");
		pump_until(&w, eng, 8000u, &w.got_conn_complete);
		if (w.got_conn_complete && w.conn_status == 0x00u) {
			break;
		}
	}
	g_page_ms = (w.now_us - page_from_us) / 1000u;
	CHECK(w.got_conn_complete && w.conn_status == 0x00u && br_engine_get_state(eng) == BR_STATE_CONNECTED,
	      "ACL Connection established over the air");
	if (page_only) {
		printf("SIM PASS (page only)\n");
		c3_report(stdout);
		return 0;
	}

	/* Phase 3: LMP exchange + Atomic Baseband E0 Encryption Startup */
	const uint8_t kc_test[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
	memcpy(w.spk.kc_prime, kc_test, 16);
	uint8_t vs_enc[4 + 39];
	vs_enc[0] = 0x01u; vs_enc[1] = 0x31u; vs_enc[2] = 0xFCu; vs_enc[3] = 39u;
	vs_enc[4] = 'B'; vs_enc[5] = 'R'; vs_enc[6] = 'C'; vs_enc[7] = '6';
	vs_enc[8] = BR_VS_START_ENC;
	vs_enc[9] = 0x00u; vs_enc[10] = 0x0Bu;
	memset(&vs_enc[11], 0xA5, 16); /* EN_RAND */
	memcpy(&vs_enc[27], kc_test, 16);
	CHECK(hci_in(&w, eng,vs_enc, sizeof(vs_enc)), "Start E0 Encryption");
	pump_until(&w, eng, 500u, &w.got_enc_on);
	CHECK(w.got_enc_on && w.spk.enc_on, "Atomic E0 Encryption active in both directions");
	if (stream_only) {
		uint32_t refused_late = w.m.refused_late, refused_full = w.m.refused_full, aired = w.m.aired;
		w.m = tested;
		w.m.refused_late = refused_late;
		w.m.refused_full = refused_full;
		w.m.aired        = aired;
	}

	/* Phase 4: AFH Channel Map Switch */
	uint8_t vs_afh[4 + 18];
	vs_afh[0] = 0x01u; vs_afh[1] = 0x31u; vs_afh[2] = 0xFCu; vs_afh[3] = 18u;
	vs_afh[4] = 'B'; vs_afh[5] = 'R'; vs_afh[6] = 'C'; vs_afh[7] = '6';
	vs_afh[8] = BR_VS_SET_AFH;
	vs_afh[9] = 0x00u; vs_afh[10] = 0x0Bu;
	vs_afh[11] = 1u;
	memset(&vs_afh[12], 0xFF, 10);
	vs_afh[12] = 0x00u; /* Mask out channels 0..7 (Wi-Fi avoidance) */
	vs_afh[21] = 0x7Fu;
	CHECK(hci_in(&w, eng,vs_afh, sizeof(vs_afh)), "Schedule AFH");

	/* Phase 4b: "After a new connection ... the value shall be 1 slot" (Core Spec Vol 2 Part C 4.1.10). Until the
	 * host passes on that the peer allows more, a frame that would fit one DH3 goes out in 1-slot packets. Third
	 * sound trial, 2026-11-11: the engine sent DH3 without asking; the speaker answered none of them and the link
	 * timed out four seconds into the stream. */
	{
		uint8_t h4_acl[5 + 104];
		h4_acl[0] = BR_H4_ACL;
		h4_acl[1] = 0x00u;
		h4_acl[2] = 0x2Bu;
		h4_acl[3] = 104u;
		h4_acl[4] = 0u;
		h4_acl[5] = 100u;
		h4_acl[6] = 0u;
		h4_acl[7] = 0x41u;
		h4_acl[8] = 0x00u;
		memset(&h4_acl[9], 0x5A, 100u);
		CHECK(hci_in(&w, eng,h4_acl, sizeof(h4_acl)), "Queue a 104-byte frame before multi-slot is allowed");
		while (w.nocp_credits_returned < 1u) {
			bool never = false;
			pump_until(&w, eng, 4u, &never);
		}
		CHECK(w.spk.l2cap_pkts_rx == 1u, "the frame arrives whole");
		CHECK(w.spk.multislot_rx == 0u, "no 3-slot packet before the peer allows them");
		const uint8_t allow3[] = { 0x01u, 0x31u, 0xFCu, 0x06u, 'B', 'R', 'C', '6', BR_VS_SET_TX_SLOTS, 3u };
		CHECK(hci_in(&w, eng,allow3, sizeof(allow3)), "the host passes on LMP_max_slot 3");
	}
	const uint32_t credits0 = w.nocp_credits_returned;
	const uint32_t pkts0    = w.spk.l2cap_pkts_rx;
	const uint32_t bytes0   = w.spk.l2cap_bytes_rx;

	/* Phase 5: Stream 40 encrypted A2DP SBC media packets (~360 B each -> 3 DH3 fragments per L2CAP SDU)
	 * under 5% RF packet loss + 4% BLE preemption + 1-bit crystal slip! */
	uint32_t start_us = w.now_us;
	const uint32_t target_sdus = fade ? 200u : deaf_long ? 120u : 40u;
	uint32_t sent_sdus = 0u;
	bool busy_radio_done = false;
	bool slices_done     = false;
	bool fade_done       = false;
	uint32_t tail_from_us = 0u; /* the last 40 frames of the stream, for the rate the link ends at */
	uint32_t tail_bytes0  = 0u;
	while (w.nocp_credits_returned - credits0 < target_sdus) {
		uint32_t in_flight = sent_sdus - (w.nocp_credits_returned - credits0);
		while (sent_sdus < target_sdus && in_flight < 8u) {
			uint16_t l2_payload = 320u; /* e.g., 4 Joint-Stereo SBC frames + 13B RTP/AVDTP */
			uint16_t acl_len    = (uint16_t)(4u + l2_payload);
			uint8_t h4_acl[5 + 324];
			h4_acl[0] = BR_H4_ACL;
			h4_acl[1] = 0x00u;
			h4_acl[2] = 0x2Bu; /* handle 0x0B00 | PB=10 */
			h4_acl[3] = (uint8_t)(acl_len & 0xFFu);
			h4_acl[4] = (uint8_t)((acl_len >> 8) & 0xFFu);
			h4_acl[5] = (uint8_t)(l2_payload & 0xFFu);
			h4_acl[6] = (uint8_t)((l2_payload >> 8) & 0xFFu);
			h4_acl[7] = 0x41u;
			h4_acl[8] = 0x00u; /* CID 0x0041 */
			for (uint16_t i = 0; i < l2_payload; i++) {
				h4_acl[9u + i] = (uint8_t)((sent_sdus + i) & 0xFFu);
			}
			CHECK(hci_in(&w, eng,h4_acl, (uint16_t)(5u + acl_len)), "Queue A2DP SDU");
			sent_sdus++;
			in_flight++;
		}
		if (w.nocp_credits_returned - credits0 >= 10u && outage && !w.outage) {
			w.outage          = true;
			w.outage_from_us  = w.now_us;
			w.outage_until_us = w.now_us + 400000u;
		}
		if (w.nocp_credits_returned - credits0 >= 10u && busy_radio && !busy_radio_done) {
			busy_radio_done = true;
			w.refuse_left   = 40u;
		}
		if (w.nocp_credits_returned - credits0 >= 10u && slices && !slices_done) {
			slices_done   = true;
			w.slice_stage = 1u;
		}
		if (w.nocp_credits_returned - credits0 >= 10u && fade && !fade_done) {
			fade_done       = true;
			w.fade          = true;
			w.fade_until_us = w.now_us + 500000u;
		}
		if (tail_from_us == 0u && w.nocp_credits_returned - credits0 >= target_sdus - 40u) {
			tail_from_us = w.now_us;
			tail_bytes0  = w.spk.l2cap_bytes_rx;
		}
		bool never = false;
		pump_until(&w, eng, 1u, &never); /* small steps: the disturbances above start at the 10th credit */
	}
	uint32_t elapsed_us = w.now_us - start_us;
	double kbps = ((double)(w.spk.l2cap_bytes_rx - bytes0) * 8.0 * 1000.0) / (double)elapsed_us;

	const double tail_kbps = ((double)(w.spk.l2cap_bytes_rx - tail_bytes0) * 8.0 * 1000.0) /
	                         (double)(w.now_us - tail_from_us);

	CHECK(w.spk.l2cap_pkts_rx - pkts0 == target_sdus, "All encrypted L2CAP A2DP media SDUs delivered losslessly via ARQ");
	CHECK(w.spk.l2cap_bytes_rx - bytes0 == target_sdus * 320u, "Exact L2CAP media byte count");
	if (no_3_slot) {
		CHECK(w.spk.multislot_rx == 0u, "the deaf speaker took no 3-slot packet");
	} else {
		CHECK(w.spk.multislot_rx > 0u, "3-slot packets carry the stream once they are allowed");
	}
	br_link_diag_t ld;
	br_engine_get_link_diag(eng, &ld);
	if (deaf_long) {
		if (ld.tx_size_level != 1u || ld.tx_flushes != 2u) {
			fprintf(stderr, "size level %u, %u flush(es), %u strike(s), %u probe(s)\n", (unsigned)ld.tx_size_level,
					(unsigned)ld.tx_flushes, (unsigned)ld.size_strikes, (unsigned)ld.probes);
		}
		CHECK(ld.tx_size_level == 1u && ld.tx_flushes == 2u,
				"the full size is tried again once in four seconds, given up again, and the next try waits longer");
	} else if (no_3_slot) {
		CHECK(ld.tx_size_level == 1u, "3-slot packets given up for 1-slot ones, and no further");
	} else if (fade) {
		if (ld.tx_size_level != 0u || ld.tx_flushes == 0u || tail_kbps <= 200.0) {
			fprintf(stderr, "size level %u, %u flush(es), %u strike(s), %u probe(s), last 40 frames at %.1f kbps\n",
					(unsigned)ld.tx_size_level, (unsigned)ld.tx_flushes, (unsigned)ld.size_strikes,
					(unsigned)ld.probes, tail_kbps);
		}
		CHECK(ld.tx_flushes >= 1u, "3-slot packets are given up while the speaker takes none");
		CHECK(ld.tx_size_level == 0u, "and they are back once the speaker takes them again");
		CHECK(tail_kbps > 200.0, "the stream ends at the rate of 3-slot packets");
	} else {
		if (ld.tx_size_level != 0u || ld.tx_flushes != 0u) {
			fprintf(stderr, "size level %u, %u flush(es), %u strike(s), %u probe(s), %u pair(s) refused\n",
					(unsigned)ld.tx_size_level, (unsigned)ld.tx_flushes, (unsigned)ld.size_strikes,
					(unsigned)ld.probes, (unsigned)ld.pairs_refused);
		}
		CHECK(ld.tx_size_level == 0u && ld.tx_flushes == 0u,
				"a speaker that takes 3-slot packets keeps getting them, whatever else happens to the link");
	}
	if (busy_radio) {
		CHECK(ld.pairs_refused >= 40u, "the pairs the radio refused are counted");
	}
	if (outage) {
		br_gap_t gaps[BR_GAP_LOG];
		uint16_t missed = 0u;
		const uint8_t n = br_engine_take_gaps(eng, gaps, &missed);
		uint32_t longest = 0u;
		uint16_t pairs   = 0u;
		for (uint8_t i = 0; i < n; i++) {
			if (gaps[i].len_100us > longest) {
				longest = gaps[i].len_100us;
				pairs   = gaps[i].pairs;
			}
		}
		/* the outage starts at the 10th credit, which this event loop may see up to ~2 ms after the last pair that
		 * still got through: allow that much less than 400 ms */
		if (longest < 3980u || longest > 4300u) {
			fprintf(stderr, "%u gap(s), %u missed, longest %u.%u ms in %u pairs\n", (unsigned)n, (unsigned)missed,
					(unsigned)(longest / 10u), (unsigned)(longest % 10u), (unsigned)pairs);
		}
		CHECK(longest >= 3980u && longest <= 4300u, "the 400 ms outage is on record with its length");
		CHECK(pairs >= 50u, "and with the pairs that went unanswered in it");
		CHECK(br_engine_take_gaps(eng, gaps, &missed) == 0u, "a gap is handed out once");
	}
	fprintf(stderr, "throughput %.1f kbps\n", kbps);
	if (outage || busy_radio || slices) {
		CHECK(kbps > 100.0, "the stream picks up after the gap");
	} else if (!fade) {
		CHECK(kbps > (no_3_slot ? 60.0 : 260.0),
				"Sustained net A2DP throughput > 260 kbps (1-slot packets only: > 60) with 5% RF loss + 4% BLE coex");
	}

	br_diag_stats_t st;
	br_engine_get_stats(eng, &st);
	printf("SIM PASS%s: %u A2DP SDUs (%u B) over E0+AFH+DH3 in %.1f ms -> %.1f kbps net (retrans=%u, skipped=%u)\n",
			no_3_slot ? " (speaker deaf to 3-slot packets)" : outage ? " (400 ms outage)" :
			busy_radio ? " (radio refuses 40 pairs)" : slices ? " (two stretches without an answer)" :
			fade ? " (no 3-slot packets for 500 ms)" : "",
			(unsigned)(w.spk.l2cap_pkts_rx - pkts0), (unsigned)(w.spk.l2cap_bytes_rx - bytes0),
			(double)elapsed_us / 1000.0, kbps, (unsigned)st.tx_retrans, (unsigned)st.slots_skipped);
	c3_report(stdout);
	return 0;
}
