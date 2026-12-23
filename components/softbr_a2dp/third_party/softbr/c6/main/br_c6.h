/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Cyberdeck Soft-BR: ESP32-C6 adapter (libble_app.a, ESP-IDF 5.5.5) for the Bluetooth Classic
 * Basic Rate (1 Msps GFSK) baseband engine from br_ll/.
 *
 * Architecture: docs/bt-classic-soft-br.md.
 * Runs inside the controller's LL task via a static ble_npl_event (zero extra libble_app.a hooks,
 * zero BLE connection/buffer pool consumption, verify_hooks.py RESULT: PASS).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"

#include "br_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- API for slave_bt.c ---- */
int br_c6_init(void);
void br_c6_deinit(void);
/* H4 packet from host (h4[0] = type). Returns true if consumed exclusively by Soft-BR. */
bool br_c6_h2c(const uint8_t *h4, uint16_t len);
/* H4 packet from BLE controller to host. Returns true if consumed. */
bool br_c6_c2h(uint8_t *h4, uint16_t len);

/* Implemented in slave_bt.c */
int slave_bt_send_to_host(const uint8_t *h4, uint16_t len);

/* ---- Internal adapter interface (LL task only) ---- */
bool br_c6_on(void);
br_engine_t *br_c6_engine_ll(void);
void br_c6_live_mark(bool live);
/* Local change (peripheral role), for the radio interrupt: the engine, and a wake of the LL task for
 * br_c6_radio_service. */
br_engine_t *br_c6_engine_isr(void);
void br_c6_reply_kick_isr(void);
/* Local change: the peripheral role's counters (engine and radio) as text, for the bench. Any task. */
size_t br_c6_peripheral_text(char *out, size_t size);

/* br_c6_radio.c */
int br_c6_radio_init(void);
void br_c6_radio_reset(void);
int br_c6_schedule_tx(void *ctx, const br_radio_tx_req_t *req);
int br_c6_schedule_rx(void *ctx, const br_radio_rx_req_t *req);
int br_c6_schedule_tx_rx(void *ctx, const br_radio_tx_req_t *tx_req, const br_radio_rx_req_t *rx_req);
/* Local change (peripheral role): an RX slot whose answer the engine picks when it ends. */
int br_c6_schedule_rx_reply(void *ctx, const br_radio_rx_req_t *rx, const br_radio_tx_req_t *hint);
void br_c6_cancel_all(void *ctx);
void br_c6_radio_caps(void *ctx, br_radio_caps_t *out);
void br_c6_set_gauss_bt05(void *ctx, bool enable);
/* Local change: the scale br_c6_set_gauss_bt05 applies, 10..100 % (default 64, upstream's 164/256); a change takes
 * effect at the next page. br_c6_gauss_regs: factory and current values of the 4 filter words; returns scaled. */
void br_c6_set_gauss_pct(uint8_t pct);
uint8_t br_c6_get_gauss_pct(void);
bool br_c6_gauss_regs(uint32_t orig[4], uint32_t now[4]);
/* Local change: Classic modulation index registers (facts from ProgrammingAce/tab5-a2dp, see br_c6_radio.c):
 * on = filter byte for 0x600A20EC[31:24] and trim -8..+7 for 0x600A200C[11:8]; off = back to the values read before
 * the first change. Re-applied at every page. */
void br_c6_set_br_mod(bool on, uint8_t filt, int8_t trim);
void br_c6_br_mod_suspend(void);
void br_c6_get_br_mod(bool *on, uint32_t *trim_reg, uint32_t *filt_reg, uint32_t *trim_orig, uint32_t *filt_orig);
uint32_t br_c6_now_us(void *ctx);
/* Collects the RX slots whose scheduled end has passed and reports them to the engine: the controller does not
 * report the end of a raw RX item by itself. LL task only; br_c6_core.c calls it on every wake. */
void br_c6_radio_service(void);

/* br_c6_core.c: wakes the LL task after delay_us for br_c6_radio_service (replaces an earlier wake). LL task only. */
void br_c6_rx_timer_arm(uint32_t delay_us);

/* How an RX schedule item is filled in (br_c6_radio.c, insert_rx_slot). Only the first has run under the engine;
 * the bench probes of the self-test image compare all four on live packets. */
typedef enum {
	BR_RX_RECIPE_STOCK = 0,         /* no RX window in the link state, item word 7 = 0x000F0000 | sync window */
	BR_RX_RECIPE_WINDOW_SHORT_ITEM, /* RX window in the link state, word 7 = 255, item ends 1 tick after its start */
	BR_RX_RECIPE_WINDOW,            /* RX window in the link state, word 7 = 255, item ends with the window */
	BR_RX_RECIPE_WORD7,             /* no RX window, word 7 = 255, item ends with the window */
	BR_RX_RECIPE_COUNT
} br_c6_rx_recipe_t;
/* The recipe for the engine's RX slots from now on. LL task only. */
void br_c6_radio_set_rx_recipe(uint8_t recipe);
/* Slots that wait for an ID packet: with the short limit on the packet length (true, the default) or without it,
 * waiting for the baseband to finish the bytes the sync word asks for. LL task only; bench comparison. */
void br_c6_radio_set_id_rx_limit(bool limit);

/* Where the LL task is inside the adapter; kept across a chip reset. */
enum {
	BR_AT_IDLE = 0,     /* outside the adapter */
	BR_AT_ADAPTER,      /* in br_c6_radio.c, outside the calls below */
	BR_AT_SCHED_INSERT, /* in r_ble_lll_sched_insert */
	BR_AT_SCHED_DELETE, /* in r_ble_lll_sched_delete_by_sm_num_and_type */
	BR_AT_PHY_DISABLE,  /* in r_ble_phy_disable */
	BR_AT_ENGINE,       /* in the engine's TX/RX completion handler */
};
typedef struct {
	uint32_t magic;
	uint32_t ll_tick;      /* controller clock at the last br_c6_radio_service pass */
	uint32_t esp_us;       /* esp_timer at the same moment (low 32 bits) */
	uint32_t service_runs;
	uint32_t tx_done;
	uint8_t  where;        /* BR_AT_* */
} br_c6_last_t;
/* The record the previous run left (false: none, or the reset did not keep the memory). */
bool br_c6_radio_prev_last(br_c6_last_t *out);
/* The same record straight from the kept memory, before br_c6_radio_init has taken it. */
bool br_c6_radio_kept_last(br_c6_last_t *out);

/* Radio adapter counters (LL task): scheduler inserts, executed slots and the last captured RX for bench tests. */
typedef struct {
	uint32_t insert_ok;
	uint32_t insert_fail;
	uint32_t insert_late;  /* items not given to the scheduler: their start was too close or had passed */
	uint32_t tx_done;
	uint32_t rx_done;
	uint32_t rx_captured;  /* RX slots with bytes received after the access address */
	uint32_t skipped;      /* slots the scheduler skipped or pre-empted */
	uint32_t cap_seq;      /* bumps on every capture below */
	int8_t   cap_rssi;
	uint8_t  cap_len;
	uint8_t  cap_hdr;
	uint8_t  cap_chan;
	uint8_t  cap_raw[16];
	int32_t  cap_late_us;  /* its time stamp minus the slot boundary the engine asked for */
	uint32_t rx_collected; /* RX slots taken back by br_c6_radio_service after their end */
	uint32_t rx_overrun;   /* of those: still on the air 600 us past the end, radio stopped */
	uint32_t retired;      /* slots given up for good (the baseband kept pointing at them) */
	uint32_t service_runs; /* br_c6_radio_service passes */
	uint32_t rx_not_due;   /* of those: looks at an RX slot that could not be taken back yet */
	uint32_t rx_timer_arms;
	uint32_t rx_stamp_only; /* RX slots with a reception time stamp but no bytes after the access address */
	uint32_t rx_linked;    /* looks at an ended RX slot whose item the controller still had in its queue */
	uint32_t slot_linked;  /* free slots passed over for the same reason when a new item was built */
	uint32_t no_slot;      /* local change, voice: items not built, every slot busy or still linked */
	/* Local change (peripheral role) */
	uint32_t end_irqs;     /* END interrupts taken by phy_hook */
	uint32_t reply_armed;  /* answers let go at the time they were queued for */
	uint32_t reply_moved;  /* answers sent at another time by a restart of the timeline */
	uint32_t reply_late;   /* answers without enough time left */
	uint32_t reply_refused; /* answer items the scheduler did not take: the window ran without one */
	uint32_t reply_no_end; /* RX slots whose END interrupt never came */
	uint32_t reply_isr_max_us; /* longest time from the END interrupt to an answer on its way */
	uint32_t reply_long_max_us; /* the same after a window for 3-slot packets */
	uint32_t rx_long;      /* windows for 3-slot packets */
	uint32_t reply_early;  /* 1-slot packets answered from inside such a window (early_look) */
	uint32_t reply_early_max_us; /* longest early look */
	/* Local change 2026-12-19: windows with the access address on other offsets of the central's sync word */
	uint32_t rx_offset;    /* windows at an offset other than 0 and 8 (bytes moved back by br_frame_from_offset) */
	uint32_t rx_cut;       /* windows whose length byte asks for more than a 3-slot packet: cut at the packet's end */
	uint32_t reply_cut;    /* 3-slot packets answered by such a cut */
	uint32_t reply_cut_max_us; /* longest cut */
	uint8_t  k_long, len_long, k_short, len_short; /* the offsets in use for the last central */
} br_c6_radio_stats_t;
#ifdef SOFTBR_C6_OFFSET_PROBE
/* Local change: bench probe of the offsets (docs/re/c6-slave-timing.md "Offsets"): windows for 3-slot packets take the
 * access address at offset g_br_force_k (0xFF: as chosen), every g_br_force_every-th one; counts per offset. */
extern volatile uint8_t g_br_force_k;
extern volatile uint8_t g_br_force_every;
typedef struct { uint32_t windows, synced, len_seen, head3, head1, cut, answered, late; uint8_t len; } br_c6_off_stat_t;
extern br_c6_off_stat_t g_br_off_stat[BR_OFFSET_MAX + 1u];
#endif
void br_c6_radio_get_stats(br_c6_radio_stats_t *out);
/* Times an executed Soft-BR item was not handed back to the controller's recycle pass because the baseband still
 * pointed at it (br_c6_radio.c, r_ble_lll_sched_pop_executed_sch). LL task. */
uint32_t br_c6_radio_pop_held(void);

#if CONFIG_CYBERDECK_BR_SELFTEST
/* Bench probes of the raw schedule items (self-test image only, LL task). */
typedef struct {
	uint8_t  idx;
	bool     is_tx;
	bool     probe;
	bool     hw_current; /* the baseband's state register points at this slot's item */
	uint32_t late_us;    /* time past the slot's scheduled end */
	uint32_t sch0;       /* schedule item word 0 (next item, flags) */
	uint32_t sch_flags;  /* schedule item bytes 52..55 (list bookkeeping) */
	uint32_t sch_off;    /* the slot's schedule item, as the 20-bit offset the baseband uses */
	uint32_t hw_cur;
	uint32_t hw_state;
} br_c6_stuck_t;
/* First busy slot that is 20 ms or more past its scheduled end: br_c6_radio_service did not take it back. */
bool br_c6_st_stuck(br_c6_stuck_t *out);
/* Step 1: collect an item the baseband has finished, or ask the scheduler to drop one still running.
 * Step 2: radio stop, the slot is retired. Returns true when the slot is free again. */
bool br_c6_st_force(uint8_t idx, uint8_t step, uint16_t *deleted);
/* A lone RX item 3 ms + start_in_us from now, built with the given br_c6_rx_recipe_t; the engine is not told about
 * it, its result waits for br_c6_st_probe_pop. 0 = queued. */
int br_c6_st_lone_rx(uint8_t probe_no, uint8_t recipe, uint8_t chan_1mhz, uint32_t access_addr, uint16_t dur_us,
		uint32_t start_in_us, bool id_only);
typedef struct {
	uint8_t  probe;
	uint8_t  recipe;
	bool     held;     /* the baseband still ran the item 600 us past its end: the radio was stopped */
	bool     skipped;  /* the scheduler never ran it, or it was stopped */
	uint32_t status;   /* RX buffer +12 after the window (0x00FFFFFF before it) */
	uint32_t stamp;    /* RX buffer +16 after the window (0 before it) */
	uint32_t data[2];  /* RX buffer +28 .. +35: the eight bytes after the access address (0 before the window) */
} br_c6_probe_t;
/* Oldest probe result not read yet. */
bool br_c6_st_probe_pop(br_c6_probe_t *out);
#endif

#ifdef SOFTBR_C6_PROBE
/* Local change: bench probes of the peripheral role's timing (docs/re/c6-slave-timing.md section 11 and "Probe
 * results"), built only with -DSOFTBR_C6_PROBE=1. Commands run in the LL task; events come from the radio interrupt
 * and from the collection of probe slots. */
enum { BR_PR_RX = 1, BR_PR_TX, BR_PR_PROC, BR_PR_FREE, BR_PR_STATS, BR_PR_LATE, BR_PR_DIRECT };
enum { BR_PR_EV_END = 1, BR_PR_EV_RX, BR_PR_EV_TX, BR_PR_EV_REPLY, BR_PR_EV_WATCH };
typedef struct {
	uint8_t  op;
	uint8_t  chan;
	uint8_t  cap;         /* RX: longest packet taken after the length byte (ls[2]); 0: 255 */
	uint8_t  reply;       /* RX: 0 none; 1 TX started from the END interrupt by the fast restart; 2 scheduler insert
	                       * from the END interrupt */
	bool     end_irq;     /* RX/TX: END interrupt unmasked for the item */
	uint8_t  tx_len;      /* TX: 0 an ID packet, else a DH1 with this many payload bytes (up to 27) */
	uint16_t arg;         /* PROC: insert processing time in us */
	uint32_t aa;          /* RX: access address */
	uint64_t sw;          /* TX / reply: sync word */
	uint32_t start_in;    /* RX: window start (anchor) from now; TX: sch[11] from now */
	uint32_t win;         /* RX: window in us */
	int32_t  reply_at;    /* RX with reply: Classic start of the reply relative to the RX stamp; LATE: the change
	                       * this many us before the first bit of the BLE frame (sch[11] + 91) */
	uint8_t  late;        /* LATE: 1 header (ARQN 0 to 1), 2 TX item turned into an RX item, 3 another packet
	                       * (a NULL in place of the DH1), 4 nothing */
	uint8_t  seq;
	bool     timed;       /* RX: word 0 bit 22 clear, as the controller's own RX items have it */
	uint8_t  chain;       /* RX: a TX item queued behind the window at tx_at; the END interrupt then 1 leaves it
	                       * alone, 2 writes the other packet into it, 3 turns it into an RX item; 4, 5: a blank
	                       * item is queued (5: 300 us late) and the interrupt makes it the packet at tx_at; 6, 7:
	                       * a TX item without its TX-ready bit, which the interrupt sets in 7; 8: queued 300 us
	                       * late, the interrupt restarts the timeline at it */
	uint32_t tx_at;       /* RX with chain: Classic start of the queued packet, controller clock */
	uint32_t at;          /* RX: window start on the controller clock instead of start_in (0: start_in) */
	uint32_t watch_to;    /* RX: after the insert, watch the buffer until this time with interrupts off and note when
	                       * its bytes change (0: no); an event BR_PR_EV_WATCH each */
} br_c6_pr_cmd_t;
typedef struct {
	int32_t  rc;
	uint8_t  slot;
	uint8_t  slot2;
	uint32_t now;         /* clock when the LL task ran the command */
	uint32_t sch11, word2, sch12;
} br_c6_pr_out_t;
typedef struct {
	uint8_t  kind;        /* BR_PR_EV_* */
	uint8_t  slot;
	uint8_t  hdr, len;
	uint32_t t;           /* clock at the event */
	uint32_t latch;       /* END latch 0x600A1938 */
	uint32_t state;       /* 0x600A1900 */
	uint32_t stamp;       /* RX buffer +16 */
	uint32_t status;      /* RX buffer +12 */
	uint32_t a, b, c, d;  /* kind-specific */
	uint8_t  data[8];     /* RX buffer +28.. */
} br_c6_pr_ev_t;
/* BR_PR_DIRECT (P9, P10): one reception through the nRF52-style registers at 0x600A1000 with the controller idle.
 * cmd: chan, aa, cap = N bytes after the access address (PCNF1 STATLEN and MAXLEN, PCNF0 0: no length field),
 * win = how long to wait for a packet (us), arg = TIFS for an answer (SHORTS DISABLED_TXEN; 0: none), late bit 0 = the
 * controller's own PCNF (LFLEN 8, S0 1) instead, bit 1 = BCC 64 with ADDRESS_BCSTART. */
typedef struct {
	uint32_t ev_t[12];    /* clock at each event seen, in order */
	uint8_t  ev[12];      /* 0x00 READY .. by register offset / 4: 0x40 READY, 0x41 ADDRESS, 0x42 PAYLOAD, 0x43 END,
	                       * 0x44 DISABLED, 0x4a BCMATCH */
	uint8_t  n_ev;
	uint8_t  written;     /* bytes of the RX buffer changed from the fill (0xA5) */
	uint8_t  data[16];    /* the RX buffer from its start */
	uint32_t state_before, state_after, tifs_read, bcc_read, pcnf0_read, pcnf1_read, int0_st, int1_st;
	uint32_t t0;          /* system timer (us) at RXEN; ev_t are on it too */
	uint32_t clk0, clk1;  /* the BLE clock at RXEN and at the end */
	uint32_t en0, en1;    /* INT0 / INT1 enables found */
	uint32_t storm;       /* radio interrupts in the 2 ms after (more than 500: the enables were taken away) */
	uint32_t storm_st0, storm_st1, storm_ev[5]; /* INT0, INT1 status and EVENTS 0x100..0x110 at the first one */
} br_c6_pr_direct_t;
extern br_c6_pr_direct_t g_br_pr_direct;
/* Runs cmd in the LL task and waits for it (up to 100 ms). */
int br_c6_pr_exec(const br_c6_pr_cmd_t *cmd, br_c6_pr_out_t *out);
bool br_c6_pr_ev_pop(br_c6_pr_ev_t *out);
void br_c6_pr_ll(void);     /* the LL task's part (br_c6_core.c) */
void br_c6_probe_kick(void); /* br_c6_core.c: wakes the LL task for br_c6_pr_ll */
void br_c6_probe_main(void); /* the probe sequence (br_c6_probe.c), from the example's main task */
#endif

/* Local change: the engine's page handshake counters since start (all zero before the engine exists). Read from
 * another task without a lock: a diagnostic, a count may be one step behind. */
void br_c6_get_page_progress(br_page_progress_t *out);
void br_c6_reset_page_timing(void);
/* Local change: br_engine_set_tx_knobs / br_engine_get_knobs on the running engine (false: no engine, or not idle). */
bool br_c6_set_tx_knobs(br_tx_mode_t tx_mode, bool gauss_bt05, bool id_ends_with_sync, bool blind_poll);
bool br_c6_get_knobs(br_knobs_t *out);
bool br_c6_set_fast_fhs(bool on);
bool br_c6_set_fast_win(uint16_t win_us);
bool br_c6_set_spec_fhs(bool on);
void br_c6_set_fast_pick(bool on); /* br_engine_set_fast_pick on the running engine; no engine yet: nothing */

#ifdef __cplusplus
}
#endif
