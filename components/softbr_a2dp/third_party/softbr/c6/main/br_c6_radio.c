/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Cyberdeck Soft-BR: ESP32-C6 Mode-0 Raw 1M GFSK Radio Adapter for Bluetooth Classic (br_ll/).
 *
 * All offsets, bitmasks, and calling conventions verified directly against ESP-IDF 5.5.5
 * libble_app.a (dtm_hal.c.o, ble_lll_mmgmt.c.o, ble_lll_sched.c.o, ble_lll.c.o).
 * Zero binary symbol hooks required; zero BLE connection/buffer pool blocks consumed.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gptimer.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "br_c6.h"
#include "br_c6_timing.h"
#include "softbr_features.h"
#include "br_fast.h"

static const char *TAG = "br_c6_radio";

/* Local change (peripheral role): code the radio interrupt runs, while the flash cache may be off. */
#define BR_C6_ISR_CODE IRAM_ATTR

/* ---- Verified controller symbols from libble_app.a ---- */
extern void *r_ble_lll_mmgmt_global_block_malloc(uint16_t size);
extern int r_ble_lll_sched_insert(void *sch, void *conflict_cb, void *cb_arg);
extern void r_ble_lll_sched_delete_by_sm_num_and_type(uint16_t sm_num, uint8_t sched_type, uint16_t *out_cnt);
extern uint32_t r_ble_lll_timer_current_tick_get(void);
extern void r_ble_phy_disable(void);

extern uint8_t *ble_lll_mmgmt_env_p;
extern uint32_t *ble_lll_module_env_p;
extern const uint8_t *ble_lll_sched_env_p;
/* Local change (peripheral role): the radio interrupt's first hook and the fast restart of the timeline
 * (docs/re/c6-slave-timing.md sections 4 and 8c). */
extern uint8_t *ble_phy_module_env_p;
extern void r_ble_lll_sched_run(void);
extern void r_priv_sdk_config_insert_proc_time_set(uint16_t us);

/* ---- Verified HP-SRAM descriptor & buffer offsets ---- */
#define DESC_DATA         8u
#define TXD_HDR           16u
#define TXD_LEN           17u
#define TXD_PAYLOAD       18u

/* Third hardware run, 2026-11-10: the baseband rewrites the status word at the end of every RX window, packet or
 * not (6494 of 6494 windows, the bytes from +28 untouched, the same RSSI byte in all of them). So the status word
 * does not show a reception. The bytes after the access address do: they are cleared before each window. */
#define RXD_STATUS        12u /* u32, rewritten at the end of every window */
#define RXD_RSSI          15u /* s8: hardware RSSI in dBm (dtm_hal_rxProcess+0x1a) */
#define RXD_STAMP         16u /* u32: reception time stamp (ble_lll_scan.c.o reads it as one) */
#define RXD_CLEARED_BYTES 20u /* +16 .. +35, cleared before each window */
#define RXD_HDR           28u /* first byte after the access address */
#define RXD_LEN           29u
#define RXD_PAYLOAD       30u
#define RXD_PAYLOAD_MAX   274u /* bytes from RXD_PAYLOAD to the end of the 304-byte buffer */
#define RX_STATUS_EMPTY   0x00FFFFFFu

#define BR_SCHED_TYPE     5u
#define BR_SM_NUM_BASE    0x00F0u
#define BR_SLOT_COUNT     8u

/* Baseband registers, read only. Second hardware run, 2026-11-10: after a raw RX item the state register has bit 31
 * clear and its low 20 bits still point at the item. */
#define BR_HW_SCH_CUR     0x600A18FCu /* schedule item handed to the baseband (dtm_hal_schedEvent+0x16e) */
#define BR_HW_SCH_STATE   0x600A1900u /* bit 31: an item is active (r_ble_phy_isr+0x108) */
/* Local change (peripheral role): radio interrupt 0 and the clock (docs/re/c6-slave-timing.md 1.2, 1.3). */
#define BR_INT0_EN        0x600A1304u
#define BR_INT0_CLR       0x600A1308u
#define BR_INT0_ST        0x600A130Cu
#define BR_INT0_END       (1u << 3)   /* end of a packet, TX or RX */
#define BR_HW_CLOCK       0x600A1924u /* the controller's 1 us clock */
#define BR_HW_END_LATCH   0x600A1938u /* time of the last packet end (ble_single_tx_rx_transition) */
#define BR_PHY_HOOK_OFF   64u         /* r_ble_phy_isr calls the function stored here first */
#define BR_LS5_TX_READY   (1u << 26)  /* link state word 5 */
#define BR_SCH_PAD_US     50u         /* the scheduler writes word 2, the item's hardware start, as sch[11] + 50 */
#define BR_REG(a)         (*(volatile uint32_t *)(uintptr_t)(a))

/* Raw RX items do not come back by themselves: the baseband runs and ends them, but the stock radio interrupt does
 * not report the end of a type-5 item, so the recycle callback is never called (docs/bt-classic-soft-br.md,
 * section 5). br_c6_radio_service collects every RX slot once its scheduled end has passed. */
/* Fourth hardware run, 2026-11-10: BR_RX_RECIPE_STOCK with a 112 us search for the access address heard nothing in
 * five 60 ms windows; searching for the whole window it received a packet in 48 of 48. Nobody has measured yet when
 * a Classic answer arrives relative to its slot, so every RX slot opens this early and searches until its end. To
 * be narrowed once trace 0xBF has shown the arrival times. */
#define BR_RX_EARLY_US    100u
/* Shortest RX slot, from the slot boundary. The engine queues the next pair when a slot is reported, so with its
 * 220 us slots for ID answers a page sent a pair every 1.25 ms and the next TX item started about 0.2 ms after the
 * RX item ended. Runs 8 to 13: 190 pages of a speaker that a computer reached in under 2 s got no answer, while
 * inquiries, whose 500 us slots give a pair every 2.5 ms, found it every time. A public project built on this
 * firmware measured that the modem silently drops a TX set up too soon after an RX window. With this floor a page
 * runs at the pace of an inquiry; the real minimum gap has not been measured. */
#define BR_RX_MIN_US      500u
/* Longest packet the baseband takes in a slot that waits for an ID packet. The byte it reads as the length comes
 * from the sync word (bits 40..47) and can ask for 255 bytes of noise after the 68 bits of the ID, which would
 * still be on the air when the answer to that ID is due. A public project built on this firmware measured that
 * the baseband gives up at once when the length is over this limit and that the bytes after the access address
 * are in the buffer all the same; 4 is the value it used. Not seen on our hardware yet. */
#define BR_RX_ID_MAX_LEN  4u
#define BR_RX_REPLY_ID_LEN 1u /* Local change: peripheral's scan windows (br_c6_schedule_rx_reply) */
#define BR_RX_SETTLE_US   40u  /* after the scheduled end, before the RX buffer is read */
#define BR_RX_EMPTY_US    60u  /* after the search of a window for a 3-slot answer: does the baseband still hold it? */
/* An item goes to the controller's scheduler only while its start is at least this far ahead. The engine hands
 * pairs over earlier than that (br_engine.c, pair_built_in_time); this is the last check before a closed-source
 * scheduler that hangs in its queue walk when it is given an item whose start has passed (second sound trial,
 * 2026-11-10; reproduced on purpose in hardware run 20: a 3-slot TX item 1000 us late, a hang within seconds). */
/* Local change: the scheduler itself refuses an item whose start is 100 us ahead or less (probe P1, 2026-12-16: all
 * of 24 refused at 20 to 80 us, none of 24 at 120 us and more), so this was 40 and is now above that limit. */
#define BR_INSERT_MIN_US  110u
#define BR_STOCK_INSERT_US 100u /* Local change: the scheduler's own limit (priv_config_opts + 44) */
#define BR_REPLY_INSERT_US 40u  /* Local change: reply items, with that limit lowered (insert_close) */
#define BR_REPLY_RETIRE_US 20u /* Local change: an answer item that is not needed starts this soon and is over */
#define BR_REPLY_IDLE_US  100u  /* Local change: reserved for an answer item that waits behind a scan window */
#define BR_REPLY_EARLY_US 80u   /* Local change: a reply item's receiver is on this long before its window */
/* Local change (peripheral role), measured 2026-12-16 (docs/re/c6-slave-timing.md, "Probe results"). */
/* RX time stamp: end of the access address + 4 us, so packet start + 40 by the modem's numbers. With 40 the answers
 * started 3.1 us late on the air (sniffer, 72 exchanges, sd 0.8 us), whether from the stamp or from the TX: 43. */
#define BR_STAMP_US       43u
#define BR_TIMED_SEARCH   139u /* an RX item without word 0 bit 22 starts its search this long after sch[11] */
#define BR_SYNC_TAIL_US   48u  /* a packet that starts at the end of the window has synchronised this much later */
#define BR_REPLY_SLACK_US 8    /* an answer queued this close to its time keeps the time it was queued for */
#define BR_REPLY_ARM_US   8    /* the TX-ready bit is read when the item starts (word 2): set it this long before */
/* Windows for 3-slot packets correlate sync word bits 8..39, one byte on: the length byte is then bits 48..55, which
 * our own addresses make 196 to 203 (br_hop.h). The stamp comes 8 us later. The bytes land in the buffer while the
 * packet is on the air, the first one 49 us after its start, or 57 here, and one every 8 us (probe P11). */
#define BR_LONG_SHIFT     8u
#define BR_LAND_BASE_US   49u  /* Local change: with the access address at offset k the first byte lands at P + 49 + k */
#define BR_CUT_US         1626u /* Local change: a 3-slot packet is over this long after its start (a DM3, 1500 bits) */
#define BR_CUT_LAND_US    16u  /* and its last byte in the buffer this much later */
#define BR_CUT_RAW        197u /* bytes after the engine's length byte a 3-slot packet needs (BR_RX_LEN_3SLOT) */
#define BR_LAND_WATCHED   64u  /* bytes after the access address that are cleared before such a window */
#define BR_EARLY_US       385u /* the early look comes this long after the expected packet start */
#define BR_EARLY_HAVE_US  382u /* a full 1-slot packet is in the buffer this long after its start */
#define BR_EARLY_RAW      40u  /* its bytes after the engine's length byte (BR_RX_LEN_1SLOT) */
#define BR_EV3_RAW        42u  /* local change, voice: an EV3's (BR_RX_LEN_EV3), 16 us longer on the air */
#define BR_EARLY_HAVE_EV3_US (BR_EARLY_HAVE_US + 16u)
/* Local change, Secure Connections: a DM1 and a DM3 with a MIC, up to the last bit of the payload (BR_RX_LEN_1SLOT_MIC,
 * BR_RX_LEN_3SLOT_MIC), are over this much later */
#define BR_MIC_RAW        46u
#define BR_CUT_MIC_RAW    203u
#define BR_EARLY_MIC_US   48u
#define BR_CUT_MIC_US     47u
#define BR_EARLY_GUESS_US 24u  /* and the early look comes this much sooner than that, to have an answer ready (early_look) */
#define BR_RESTART_US     62   /* ble_single_tx_rx_transition restarts the timeline at least 58 us before word 2 */
#define BR_REPLY_LOST_US  2600u /* no END interrupt this long after the window (the length byte can ask for 2040 us) */
#define BR_RX_LINKED_US   500u /* the controller still has the item in its queue: look again this much later */
#define BR_QUEUE_MAX      24u  /* more items than this in the controller's queue: taken for a damaged queue */
#define BR_RX_RECHECK_US  100u /* the baseband still holds the item: look again this much later */
#define BR_RX_OVERRUN_US  600u /* still held this long after the end: stop the radio, report the slot as skipped */
/* The same for a slot that waits for an ID packet: the length byte comes from the sync word and can ask for 255
 * bytes (2040 us) after the ID. Sixth hardware run: five page attempts with the short length limit below saw no
 * answer at all, not even a time stamp, so the other way is kept for comparison: no limit, wait for the end. */
#define BR_RX_ID_OVERRUN_US 2300u

typedef struct {
	bool     allocated;
	bool     busy;
	bool     cancelled;
	bool     is_tx;
	bool     probe;     /* bench probe (self-test image): completion is counted, the engine is not told */
	bool     held;      /* RX: the baseband still ran the item when br_c6_radio_service took it back */
	bool     id_only;   /* RX: the slot waits for an ID packet */
	bool     parked;    /* the executed item waits at the head of the controller's queue: its recycle pass was
	                     * told not to take it yet (r_ble_lll_sched_pop_executed_sch below) */
	bool     end_irq;   /* the item's END interrupt is unmasked (sch[6] bit 3): phy_hook sees its packet end */
	/* peripheral role: an RX slot and the TX slot queued behind it for the answer (br_c6_schedule_rx_reply) */
	bool     reply;
	uint8_t  mate;           /* RX: index of its TX slot; BR_NO_MATE: none */
	volatile bool go;        /* RX: both items are queued, the interrupt may answer */
	volatile bool ended;     /* the END interrupt came: RX packet or empty window over, TX packet sent */
	volatile bool armed;     /* TX: the interrupt let the packet go */
	volatile bool late;      /* RX: the interrupt had an answer and no time left for it (late_tag) */
	volatile uint32_t late_tag;
	uint16_t tx_lead;        /* TX: how long before its anchor the packet's frame starts */
	uint8_t  shift;          /* RX: correlates sync word bits shift..shift+31 (0..BR_OFFSET_MAX, br_pick_offsets) */
	uint8_t  sw_32;          /* RX, shifted: sync word bits 32..39, part of the access address then */
	uint8_t  long_len;       /* RX, shifted or looked at: the length byte to expect */
	bool     long_win;       /* RX: a window for 3-slot packets */
	bool     ev3;            /* RX: local change, voice: a window for an EV3 (k_ev3, the early look waits for it) */
	bool     mic;            /* RX: local change, Secure Connections: a window for packets with a MIC */
	bool     look;           /* RX: the early look runs for it (all long windows, short ones that are too long) */
	bool     cut;            /* RX, long: its length byte asks for more than a 3-slot packet: cut at the packet's end */
	volatile bool cutting;   /* RX: ind for the cut (BR_CUT_RAW bytes) */
	uint64_t sync_word;      /* RX: the central's, for br_frame_from_offset */
	uint32_t expect;         /* RX, looked at: expected packet start */
	volatile bool early;     /* RX, looked at: ended by the early look or the cut; early_ts: the packet's start */
	volatile uint32_t early_ts;
	uint8_t  probe_no;
	uint8_t  frame[BR_RAW_BUF_MAX + 4u]; /* RX: the bytes moved back from another offset, in the engine's framing */
	uint8_t  recipe;    /* RX: br_c6_rx_recipe_t the item was built with */
	uint8_t  idx;
	uint8_t  chan;
	uint16_t sm_num;
	uint32_t slot_tag;
	uint32_t end_tick;  /* scheduled end (sch+48) */
	uint32_t anchor_tick; /* RX: the slot boundary the engine asked for */
	uint32_t due_tick;  /* RX: when br_c6_radio_service looks at the slot */

	uint32_t *ls;       /* 120 B Link State in 0x408xxxxx */
	uint32_t *sch;      /*  72 B Schedule Item in 0x408xxxxx */
	uint8_t  *user_blk; /*  36 B standalone user block (user_blk[20] = 0x02) */
	uint8_t  *tx_hdr;   /*  16 B TX buffer header */
	uint8_t  *tx_buf;   /* 288 B TX payload buffer */
	uint8_t  *rx_hdr;   /*  16 B RX buffer header */
	uint8_t  *rx_buf;   /* 304 B RX payload buffer */
	uint8_t  *dummy_hdr;/*  16 B dummy header at ls+108 */
} br_hw_slot_t;

#define BR_NO_MATE 0xFFu
static br_hw_slot_t s_slots[BR_SLOT_COUNT];
static bool s_slots_ready;
static uint8_t s_next_slot;
static gptimer_handle_t s_early_tmr;            /* Local change: the early look into a 3-slot window */
static volatile uint8_t s_early_idx = BR_NO_MATE; /* the slot it is set for */
static volatile bool s_early_cut;                 /* Local change: the timer's next call is the cut, not the look */
#ifdef SOFTBR_C6_OFFSET_PROBE
volatile uint8_t g_br_force_k = 0xFFu;
volatile uint8_t g_br_force_every = 4u;
br_c6_off_stat_t g_br_off_stat[BR_OFFSET_MAX + 1u];
static uint32_t s_force_n;
#endif
#if SOFTBR_WITH_INCOMING
static bool cut_now(br_hw_slot_t *s, br_engine_t *eng, uint32_t t); /* in IRAM: see the definitions */
static void cut_arm(br_hw_slot_t *s);
#endif

static br_c6_radio_stats_t s_rstats;
/* Local change 2026-12-19: the offsets for the central of the link (br_pick_offsets), worked out once per sync word and
 * for packets with and without a MIC */
static const br_offsets_t *offsets_of(uint64_t sw, uint16_t max_len)
{
	static uint64_t last_sw;
	static bool last_mic;
	static br_offsets_t last;
	const bool mic = br_rx_len_mic(max_len);
	if (sw != last_sw || mic != last_mic) {
		br_pick_offsets_for(sw, max_len, &last);
		last_sw  = sw;
		last_mic = mic;
		s_rstats.k_long    = last.has_long ? last.k_long : 0xFFu;
		s_rstats.len_long  = last.len_long;
		s_rstats.k_short   = last.k_short;
		s_rstats.len_short = last.len_short;
	}
	return &last;
}
static uint8_t s_rx_recipe = BR_RX_RECIPE_STOCK; /* what the engine's RX slots are built with */
/* ID-only slots take packets of BR_RX_ID_MAX_LEN bytes at most. Off: with the limit the modem delivers one byte
 * of the answer, which the engine does not accept as a match yet (run 15), without it the whole sync word tail. */
static bool s_id_rx_limit = false;

/* What the LL task was doing when the chip was last reset, kept across the reset: the third hardware run stopped
 * answering the host at the same point of the second inquiry twice and left nothing behind. */
#define BR_LAST_MAGIC 0x42524C53u /* 'BRLS' */
static RTC_NOINIT_ATTR br_c6_last_t s_rtc_last;
static br_c6_last_t s_prev_last; /* the previous run's record, read once at start */

static void last_mark(uint8_t where)
{
	s_rtc_last.where = where;
}

#if CONFIG_CYBERDECK_BR_SELFTEST
#define BR_PROBE_RING 8u
static br_c6_probe_t s_probes[BR_PROBE_RING];
static uint8_t s_probe_w;
static uint8_t s_probe_r;
#endif

/* Saved factory 1M Gaussian filter coefficients at 0x600A20E0..0x600A20EC.
 * br_c6_set_gauss_bt05 scales them by 0.64 on the assumption that this turns LE's modulation index (about 0.5) into
 * Classic's (0.28 to 0.35, Core Spec Vol 2 Part A 3.1). Hardware run 22 (2026-11-11): with the scale on, a paged
 * computer gave no ID answer in 12 rounds; without it, 10 connections in 11 rounds. Whether the scaled values spoil
 * the transmitter or the receiver (which may share them) is not known. The knob stays off. */
#define BB_GAUSS_1M_BASE 0x600A20E0u
static bool s_gauss_saved;
static bool s_gauss_scaled;
static uint32_t s_gauss_orig[4];

static void br_c6_recycle_cb(void *sch_ptr, void *ls_ptr, uint8_t sm_num);
static void rearm_rx_timer(void);
static void hook_install(void);
/* Local change: a slot of the peripheral role; none without it (SOFTBR_WITH_INCOMING 0) */
#define SLOT_REPLY(s) (SOFTBR_WITH_INCOMING != 0 && (s)->reply)
static void early_init(void);
static void reply_recycled(br_hw_slot_t *s, bool skipped);
static void reply_service(void);
#ifdef SOFTBR_C6_PROBE
static void pr_on_collect(br_hw_slot_t *s, bool skipped);
#endif

static uint32_t BR_C6_ISR_CODE sched_lead_us(void)
{
	if (ble_lll_sched_env_p != NULL) {
		uint32_t lead = (uint32_t)(*ble_lll_sched_env_p);
		if (lead >= 80u && lead <= 400u) {
			return lead;
		}
	}
	return 91u; /* Local change: what the scheduler's environment says on this chip (read 2026-12-16); was 192 */
}

/* True while the controller can still reach the slot's schedule item: it is the item handed to the baseband, or it
 * is in the controller's queue (head at the scheduler environment + 4, word 0 of each item holds the offset of the
 * next one; r_ble_lll_sched_check_remaining_entries walks it that way from the radio interrupt).
 * Fifth hardware run, 2026-11-10: the chip was reset by the interrupt watchdog inside that walk, three times at the
 * same point of an inquiry. The walk has no end when an item is in the queue twice, and the adapter put one there
 * whenever it built a new item in a slot the controller had not let go of: an ended RX slot is taken back by
 * time, not by a report from the controller. A slot is therefore not reused while this is true. */
static bool controller_links(const br_hw_slot_t *s)
{
	const uint32_t off = (uint32_t)(uintptr_t)s->sch & 0x000FFFFFu;
	if ((*(volatile uint32_t *)(uintptr_t)BR_HW_SCH_CUR & 0x000FFFFFu) == off) {
		return true;
	}
	if (ble_lll_sched_env_p == NULL) {
		return false;
	}
	bool linked = false;
	const UBaseType_t key = portSET_INTERRUPT_MASK_FROM_ISR(); /* the radio interrupt takes items off the queue */
	uint32_t item  = *(const uint32_t *)(ble_lll_sched_env_p + 4u) & 0x000FFFFFu;
	uint32_t steps = 0u;
	while (item != 0u && !linked) {
		if (item == off || ++steps > BR_QUEUE_MAX) {
			linked = true;
		} else {
			item = *(const uint32_t *)(uintptr_t)(0x40800000u | item) & 0x000FFFFFu;
		}
	}
	portCLEAR_INTERRUPT_MASK_FROM_ISR(key);
	return linked;
}

#ifdef SOFTBR_C6_QCHECK
/* Local change, debug only (-DSOFTBR_C6_QCHECK=1): the controller's queue is walked after every insert; at the first
 * item that links to itself or to an item seen before, the last operations and the queue are printed and the chip
 * stops, before the radio interrupt would walk the queue for ever. */
#include "esp_rom_sys.h"
#define QC_RING 48u
static struct { uint32_t t; uint8_t op, slot; int16_t rc; uint32_t head, cur, st, a, b; } s_qc[QC_RING];
static uint32_t s_qc_n;

static void BR_C6_ISR_CODE qc_log(uint8_t op, uint8_t slot, int rc, uint32_t a, uint32_t b)
{
	const uint32_t i = __atomic_fetch_add(&s_qc_n, 1u, __ATOMIC_RELAXED) % QC_RING;
	s_qc[i].t = BR_REG(BR_HW_CLOCK);
	s_qc[i].op = op;
	s_qc[i].slot = slot;
	s_qc[i].rc = (int16_t)rc;
	s_qc[i].head = *(const uint32_t *)(ble_lll_sched_env_p + 4u);
	s_qc[i].cur = BR_REG(BR_HW_SCH_CUR);
	s_qc[i].st = BR_REG(BR_HW_SCH_STATE);
	s_qc[i].a = a;
	s_qc[i].b = b;
}

static void qc_check(const char *where)
{
	uint32_t seen[16];
	uint32_t n = 0u;
	uint32_t item = *(const uint32_t *)(ble_lll_sched_env_p + 4u) & 0x000FFFFFu;
	bool bad = false;
	while (item != 0u && !bad && n < 16u) {
		for (uint32_t i = 0; i < n; i++) {
			bad = bad || seen[i] == item;
		}
		seen[n++] = item;
		item = *(const uint32_t *)(uintptr_t)(0x40800000u | item) & 0x000FFFFFu;
	}
	if (!bad) {
		return;
	}
	(void)portSET_INTERRUPT_MASK_FROM_ISR();
	const uint32_t *env = (const uint32_t *)(const void *)ble_lll_sched_env_p;
	esp_rom_printf("QC cycle after %s at %u: env %08x %08x %08x hw cur %08x st %08x next %08x lock %08x\n", where,
			BR_REG(BR_HW_CLOCK), env[1], env[2], env[3], BR_REG(BR_HW_SCH_CUR), BR_REG(BR_HW_SCH_STATE),
			BR_REG(0x600A1904u), BR_REG(0x600A190Cu));
	for (uint8_t i = 0; i < BR_SLOT_COUNT; i++) {
		const br_hw_slot_t *s = &s_slots[i];
		esp_rom_printf("QC slot %u %08x busy %d reply %d tx %d ended %d armed %d parked %d w0 %08x w2 %u s %u e %u w10 "
				"%08x b52 %08x\n", i, (unsigned)(uintptr_t)s->sch, s->busy, s->reply, s->is_tx, s->ended,
				s->armed, s->parked, s->sch[0], s->sch[2], s->sch[11], s->sch[12], s->sch[10], s->sch[13]);
	}
	for (uint32_t k = (s_qc_n > QC_RING) ? s_qc_n - QC_RING : 0u; k < s_qc_n; k++) {
		const uint32_t i = k % QC_RING;
		esp_rom_printf("QC %u op %u slot %u rc %d head %08x cur %08x st %08x a %u b %u\n", s_qc[i].t, s_qc[i].op,
				s_qc[i].slot, s_qc[i].rc, s_qc[i].head, s_qc[i].cur, s_qc[i].st, s_qc[i].a, s_qc[i].b);
	}
	abort();
}
#else
#define qc_log(op, slot, rc, a, b) ((void)0)
#define qc_check(where) ((void)0)
#endif

static bool alloc_one_slot(uint8_t idx)
{
	br_hw_slot_t *s = &s_slots[idx];
	memset(s, 0, sizeof(*s));
	s->idx    = idx;
	s->sm_num = (uint16_t)(BR_SM_NUM_BASE + idx);

	s->user_blk  = (uint8_t *)r_ble_lll_mmgmt_global_block_malloc(36u);
	s->ls        = (uint32_t *)r_ble_lll_mmgmt_global_block_malloc(120u);
	s->sch       = (uint32_t *)r_ble_lll_mmgmt_global_block_malloc(72u);
	s->tx_hdr    = (uint8_t *)r_ble_lll_mmgmt_global_block_malloc(16u);
	s->tx_buf    = (uint8_t *)r_ble_lll_mmgmt_global_block_malloc(288u);
	s->rx_hdr    = (uint8_t *)r_ble_lll_mmgmt_global_block_malloc(16u);
	s->rx_buf    = (uint8_t *)r_ble_lll_mmgmt_global_block_malloc(304u);
	s->dummy_hdr = (uint8_t *)r_ble_lll_mmgmt_global_block_malloc(16u);

	if (!s->user_blk || !s->ls || !s->sch || !s->tx_hdr ||
	    !s->tx_buf || !s->rx_hdr || !s->rx_buf || !s->dummy_hdr) {
		return false;
	}

	memset(s->user_blk, 0, 36u);
	memset(s->ls, 0, 120u);
	memset(s->sch, 0, 72u);
	memset(s->tx_hdr, 0, 16u);
	memset(s->tx_buf, 0, 288u);
	memset(s->rx_hdr, 0, 16u);
	memset(s->rx_buf, 0, 304u);
	memset(s->dummy_hdr, 0, 16u);

	/* Standalone user_blk: bit 1 (0x02) at +20 = rxbuffer_reuse_unapply so precheck is a no-op */
	s->user_blk[20] = 0x02u;

	/* Link TX and RX descriptors to their HP-SRAM buffers */
	*(uint16_t *)s->tx_hdr = (uint16_t)(255u << 3);
	*(uint32_t *)(s->tx_hdr + DESC_DATA) = (uint32_t)((uintptr_t)s->tx_buf & 0x000FFFFFu);
	*(uint32_t *)(s->rx_hdr + DESC_DATA) = (uint32_t)((uintptr_t)s->rx_buf & 0x000FFFFFu);

	/* Initialize Link State (ls) exactly as r_ble_lll_mmgmt_alloc_link_state + dtm_hal_allocMemory */
	uint8_t *lsb = (uint8_t *)s->ls;
	if (ble_lll_mmgmt_env_p != NULL) {
		uint32_t env_off = (uint32_t)(((uintptr_t)ble_lll_mmgmt_env_p + 20u) & 0x000FFFFFu);
		*(uint32_t *)(lsb + 76u) = (*(uint32_t *)(lsb + 76u) & 0xFFF00000u) | env_off;
	}
	*(void **)(lsb + 88u)  = s->sch;
	*(void **)(lsb + 92u)  = s->rx_hdr;
	*(void **)(lsb + 100u) = s->rx_hdr;
	*(void **)(lsb + 96u)  = s->tx_hdr;
	*(void **)(lsb + 104u) = s->tx_hdr;
	*(void **)(lsb + 108u) = s->dummy_hdr;
	*(void **)(lsb + 112u) = s->user_blk;

	/* Initialize Schedule Item (sch) exactly as r_ble_lll_mmgmt_alloc_sch + dtm_hal_allocMemory */
	uint8_t *schb = (uint8_t *)s->sch;
	schb[2] |= 0x30u;
	schb[20] = 0u;
	uint32_t mod_timing = (ble_lll_module_env_p != NULL) ? (ble_lll_module_env_p[5] & 0xFFDF7FFFu) : 0u;
	s->sch[6] = mod_timing | 0x18000000u;
	s->sch[0] = (s->sch[0] & 0xFFF00000u) | 0x00100000u;
	s->sch[1] = (s->sch[1] & 0xFF000000u) | ((uint32_t)((uintptr_t)s->ls & 0x000FFFFFu));
	*(uint16_t *)(schb + 32u) = s->sm_num;
	schb[53] = BR_SCHED_TYPE;
	*(void **)(schb + 64u) = (void *)br_c6_recycle_cb;
	*(uint32_t *)(schb + 68u) = 0u;

	s->allocated = true;
	return true;
}

int br_c6_radio_init(void)
{
	if (s_slots_ready) {
		return 0;
	}
	for (uint8_t i = 0; i < BR_SLOT_COUNT; i++) {
		if (!alloc_one_slot(i)) {
			ESP_LOGE(TAG, "Failed to allocate HP-SRAM slot %u for Soft-BR", i);
			return -1;
		}
	}
	s_prev_last = s_rtc_last;
	memset(&s_rtc_last, 0, sizeof(s_rtc_last));
	s_rtc_last.magic = BR_LAST_MAGIC;
	hook_install(); /* Local change: the END interrupt (peripheral role) */
	early_init();
	s_slots_ready = true;
	return 0;
}

bool br_c6_radio_prev_last(br_c6_last_t *out)
{
	if (out == NULL || s_prev_last.magic != BR_LAST_MAGIC) {
		return false;
	}
	*out = s_prev_last;
	return true;
}

bool br_c6_radio_kept_last(br_c6_last_t *out)
{
	if (out == NULL || s_rtc_last.magic != BR_LAST_MAGIC) {
		return false;
	}
	*out = s_rtc_last;
	return true;
}

void br_c6_radio_set_id_rx_limit(bool limit)
{
	s_id_rx_limit = limit;
}

void br_c6_radio_set_rx_recipe(uint8_t recipe)
{
	if (recipe < BR_RX_RECIPE_COUNT) {
		s_rx_recipe = recipe;
	}
}

void br_c6_radio_reset(void)
{
	if (!s_slots_ready) {
		return;
	}
	br_c6_cancel_all(NULL);
	br_c6_set_gauss_bt05(NULL, false);
}

static br_hw_slot_t *acquire_free_slot(void)
{
	if (!s_slots_ready) {
		return NULL;
	}
	/* In turn, not first-free: a slot the adapter has just collected or freed is used again last, so a report the
	 * controller still sends for its previous item finds it idle and is ignored. */
	for (uint8_t n = 0; n < BR_SLOT_COUNT; n++) {
		br_hw_slot_t *s = &s_slots[(uint8_t)((s_next_slot + n) % BR_SLOT_COUNT)];
		if (s->allocated && !s->busy) {
			if (controller_links(s)) {
				s_rstats.slot_linked++;
				continue;
			}
			s->busy      = true;
			s->cancelled = false;
			s->probe     = false;
			s->parked    = false;
			s->reply     = false;
			s->mate      = BR_NO_MATE;
			s->go        = false;
			s->ended     = false;
			s->armed     = false;
			s->late      = false;
			s->shift     = 0u;
			s->early     = false;
			s->long_win  = false;
			s->ev3       = false;
			s->mic       = false;
			s->look      = false;
			s->cut       = false;
			s->cutting   = false;
			s_next_slot  = (uint8_t)((s->idx + 1u) % BR_SLOT_COUNT);
			return s;
		}
	}
	s_rstats.no_slot++;
	return NULL;
}

static void BR_C6_ISR_CODE prep_common_ls(br_hw_slot_t *s, uint32_t access_addr, bool is_tx, uint8_t rx_max_len)
{
	uint32_t *ls = s->ls;
	/* ls[0]: bit 31 = active, bits 27:20 = 0xFF, bit 28 = 0 (hardware BLE whitening OFF!) */
	ls[0] = 0x8FF00000u | ((uint32_t)(((uintptr_t)s->tx_hdr + 4u) & 0x000FFFFFu));
	/* ls[1]: TX power index 11 (~+9 dBm) */
	ls[1] = (ls[1] & 0xF00FFFFFu) | (11u << 20);
	/* ls[2]: RX descriptor + 4, longest packet taken in bits 27:20 */
	ls[2] = ((uint32_t)rx_max_len << 20) | ((uint32_t)(((uintptr_t)s->rx_hdr + 4u) & 0x000FFFFFu));
	/* ls[5]: bit 27 always set, bit 26 set for TX ready */
	ls[5] = is_tx ? ((ls[5] & 0xF3FFFFFFu) | 0x0C000000u)
		      : ((ls[5] & 0xF3FFFFFFu) | 0x08000000u);
	/* ls[9]: dummy 24-bit BLE CRC init */
	ls[9] = (ls[9] & 0xFF000000u) | 0x00555555u;
	/* ls[10]: coexistence PTI = 15 (highest priority over Wi-Fi) */
	ls[10] = (ls[10] & 0xFFFF0000u) | 0x000000FFu;
	ls[11] = 0u;
	ls[12] = access_addr;
	s->user_blk[20] = 0x02u;
}

static bool starts_too_soon(uint32_t start_tick, uint32_t min_us)
{
	return (int32_t)(start_tick - r_ble_lll_timer_current_tick_get()) < (int32_t)min_us;
}

/* Local change (peripheral role): an insert closer to its start than the scheduler takes by default. Its limit is
 * lowered for this call only, so the controller's own items keep theirs. Probe P1, 2026-12-16: with the limit at 10,
 * 48 of 48 TX items inserted 20 to 400 us ahead went out on time; the insert takes 11 us. */
static int insert_close(uint32_t *sch)
{
	r_priv_sdk_config_insert_proc_time_set(BR_REPLY_INSERT_US - 10u);
	const int rc = r_ble_lll_sched_insert(sch, NULL, NULL);
	r_priv_sdk_config_insert_proc_time_set(BR_STOCK_INSERT_US);
	return rc;
}

static void mod_reapply(void);

/* Item word 6 is the item's interrupt mask (1 = masked, INT0 bit numbers). Local change: END unmasked only for the
 * items whose packet end phy_hook has to see. */
static void set_end_irq(br_hw_slot_t *s, bool on)
{
	s->end_irq = on;
	s->sch[6]  = on ? (s->sch[6] & ~BR_INT0_END) : (s->sch[6] | BR_INT0_END);
}

/* What the slot's TX item sends. The baseband reads the length and the bytes late: a whole packet replaced 40 us
 * after the first bit of its frame still went out as the new one (probe P3, 2026-12-16). */
static void BR_C6_ISR_CODE load_tx_packet(br_hw_slot_t *s, const br_radio_tx_req_t *req)
{
	s->ls[9] = (s->ls[9] & 0xFF000000u) | (req->crc_preset_set ? (req->crc_preset & 0x00FFFFFFu) : 0x00555555u);
	s->tx_buf[TXD_HDR] = req->tx_hdr;
	s->tx_buf[TXD_LEN] = req->tx_len;
	if (req->tx_len > 0u) {
		memcpy(&s->tx_buf[TXD_PAYLOAD], req->tx_payload, req->tx_len);
	}
	*(uint16_t *)s->tx_hdr = (uint16_t)((uint16_t)req->tx_len << 3);
}

/* Fills the slot's TX item for req; returns its start (sch[11]). Local change: split from insert_tx_slot so that
 * the radio interrupt can build a reply item. */
static uint32_t BR_C6_ISR_CODE build_tx_item(br_hw_slot_t *s, const br_radio_tx_req_t *req)
{
	s->is_tx    = true;
	s->slot_tag = req->slot_tag;
	s->chan     = req->chan_1mhz;

	prep_common_ls(s, req->access_addr, true, 0xFFu);
	load_tx_packet(s, req);

	uint32_t lead         = sched_lead_us();
	uint32_t air_start_us = req->anchor_us - (uint32_t)req->lead_us;
	uint32_t start_tick   = air_start_us - lead;
	/* Exact 1 Msps BLE frame duration: 1B preamble + 4B AA + 2B HDR/LEN + tx_len + 3B CRC24 */
	uint32_t air_dur_us   = (uint32_t)(10u + (uint32_t)req->tx_len) * 8u;
	uint32_t end_tick     = air_start_us + air_dur_us;
	s->end_tick           = end_tick;

	uint32_t *sch = s->sch;
	uint8_t *schb = (uint8_t *)sch;

	sch[0]  = 0x00100000u;
	schb[2] = (uint8_t)((schb[2] & ~0x50u) | 0x10u); /* Single TX */
	sch[1]  = (sch[1] & 0xFF000000u) | ((uint32_t)((uintptr_t)s->ls & 0x000FFFFFu));
	sch[4]  = 0x00100000u; /* PHY 1M = rate 0 in bits 31:28 */
	sch[5]  = (sch[5] & 0xFFFF8000u) | (((uint32_t)(req->chan_1mhz & 0x7Fu)) << 8) | 0x7Fu;
	sch[7]  = 0x000F0001u;
	sch[10] = 0u;
	sch[11] = start_tick;
	sch[2]  = start_tick;
	sch[12] = end_tick;
	*(uint16_t *)(schb + 32u) = s->sm_num;
	schb[52] = 0u;
	schb[53] = BR_SCHED_TYPE;
	schb[54] = 0u;
	schb[55] = 0u;
	sch[15]  = 0u;
	*(void **)(schb + 64u) = (void *)br_c6_recycle_cb;
	*(uint32_t *)(schb + 68u) = 0u;
	return start_tick;
}

static int insert_tx_slot(br_hw_slot_t *s, const br_radio_tx_req_t *req, uint32_t *out_end_us)
{
	mod_reapply(); /* Local change: the controller writes the factory deviation back (see mod_write) */
	const uint32_t start_tick = build_tx_item(s, req);
	set_end_irq(s, false);
	if (starts_too_soon(start_tick, BR_INSERT_MIN_US)) {
		s_rstats.insert_late++;
		s->busy = false;
		return -1;
	}
	last_mark(BR_AT_SCHED_INSERT);
	const int rc = r_ble_lll_sched_insert(s->sch, NULL, NULL);
	last_mark(BR_AT_ADAPTER);
	if (rc != 0) {
		s_rstats.insert_fail++;
		s->busy = false;
		return -1;
	}
	s_rstats.insert_ok++;
	if (out_end_us) {
		*out_end_us = s->end_tick;
	}
	return 0;
}

/* Local change: cap = the longest packet the baseband takes (ls[2] bits 20..27), end_irq = END interrupt unmasked
 * (peripheral role). insert_rx_slot keeps what the central's slots always had. */
static int insert_rx_item(br_hw_slot_t *s, const br_radio_rx_req_t *req, uint32_t min_start_tick, uint8_t recipe,
		uint8_t cap, bool end_irq, bool timed)
{
	s->is_tx    = false;
	s->held     = false;
	s->id_only  = req->id_only;
	s->recipe   = recipe;
	s->slot_tag = req->slot_tag;
	s->chan     = req->chan_1mhz;
	if (!SLOT_REPLY(s) && !req->id_only && req->sync_word != 0u && br_rx_len_long(req->max_len)) {
		/* Local change: a window for a packet of up to 3 slots, of the inquiry or for the peripheral's answer: the access
		 * address at the offset whose length byte is long enough (br_pick_offsets). Nothing follows at a set time (the
		 * engine queues the next pair when this one is reported), so the reception may last as long as that byte says. */
		const br_offsets_t *of = offsets_of(req->sync_word, req->max_len);
		if (of->has_long) {
			s->shift     = of->k_long;
			s->sync_word = req->sync_word;
		}
	}

	prep_common_ls(s, s->shift ? (uint32_t)(req->sync_word >> s->shift) : req->access_addr, false, cap);
	set_end_irq(s, end_irq);

	*(uint32_t *)(s->rx_buf + RXD_STATUS) = RX_STATUS_EMPTY;
	memset(s->rx_buf + RXD_STAMP, 0, RXD_CLEARED_BYTES);
	if (s->look) {
		memset(s->rx_buf + RXD_HDR, 0, BR_LAND_WATCHED);
	}

	uint32_t lead = sched_lead_us();
	/* Open the correlator before the nominal slot boundary, clamped cleanly after the preceding TX end */
	uint32_t air_start = req->anchor_us - (SLOT_REPLY(s) ? BR_REPLY_EARLY_US : BR_RX_EARLY_US);
	uint32_t start_tick = air_start - lead;
	if (min_start_tick != 0u && (int32_t)(start_tick - min_start_tick) < 0) {
		start_tick = min_start_tick;
		air_start  = start_tick + lead;
	}
	/* Local change: allow_short (fast FHS knob) skips the 500 us floor so the page answer is collected in time for an
	 * FHS at N=1 (the next master slot, as the spec has it); the floor stays for everything else. */
	uint32_t max_dur  = (req->allow_short || req->max_duration_us > BR_RX_MIN_US) ? req->max_duration_us
	                                                                              : BR_RX_MIN_US;
	uint32_t end_tick = req->anchor_us + max_dur;
	/* Item word 7, low half: how long the baseband looks for the access address, in us, counted from the item's
	 * start, which is the scheduler's lead before the radio is on the air. The whole slot. Runs eight and nine
	 * counted it from the air start: the 500 us inquiry slots still reached past the answer (it is found 43 us
	 * after the slot boundary), the 220 us slots that wait for an ID answer to a page ended a lead earlier and
	 * heard none of 44 pages, while a computer connected to the same speaker in 2 s. */
	uint32_t search   = (end_tick - start_tick) + 32u;
	if (end_irq && !timed) {
		/* Local change: with word 0 bit 22 the item listens as soon as it is loaded, whatever its word 2 says, and
		 * counts the search from there (probe 2026-12-16: empty windows ended 112 us + search after the insert) */
		search = end_tick - r_ble_lll_timer_current_tick_get();
	}
	if (min_start_tick != 0u && !end_irq && !req->id_only) {
		/* local change: a short 3-slot packet before it, or a window for a 3-slot answer */
		search = s->shift != 0u ? br_c6_search_long_us(min_start_tick, req->anchor_us)
		                        : br_c6_search_us(search, min_start_tick, req->anchor_us);
	}
	if (SLOT_REPLY(s)) {
		/* Local change (peripheral role): the search and the item end with the last packet start the engine waits
		 * for; a packet heard before that runs on to its own end (probes 2026-12-16). */
		end_tick = req->anchor_us + req->rx_sync_win_us + BR_SYNC_TAIL_US + s->shift;
		search   = end_tick - (start_tick + BR_TIMED_SEARCH);
	}
	uint16_t sync_win = (search > 0xFFFFu) ? 0xFFFFu : (uint16_t)search;
	s->end_tick       = end_tick;
	s->anchor_tick    = req->anchor_us;
	s->due_tick       = end_tick + (SLOT_REPLY(s) ? BR_REPLY_LOST_US : BR_RX_SETTLE_US);
	if (s->shift != 0u && min_start_tick != 0u && !end_irq) {
		/* local change: a window for a 3-slot answer that heard no sync word is over with its search, 1.1 ms before the
		 * end of the packet that did not come: looked at then, and the next poll goes 2 slots sooner */
		s->due_tick = start_tick + search + BR_RX_EMPTY_US;
	}

	uint32_t *sch = s->sch;
	uint8_t *schb = (uint8_t *)sch;

	sch[0]  = 0x00100000u;
	schb[2] = (uint8_t)((schb[2] & ~0x50u) | (timed ? 0u : 0x40u)); /* Single RX */
	sch[1]  = (sch[1] & 0xFF000000u) | ((uint32_t)((uintptr_t)s->ls & 0x000FFFFFu));
	sch[4]  = 0x00100000u; /* PHY 1M = rate 0 */
	sch[5]  = (sch[5] & 0xFFFF8000u) | (((uint32_t)(req->chan_1mhz & 0x7Fu)) << 8) | 0x7Fu;
	/* Three fields decide how the baseband runs an RX item. BR_RX_RECIPE_STOCK is what this adapter always wrote;
	 * no packet has been received with it on hardware. The others take the values a public project built on this
	 * firmware measured receiving Classic packets inside a vendor test (DTM) session: the link state's RX window
	 * in us from the item start (0 = listen until a packet), 255 in item word 7, and the item's end one tick
	 * after its start. Which of them matter for an item the stock scheduler runs is what the bench probes ask. */
	const bool win = (recipe == BR_RX_RECIPE_WINDOW || recipe == BR_RX_RECIPE_WINDOW_SHORT_ITEM);
	s->ls[11] = win ? (end_tick - start_tick) : 0u;
	sch[7]  = (recipe == BR_RX_RECIPE_STOCK) ? ((0x000Fu << 16) | (uint32_t)sync_win) : 255u;
	sch[10] = 0u;
	sch[11] = start_tick;
	sch[2]  = start_tick;
	sch[12] = (recipe == BR_RX_RECIPE_WINDOW_SHORT_ITEM) ? start_tick + 1u : end_tick;
	*(uint16_t *)(schb + 32u) = s->sm_num;
	schb[52] = 0u;
	schb[53] = BR_SCHED_TYPE;
	schb[54] = 0u;
	schb[55] = 0u;
	sch[15]  = 0u;
	*(void **)(schb + 64u) = (void *)br_c6_recycle_cb;
	*(uint32_t *)(schb + 68u) = 0u;

	(void)air_start;
	if (starts_too_soon(start_tick, SLOT_REPLY(s) ? BR_REPLY_INSERT_US : BR_INSERT_MIN_US)) {
		s_rstats.insert_late++;
		s->busy = false;
		return -1;
	}
	last_mark(BR_AT_SCHED_INSERT);
	qc_log(11, s->idx, 0, sch[11], sch[12]);
	const int rc = SLOT_REPLY(s) ? insert_close(sch) : r_ble_lll_sched_insert(sch, NULL, NULL);
	qc_log(1, s->idx, rc, sch[11], sch[12]);
	qc_check("rx insert");
	last_mark(BR_AT_ADAPTER);
	if (rc != 0) {
		s_rstats.insert_fail++;
		s->busy = false;
		return -1;
	}
	s_rstats.insert_ok++;
	rearm_rx_timer();
	return 0;
}

static int insert_rx_slot(br_hw_slot_t *s, const br_radio_rx_req_t *req, uint32_t min_start_tick, uint8_t recipe)
{
	return insert_rx_item(s, req, min_start_tick, recipe, (req->id_only && s_id_rx_limit) ? BR_RX_ID_MAX_LEN : 0xFFu,
			false, false);
}

/* Recycle callback invoked by r_ble_lll_process_dequeued_sch in the LL task */
static void IRAM_ATTR br_c6_recycle_cb(void *sch_ptr, void *ls_ptr, uint8_t sm_num)
{
	(void)ls_ptr;
	if (sm_num < (uint8_t)BR_SM_NUM_BASE || sm_num >= (uint8_t)(BR_SM_NUM_BASE + BR_SLOT_COUNT)) {
		return;
	}
	br_hw_slot_t *s = &s_slots[sm_num - (uint8_t)BR_SM_NUM_BASE];
	if (s->sch != (uint32_t *)sch_ptr || !s->busy) {
		return;
	}

	if (SLOT_REPLY(s)) {
		reply_recycled(s, (((const uint8_t *)s->sch)[55] & 0x02u) != 0u); /* Local change: peripheral role */
		return;
	}
	const bool was_cancelled = s->cancelled;
	const bool is_tx         = s->is_tx;
	const uint32_t tag       = s->slot_tag;
	const uint8_t *schb      = (const uint8_t *)s->sch;
	const bool skipped       = (schb[55] & 0x02u) != 0u;

	br_radio_rx_ind_t rx_ind;
	uint8_t rx_copy[256];
	if (!was_cancelled && !is_tx) {
		memset(&rx_ind, 0, sizeof(rx_ind));
		rx_ind.skipped = skipped;
		if (!skipped && *(const uint32_t *)(s->rx_buf + RXD_HDR) != 0u) {
			rx_ind.sync_matched = true;
			rx_ind.rssi_dbm     = *(const int8_t *)(s->rx_buf + RXD_RSSI);
			rx_ind.rx_hdr       = s->rx_buf[RXD_HDR];
			rx_ind.rx_len       = s->rx_buf[RXD_LEN];
			/* Local change: the stamp the adapter already compares with anchor_tick (cap_late_us), for the engine's
			 * page timing (br_page_progress_t t_*). */
			rx_ind.rx_timestamp_us = *(const uint32_t *)(s->rx_buf + RXD_STAMP);
			if (rx_ind.rx_timestamp_us != 0u) {
				rx_ind.rx_timestamp_us -= s->shift; /* the access address of a shifted window ends that much later */
			}
			uint16_t cap_len    = rx_ind.rx_len;
			if (cap_len > sizeof(rx_copy)) {
				cap_len = sizeof(rx_copy);
			}
			if (cap_len > 0u) {
				memcpy(rx_copy, &s->rx_buf[RXD_PAYLOAD], cap_len);
			}
			rx_ind.raw_payload = rx_copy;
			rx_ind.raw_len     = cap_len;
			if (s->shift != 0u) { /* local change: back into the framing of bits 0..31 */
				const uint16_t q = (uint16_t)(2u + (cap_len < RXD_PAYLOAD_MAX ? cap_len : RXD_PAYLOAD_MAX));
				const uint16_t n = br_frame_from_offset(s->sync_word, s->shift, &s->rx_buf[RXD_HDR], q, s->frame,
						(uint16_t)sizeof(s->frame));
				rx_ind.rx_hdr      = s->frame[0];
				rx_ind.rx_len      = s->frame[1];
				rx_ind.raw_payload = &s->frame[2];
				rx_ind.raw_len     = (uint16_t)(n > 2u ? n - 2u : 0u);
			}
			s_rstats.rx_captured++;
			s_rstats.cap_seq++;
			s_rstats.cap_rssi = rx_ind.rssi_dbm;
			s_rstats.cap_len  = rx_ind.rx_len;
			s_rstats.cap_hdr  = rx_ind.rx_hdr;
			s_rstats.cap_chan = s->chan;
			s_rstats.cap_late_us = (int32_t)(*(const uint32_t *)(s->rx_buf + RXD_STAMP) - s->anchor_tick);
			memset(s_rstats.cap_raw, 0, sizeof(s_rstats.cap_raw));
			memcpy(s_rstats.cap_raw, rx_copy, cap_len < sizeof(s_rstats.cap_raw) ? cap_len : sizeof(s_rstats.cap_raw));
		}
	}
	if (!was_cancelled && !is_tx && !skipped && *(const uint32_t *)(s->rx_buf + RXD_HDR) == 0u &&
	    *(const uint32_t *)(s->rx_buf + RXD_STAMP) != 0u) {
		s_rstats.rx_stamp_only++;
	}
	if (!was_cancelled) {
		if (skipped) {
			s_rstats.skipped++;
		} else if (is_tx) {
			s_rstats.tx_done++;
		} else {
			s_rstats.rx_done++;
		}
	}

	const bool was_probe = s->probe;
#ifdef SOFTBR_C6_PROBE
	if (was_probe) {
		pr_on_collect(s, skipped);
	}
#endif
#if CONFIG_CYBERDECK_BR_SELFTEST
	if (was_probe && !was_cancelled) {
		br_c6_probe_t *r = &s_probes[s_probe_w % BR_PROBE_RING];
		r->probe   = s->probe_no;
		r->recipe  = s->recipe;
		r->held    = s->held;
		r->skipped = skipped;
		r->status  = *(const uint32_t *)(s->rx_buf + RXD_STATUS);
		r->stamp   = *(const uint32_t *)(s->rx_buf + RXD_STAMP);
		memcpy(r->data, s->rx_buf + RXD_HDR, sizeof(r->data));
		s_probe_w++;
	}
#endif
	s->busy      = false;
	s->cancelled = false;

	if (was_cancelled || was_probe) {
		return;
	}
	br_engine_t *eng = br_c6_engine_ll();
	if (eng == NULL) {
		return;
	}
	last_mark(BR_AT_ENGINE);
	if (is_tx) {
		br_engine_on_tx_done(eng, tag, skipped);
	} else {
		br_engine_on_rx_done(eng, tag, &rx_ind);
	}
	last_mark(BR_AT_ADAPTER);
	br_c6_live_mark(br_engine_get_state(eng) != BR_STATE_IDLE);
}

/* Hook (cmake/ble_hooks.txt). The controller takes executed schedule items back in the LL task
 * (r_ble_lll_recycle_sch_in_task) by popping them off the head of its queue. When the baseband's state register
 * still points at the item - nothing has been handed to the baseband after it - the memory cannot be given back,
 * so the controller copies the 72 bytes into a spare block of its own, returns the copy and keeps the original as
 * its next spare (r_ble_lll_sched_pop_executed_sch + 0x128). A Soft-BR item must not go that way: the adapter's
 * blocks are of another kind than the spare (the word before the block says 5, the spare's says 0) and the copy
 * refuses that with an assertion - "BLE assert: line 912 in function r_ble_lll_mmgmt_block_copy, param: 0x0, 0x5",
 * read from the black box on 2026-11-12 after a connection attempt restarted the tablet; the spare is not one of
 * the adapter's blocks after LE work of the host, e.g. an LE connection attempt - and a copy that goes through
 * leaves the controller owning the block the adapter builds its next item in.
 * It is no rare case: an ended RX item stays the baseband's item until the next TX starts. This hook counted
 * about 120 such passes a second during pages (1.5.3, trace 0xCD); up to 1.5.2 each of them took the swap.
 * So such an item is not popped: the pass is told there is nothing to take, the item waits at the head, and the
 * next pass after the baseband has moved on takes it the ordinary way. The slot is marked parked: its item has
 * run, so br_c6_radio_service takes an RX slot back at once instead of waiting for the controller to let go of it
 * (1.5.3 waited, and the answer to a page reached the engine too late: no connection), and the slot is not used
 * again while the item is in the queue (acquire_free_slot). The controller's report for it then finds it idle. */
extern void *orig_r_ble_lll_sched_pop_executed_sch(void);
static uint32_t s_pop_held;

/* Local change: the decision and the original function run with interrupts masked. env[2] and env[3] are the
 * scheduler's copies of the baseband's current and next item, and the radio interrupt renews them. When it did so
 * between the test here and the original's own, the original saw an item that was no longer "current" and still the
 * baseband's, and took the swap after all: it kept the slot's block as its spare, and its next swap wrote over the
 * item built there later. The queue then had a loop and the radio interrupt walked it for ever (interrupt watchdog).
 * Caught on 2026-12-16 with the queue check (SOFTBR_C6_QCHECK) on a silent peripheral link, 800 windows a second,
 * 3 times out of 3 within 5 s; the central role has the same race at a lower rate. */
void *r_ble_lll_sched_pop_executed_sch(void)
{
	if (!s_slots_ready || ble_lll_sched_env_p == NULL) {
		return orig_r_ble_lll_sched_pop_executed_sch();
	}
	const UBaseType_t key = portSET_INTERRUPT_MASK_FROM_ISR();
	const uint32_t *env = (const uint32_t *)(const void *)ble_lll_sched_env_p;
	const uint32_t head = env[1]; /* the item the pass would take; env[2], env[3]: the controller's own two
	                               * reasons not to take it that way */
	const uint32_t hw   = *(volatile uint32_t *)(uintptr_t)BR_HW_SCH_STATE & 0x000FFFFFu;
	if (head != 0u && head != env[2] && head != env[3] && hw != 0u && (head & 0x000FFFFFu) == hw) {
		for (uint8_t i = 0; i < BR_SLOT_COUNT; i++) {
			if ((uint32_t)(uintptr_t)s_slots[i].sch == head) {
				s_slots[i].parked = true;
				s_pop_held++;
				portCLEAR_INTERRUPT_MASK_FROM_ISR(key);
				qc_log(13, i, 0, 0u, 0u);
				return NULL;
			}
		}
	}
	void *const item = orig_r_ble_lll_sched_pop_executed_sch();
	portCLEAR_INTERRUPT_MASK_FROM_ISR(key);
	qc_log(3, 0xFFu, 0, (uint32_t)(uintptr_t)item, 0u);
	qc_check("pop");
	return item;
}

uint32_t br_c6_radio_pop_held(void)
{
	return s_pop_held;
}

static bool baseband_holds(const br_hw_slot_t *s)
{
	const uint32_t state = *(volatile uint32_t *)(uintptr_t)BR_HW_SCH_STATE;
	return (state & 0x80000000u) != 0u && (state & 0x000FFFFFu) == ((uint32_t)(uintptr_t)s->sch & 0x000FFFFFu);
}

/* Wakes the LL task for the RX slot whose look is due first. */
static void rearm_rx_timer(void)
{
	const uint32_t now = r_ble_lll_timer_current_tick_get();
	bool pending       = false;
	int32_t soonest    = 0;
	for (uint8_t i = 0; i < BR_SLOT_COUNT; i++) {
		const br_hw_slot_t *s = &s_slots[i];
		if (!s->busy || s->is_tx) {
			continue;
		}
		const int32_t wait = (int32_t)(s->due_tick - now);
		if (!pending || wait < soonest) {
			soonest = wait;
			pending = true;
		}
	}
	if (pending) {
		s_rstats.rx_timer_arms++;
		br_c6_rx_timer_arm(soonest > 0 ? (uint32_t)soonest : 0u);
	}
}

static void collect_rx_slot(br_hw_slot_t *s, bool held)
{
	if (held) {
		/* Past its end and still on the air: the length byte comes from the air and can ask for 255 bytes. Stop the
		 * radio the way the vendor test mode does before each of its items (dtm_hal_schedEvent+0x15a). */
		last_mark(BR_AT_PHY_DISABLE);
		r_ble_phy_disable();
		s_rstats.rx_overrun++;
	}
	s->held = held;
	/* An item the scheduler never started is still in its queue and has to leave it before the slot is used again;
	 * one the baseband has run is not there any more (second hardware run: 0 deleted). */
	uint16_t deleted = 0u;
	if (!s->parked) { /* a parked item has run: deleting it would unlink it and report the reception as skipped */
		last_mark(BR_AT_SCHED_DELETE);
		r_ble_lll_sched_delete_by_sm_num_and_type(s->sm_num, BR_SCHED_TYPE, &deleted);
		last_mark(BR_AT_ADAPTER);
	}
	if (held || deleted > 0u) {
		((uint8_t *)s->sch)[55] |= 0x02u; /* reported as skipped: the buffer does not hold a whole packet */
	}
	if (held && baseband_holds(s)) {
		s->allocated = false; /* the baseband still points at it: never used again */
		s_rstats.retired++;
	}
	s_rstats.rx_collected++;
	br_c6_recycle_cb(s->sch, s->ls, (uint8_t)s->sm_num);
}

void br_c6_radio_service(void)
{
	if (!s_slots_ready) {
		return;
	}
	s_rstats.service_runs++;
	s_rtc_last.ll_tick      = r_ble_lll_timer_current_tick_get();
	s_rtc_last.esp_us       = (uint32_t)esp_timer_get_time();
	s_rtc_last.service_runs = s_rstats.service_runs;
	s_rtc_last.tx_done      = s_rstats.tx_done;
	last_mark(BR_AT_ADAPTER);
	reply_service(); /* Local change: peripheral role */
	for (uint8_t i = 0; i < BR_SLOT_COUNT; i++) {
		br_hw_slot_t *s = &s_slots[i];
		if (!s->busy || s->is_tx || SLOT_REPLY(s)) {
			continue;
		}
		const uint32_t now = r_ble_lll_timer_current_tick_get();
		if ((int32_t)(now - s->due_tick) < 0) {
			s_rstats.rx_not_due++;
			continue;
		}
		const bool held = baseband_holds(s);
		if (held && (int32_t)(s->end_tick - now) > 0) {
			s->due_tick = s->end_tick + BR_RX_SETTLE_US; /* local change: a packet is coming in */
			s_rstats.rx_not_due++;
			continue;
		}
		if (held && (int32_t)(now - s->end_tick) < (int32_t)(s->id_only ? BR_RX_ID_OVERRUN_US : BR_RX_OVERRUN_US)) {
			s->due_tick = now + BR_RX_RECHECK_US;
			s_rstats.rx_not_due++;
			continue;
		}
		if (!held && !s->parked && controller_links(s)) {
			/* Not run yet, or run and not let go of: its buffer is not final and the slot cannot be reused. A
			 * parked slot has run and the controller holds its item only because the adapter asked it to. */
			s->due_tick = now + BR_RX_LINKED_US;
			s_rstats.rx_linked++;
			continue;
		}
		collect_rx_slot(s, held); /* may queue the next pair from inside the engine */
	}
	rearm_rx_timer();
	last_mark(BR_AT_IDLE);
}

/* Takes an item out of the scheduler. One still in its queue is freed here: nothing will report it. One the
 * baseband already has comes back through the recycle callback (TX) or br_c6_radio_service (RX) and is dropped
 * there. Only for an item queued a moment ago, whose start is still a scheduling lead away (the TX half of a pair
 * whose RX half the scheduler refused): deleting items that are about to start hung the controller, see
 * br_c6_cancel_all. */
static void cancel_slot(br_hw_slot_t *s)
{
	s->cancelled = true;
	uint16_t deleted = 0u;
	r_ble_lll_sched_delete_by_sm_num_and_type(s->sm_num, BR_SCHED_TYPE, &deleted);
	if (deleted > 0u && s->busy) {
		s->busy      = false;
		s->cancelled = false;
	}
}

int br_c6_schedule_tx(void *ctx, const br_radio_tx_req_t *req)
{
	(void)ctx;
	if (!req) {
		return -1;
	}
	br_hw_slot_t *s = acquire_free_slot();
	if (!s) {
		return -1;
	}
	return insert_tx_slot(s, req, NULL);
}

int br_c6_schedule_rx(void *ctx, const br_radio_rx_req_t *req)
{
	(void)ctx;
	if (!req) {
		return -1;
	}
	br_hw_slot_t *s = acquire_free_slot();
	if (!s) {
		return -1;
	}
	return insert_rx_slot(s, req, 0u, s_rx_recipe);
}

int br_c6_schedule_tx_rx(void *ctx, const br_radio_tx_req_t *tx_req, const br_radio_rx_req_t *rx_req)
{
	(void)ctx;
	if (!tx_req || !rx_req) {
		return -1;
	}
	br_hw_slot_t *tx_s = acquire_free_slot();
	if (!tx_s) {
		return -1;
	}
	br_hw_slot_t *rx_s = acquire_free_slot();
	if (!rx_s) {
		tx_s->busy = false;
		return -1;
	}

	uint32_t tx_end_us = 0u;
	if (insert_tx_slot(tx_s, tx_req, &tx_end_us) != 0) {
		rx_s->busy = false;
		return -1;
	}
	const uint32_t after = tx_end_us + 8u;
	if (insert_rx_slot(rx_s, rx_req, after != 0u ? after : 1u /* 0: no TX before it */, s_rx_recipe) != 0) {
		/* Roll back queued TX slot cleanly so TX never fires orphaned without RX */
		cancel_slot(tx_s);
		return -1;
	}
	return 0;
}

/* Gives up everything the engine has in flight. The items stay in the controller's scheduler and run out within a
 * few slot pairs; what comes back for them (the recycle callback for TX, br_c6_radio_service for RX) is dropped
 * because the slot is marked cancelled, and only then is the slot used again.
 * Up to 1.5.2 every item was deleted from the controller's queue here (cancel_slot). 2026-11-12, regular image on
 * the Tab5: the link layer task did not come back from that deletion - it looped in the queue walk of
 * r_ble_lll_sched_delete_by_sm_num_and_type until the task watchdog ended it (hang record 0xFC30/0x09: cancel_slot
 * <- br_c6_cancel_all <- teardown_link_to_idle <- a host command). It takes an engine stopped in mid-flight, with
 * its pairs queued one after the other and the next one about to start: a host that gives a page up half way (its
 * name requests after an inquiry do, 1.8 s into the page), or a page whose handshake fails. A page or inquiry
 * that nobody answers ends by the engine's own timeout and went through here 78 times that afternoon without
 * harm. What breaks inside the closed controller is not known; leaving its queue alone avoids it. The test image
 * option BR_ST_ABORT_TEST stops a page half way every two seconds. */
void br_c6_cancel_all(void *ctx)
{
	(void)ctx;
	if (!s_slots_ready) {
		return;
	}
	qc_log(4, 0xFFu, 0, 0u, 0u);
	for (uint8_t i = 0; i < BR_SLOT_COUNT; i++) {
		if (s_slots[i].busy) {
			s_slots[i].cancelled = true;
		}
	}
	rearm_rx_timer();
}

void br_c6_radio_caps(void *ctx, br_radio_caps_t *out)
{
	(void)ctx;
	if (!out) {
		return;
	}
	out->sched_lead_us        = sched_lead_us() + 80u;
	out->max_pipelined_slots  = BR_SLOT_COUNT;
	out->supports_gauss_scale = true;
	out->answers_early        = (s_early_tmr != NULL); /* Local change: early_look */
}

/* Local change: the scale applied by br_c6_set_gauss_bt05, in percent (upstream: 64, i.e. 164/256). Set from the
 * console (bt knobs) to sweep it on the bench. */
static uint8_t s_gauss_pct = 64u;

static void gauss_save_orig(void)
{
	volatile uint32_t *regs = (volatile uint32_t *)(uintptr_t)BB_GAUSS_1M_BASE;
	if (!s_gauss_saved) {
		for (int i = 0; i < 4; i++) {
			s_gauss_orig[i] = regs[i];
		}
		s_gauss_saved = true;
	}
}

void br_c6_set_gauss_pct(uint8_t pct)
{
	if (pct < 10u || pct > 100u) {
		return;
	}
	gauss_save_orig();
	if (s_gauss_scaled && pct != s_gauss_pct) {
		/* Back to the factory values; the next page (br_c6_set_gauss_bt05) applies the new scale. */
		volatile uint32_t *regs = (volatile uint32_t *)(uintptr_t)BB_GAUSS_1M_BASE;
		for (int i = 0; i < 4; i++) {
			regs[i] = s_gauss_orig[i];
		}
		s_gauss_scaled = false;
	}
	s_gauss_pct = pct;
}

uint8_t br_c6_get_gauss_pct(void)
{
	return s_gauss_pct;
}

bool br_c6_gauss_regs(uint32_t orig[4], uint32_t now[4])
{
	gauss_save_orig();
	volatile uint32_t *regs = (volatile uint32_t *)(uintptr_t)BB_GAUSS_1M_BASE;
	for (int i = 0; i < 4; i++) {
		orig[i] = s_gauss_orig[i];
		now[i]  = regs[i];
	}
	return s_gauss_scaled;
}

/* Local change: Classic modulation index. Hardware facts from ProgrammingAce/tab5-a2dp (main/bt/a2dp_native.cpp:791-830,
 * measured there with a HackRF; idea and values only, no code from that project): two BT baseband TX registers scale
 * the GFSK deviation without changing the pulse shape or the carrier. 0x600A200C bits 8..11 = a signed trim (-8..+7;
 * bt_bb_v2_tx_set writes 1), 0x600A20EC bits 24..31 = a byte of the TX filter setup. Trim -8 with byte 0x40 gives
 * h ~0.33 (Classic nominal 0.32; BLE ~0.5). Not used: 0x600A043C (DCO gain), which detunes the two-point modulation
 * and scales the receiver too. Applied from the console (bt mod) and again at every page (br_c6_set_gauss_bt05, in
 * case the controller rewrote them); off restores the values read before the first change. */
#define BR_MOD_TRIM_REG 0x600A200Cu
#define BR_MOD_FILT_REG 0x600A20ECu
static bool     s_mod_on;
static bool     s_mod_saved;
static uint8_t  s_mod_filt;  /* byte for 0x600A20EC[31:24] */
static uint8_t  s_mod_trim;  /* 4-bit two's complement for 0x600A200C[11:8] */
static uint32_t s_mod_trim_orig, s_mod_filt_orig;

static void mod_write(void)
{
	volatile uint32_t *trim = (volatile uint32_t *)(uintptr_t)BR_MOD_TRIM_REG;
	volatile uint32_t *filt = (volatile uint32_t *)(uintptr_t)BR_MOD_FILT_REG;
	if (!s_mod_saved) {
		s_mod_trim_orig = *trim;
		s_mod_filt_orig = *filt;
		s_mod_saved     = true;
	}
	if (s_mod_on) {
		*trim = (*trim & ~0x00000F00u) | ((uint32_t)(s_mod_trim & 0x0Fu) << 8);
		*filt = (*filt & 0x00FFFFFFu) | ((uint32_t)s_mod_filt << 24);
	} else {
		*trim = (*trim & ~0x00000F00u) | (s_mod_trim_orig & 0x00000F00u);
		*filt = (*filt & 0x00FFFFFFu) | (s_mod_filt_orig & 0xFF000000u);
	}
}

/* Local change: the controller's own TX setup (bt_bb_v2_tx_set) writes the trim field back to its factory value,
 * so applied only at each page or inquiry the setting held for the first packets of a round only. On air (ESP-SDR,
 * 2026-12-16, inquiry IDs of the tone example): factory h 0.49 (n 20, sd 0.013); with the setting, set once per
 * round, h 0.32 to 0.37 in some rounds and 0.47 to 0.50 in others. Written again before every Classic TX item. */
static void mod_reapply(void)
{
	if (s_mod_on) {
		mod_write();
	}
}

void br_c6_set_br_mod(bool on, uint8_t filt, int8_t trim)
{
	s_mod_on   = on;
	s_mod_filt = filt;
	s_mod_trim = (uint8_t)trim & 0x0Fu;
	mod_write();
}

/* Factory values back while BLE/LE Audio uses the radio (these fields shape all 1M TX); the setting stays, and the
 * next Classic page (br_c6_set_gauss_bt05) applies it again. */
void br_c6_br_mod_suspend(void)
{
	if (s_mod_saved) {
		volatile uint32_t *trim = (volatile uint32_t *)(uintptr_t)BR_MOD_TRIM_REG;
		volatile uint32_t *filt = (volatile uint32_t *)(uintptr_t)BR_MOD_FILT_REG;
		*trim = (*trim & ~0x00000F00u) | (s_mod_trim_orig & 0x00000F00u);
		*filt = (*filt & 0x00FFFFFFu) | (s_mod_filt_orig & 0xFF000000u);
	}
}

void br_c6_get_br_mod(bool *on, uint32_t *trim_reg, uint32_t *filt_reg, uint32_t *trim_orig, uint32_t *filt_orig)
{
	*on        = s_mod_on;
	*trim_reg  = *(volatile uint32_t *)(uintptr_t)BR_MOD_TRIM_REG;
	*filt_reg  = *(volatile uint32_t *)(uintptr_t)BR_MOD_FILT_REG;
	*trim_orig = s_mod_saved ? s_mod_trim_orig : *trim_reg;
	*filt_orig = s_mod_saved ? s_mod_filt_orig : *filt_reg;
}

void br_c6_set_gauss_bt05(void *ctx, bool enable)
{
	(void)ctx;
	if (s_mod_on) {
		mod_write(); /* Local change: re-apply the Classic modulation at every page */
	}
	volatile uint32_t *regs = (volatile uint32_t *)(uintptr_t)BB_GAUSS_1M_BASE;
	gauss_save_orig();
	if (enable && !s_gauss_scaled) {
		for (int i = 0; i < 4; i++) {
			uint32_t w = s_gauss_orig[i];
			uint32_t out = 0u;
			for (int b = 0; b < 4; b++) {
				uint32_t c = (w >> (b * 8)) & 0xFFu;
				uint32_t sc = (c * s_gauss_pct + 50u) / 100u; /* Local change: s_gauss_pct (upstream 164/256) */
				out |= (sc & 0xFFu) << (b * 8);
			}
			regs[i] = out;
		}
		s_gauss_scaled = true;
	} else if (!enable && s_gauss_scaled) {
		for (int i = 0; i < 4; i++) {
			regs[i] = s_gauss_orig[i];
		}
		s_gauss_scaled = false;
	}
}

uint32_t br_c6_now_us(void *ctx)
{
	(void)ctx;
	return r_ble_lll_timer_current_tick_get();
}

void br_c6_radio_get_stats(br_c6_radio_stats_t *out)
{
	if (out != NULL) {
		*out = s_rstats;
	}
}

#if SOFTBR_WITH_INCOMING
/* ---- Local change (peripheral role): the END interrupt ----
 * r_ble_phy_isr calls the function at ble_phy_module_env_p + 64 before anything else (ble_status_check, a debug
 * feature, is the only user in the controller). phy_hook takes INT0 bit 3, the end of a packet, for the items whose
 * word 6 leaves it unmasked, and leaves every other bit to the controller. r_ble_phy_disable keeps only bit 15 of
 * the enable register and r_ble_lll_sched_run does not set bit 3 (docs/re/c6-slave-timing.md 4, 8c), so the hook
 * sets it again on every call and each reply item insert sets it too. */
static br_hw_slot_t *BR_C6_ISR_CODE slot_of_item(uint32_t off)
{
	for (uint8_t i = 0; i < BR_SLOT_COUNT; i++) {
		if (((uint32_t)(uintptr_t)s_slots[i].sch & 0x000FFFFFu) == off) {
			return &s_slots[i];
		}
	}
	return NULL;
}

/* ---- Local change: the peripheral role's answers ----
 * An RX item and, behind it in the same queue, a TX item for the answer. The TX item is queued without its TX-ready
 * bit (link state word 5, bit 26): the baseband passes such an item by and sends nothing, so an interrupt that is
 * late or never comes costs an answer and never puts a wrong packet on the air. The END interrupt of the RX asks the
 * engine and sets the bit. The measurements behind it are in docs/re/c6-slave-timing.md, "Probe results":
 *  - the END interrupt runs 1 to 5 us after the end of the reception or of an empty window;
 *  - with the bit set from it 60 of 60 answers went out on time, without it 0 of 120;
 *  - the item's time cannot be changed any more then (it was read with the RX item), so when the answer belongs
 *    elsewhere (a scan window, which hears its ID at any time) the timeline is restarted at the TX item with its new
 *    time, as the controller's own ble_single_tx_rx_transition does: 60 of 60 on time, 3 to 5 us of work.
 * An RX item that waits for an ID takes no bytes after the first one (length limit 1): the modem gives up at its
 * length byte, 57 us after the ID's start, instead of taking the 40 to 50 bytes the sync word asks for, after which
 * no time would be left. */
static void BR_C6_ISR_CODE reply_ind(br_hw_slot_t *s, br_radio_rx_ind_t *ind)
{
	const uint8_t *b     = &s->rx_buf[RXD_HDR];
	const uint32_t stamp = *(const uint32_t *)(s->rx_buf + RXD_STAMP);
	ind->skipped         = false;
	ind->sync_matched    = s->early || (stamp != 0u);
	ind->rssi_dbm        = *(const int8_t *)(s->rx_buf + RXD_RSSI);
	ind->rx_timestamp_us = s->early ? s->early_ts : ((stamp != 0u) ? stamp - BR_STAMP_US - s->shift : 0u);
	const uint16_t want = s->cutting ? (s->mic ? BR_CUT_MIC_RAW : BR_CUT_RAW) :
	                      (s->early ? (s->ev3 ? BR_EV3_RAW : (s->mic ? BR_MIC_RAW : BR_EARLY_RAW)) : (uint16_t)b[1]);
	if (s->shift == 0u) {
		ind->rx_hdr      = b[0];
		ind->rx_len      = b[1];
		ind->raw_len     = want;
		ind->raw_payload = &b[2];
	} else if (s->shift == BR_LONG_SHIFT) {
		/* back into the framing of bits 0..31: the byte the correlator took is known, the others follow in order */
		const uint16_t have = (uint16_t)want + 1u;
		br_long_window_frame(ind, s->sw_32, b, have > 255u ? 255u : have);
	} else {
		/* Local change 2026-12-19: another offset (br_pick_offsets): the bytes moved back by its bits, byte by byte */
		uint16_t q = (uint16_t)(2u + want + 2u);
		if (q > (uint16_t)(RXD_PAYLOAD_MAX + 2u)) {
			q = (uint16_t)(RXD_PAYLOAD_MAX + 2u);
		}
		const uint16_t n = br_frame_from_offset(s->sync_word, s->shift, b, q, s->frame, (uint16_t)sizeof(s->frame));
		ind->rx_hdr      = s->frame[0];
		ind->rx_len      = s->frame[1];
		ind->raw_payload = &s->frame[2];
		ind->raw_len     = (uint16_t)((n > 2u ? n - 2u : 0u) < want ? (n > 2u ? n - 2u : 0u) : want);
	}
}

/* The queued TX item of a reply becomes tx at tx's own time, and the timeline goes on with it. idle: nothing is sent,
 * the item only ends the reception. */
static void BR_C6_ISR_CODE reply_move(br_hw_slot_t *x, const br_radio_tx_req_t *tx, uint32_t start)
{
	if (tx != NULL) {
		x->armed   = true;
		x->sch[5]  = (x->sch[5] & 0xFFFF80FFu) | (((uint32_t)(tx->chan_1mhz & 0x7Fu)) << 8);
		x->sch[12] = start + sched_lead_us() + (uint32_t)(10u + (uint32_t)tx->tx_len) * 8u;
		x->chan    = tx->chan_1mhz;
		x->ls[12]  = tx->access_addr;
		load_tx_packet(x, tx);
		x->ls[5]  |= BR_LS5_TX_READY;
	} else {
		x->sch[12] = start + BR_REPLY_IDLE_US;
	}
	x->sch[11]  = start;
	x->sch[9]   = start;
	x->sch[2]   = start + BR_SCH_PAD_US;
	x->sch[3]   = x->sch[12];
	x->end_tick = x->sch[12];
	r_ble_phy_disable();
	BR_REG(BR_HW_SCH_CUR) = (uint32_t)(uintptr_t)x->sch & 0x000FFFFFu;
	r_ble_lll_sched_run();
	BR_REG(BR_INT0_EN) |= BR_INT0_END;
}

static inline uint32_t BR_C6_ISR_CODE reply_start(uint32_t anchor, uint16_t lead)
{
	return anchor - (uint32_t)lead - sched_lead_us();
}

static void BR_C6_ISR_CODE reply_on_end(br_hw_slot_t *s, uint32_t t)
{
	if (!s->is_tx && s->ended) {
		return; /* the early look or the cut answered it already */
	}
	s->ended = true;
	br_engine_t *eng = br_c6_engine_isr();
	if (!s->is_tx && s->go && !s->cancelled && s->mate != BR_NO_MATE && eng != NULL) {
		br_hw_slot_t *x = &s_slots[s->mate];
		br_radio_rx_ind_t ind;
		reply_ind(s, &ind);
		if (!s->id_only && ind.sync_matched) {
			/* The header alone says whether an answer goes out and when; which one and its ARQN take the whole
			 * packet, and a 3-slot one takes longer to check than there is until word 2. The bytes have until
			 * after the start of the frame, the bit has not. */
			const uint8_t pk = br_engine_peek(eng, s->slot_tag, &ind);
			const uint32_t slots = pk & 0x7Fu;
			if ((pk & BR_PEEK_ANSWER) != 0u && slots == (s->long_win ? 3u : 1u)) {
				const int32_t off = (int32_t)(reply_start(ind.rx_timestamp_us + slots * 625u, x->tx_lead) - x->sch[11]);
				if (off >= -BR_REPLY_SLACK_US && off <= BR_REPLY_SLACK_US &&
				    (int32_t)(x->sch[2] - BR_REG(BR_HW_CLOCK)) >= BR_REPLY_ARM_US) {
					x->armed  = true;
					x->ls[5] |= BR_LS5_TX_READY;
				}
			}
		}
		const br_radio_tx_req_t *tx = br_engine_pick_reply(eng, s->slot_tag, &ind);
		if (tx != NULL) {
			const uint32_t start = reply_start(tx->anchor_us, tx->lead_us);
			const int32_t  off   = (int32_t)(start - x->sch[11]);
			const uint32_t now   = BR_REG(BR_HW_CLOCK);
			x->slot_tag = tx->slot_tag;
			if (x->armed) {
				load_tx_packet(x, tx);
				s_rstats.reply_armed++;
			} else if (off >= -BR_REPLY_SLACK_US && off <= BR_REPLY_SLACK_US && x->chan == tx->chan_1mhz &&
			           (int32_t)(x->sch[2] - now) >= BR_REPLY_ARM_US) {
				x->armed   = true;
				x->ls[5]  |= BR_LS5_TX_READY; /* first: the bytes have more time than this bit */
				load_tx_packet(x, tx);
				s_rstats.reply_armed++;
			} else if ((int32_t)(start + BR_SCH_PAD_US - now) >= BR_RESTART_US) {
				reply_move(x, tx, start);
				s_rstats.reply_moved++;
			} else {
				s->late_tag = tx->slot_tag;
				s->late     = true;
				s_rstats.reply_late++;
			}
		} else if (x->armed) { /* br_engine_peek promised one: never seen */
			x->ls[5] &= ~BR_LS5_TX_READY;
			x->armed  = false;
		}
		if ((s->long_win || (int32_t)(x->sch[12] - x->sch[11]) > 625) && !x->armed) {
			/* The item waits for 1875 us after the packet, in the middle of the reception of the next one: it goes
			 * now. Left there it cut the next window off, and the controller stopped with an assertion (a pending
			 * item while its timeline is idle, 2026-12-16).
			 * The same for a 3-slot answer after a 1-slot window: kept, it holds the time of the next central slot, the
			 * window for that is refused, and we listen to every second central slot only. A central that sends at
			 * every fourth is then not heard at all while the halves do not match (stalls of half a second and more,
			 * 2026-12-18). */
			if (s_early_idx == s->idx) {
				s_early_idx = BR_NO_MATE;
			}
			reply_move(x, NULL, BR_REG(BR_HW_CLOCK) + BR_REPLY_RETIRE_US);
		}
		const uint32_t took = BR_REG(BR_HW_CLOCK) - t;
		uint32_t *const max = s->long_win ? &s_rstats.reply_long_max_us : &s_rstats.reply_isr_max_us;
		if (took > *max) {
			*max = took;
		}
	}
	qc_log(s->is_tx ? 6 : 5, s->idx, 0, s->sch[11], s->sch[12]);
	br_c6_reply_kick_isr();
}

/* ---- The early look ----
 * A window for 3-slot packets keeps the receiver on for 1700 us whatever comes, and a 1-slot packet wants its answer
 * 625 us after its start. A hardware timer looks into the buffer when a 1-slot packet has landed: for one, the engine
 * picks its answer there and the timeline is restarted at it, which ends the reception (a NULL: at nothing). Anything
 * else is left to the END interrupt. The time stamp is only written at the end, so the packet's start is read off the
 * bytes as they land, to about 1 us. */

static bool BR_C6_ISR_CODE early_look(gptimer_handle_t tmr, const gptimer_alarm_event_data_t *ev, void *arg)
{
	(void)tmr;
	(void)ev;
	(void)arg;
	const uint32_t t = BR_REG(BR_HW_CLOCK);
	const uint8_t idx = s_early_idx;
	s_early_idx = BR_NO_MATE;
	if (idx >= BR_SLOT_COUNT) {
		return false;
	}
	br_hw_slot_t *s = &s_slots[idx];
	br_engine_t *eng = br_c6_engine_isr();
	if (!s->busy || !SLOT_REPLY(s) || s->is_tx || !s->look || !s->go || s->ended || s->cancelled ||
	    s->mate == BR_NO_MATE || eng == NULL) {
		return false;
	}
	if (s_early_cut) {
		s_early_cut = false;
		return cut_now(s, eng, t);
	}
	const volatile uint8_t *b = &s->rx_buf[RXD_HDR];
	if (b[1] != s->long_len) {
		return false; /* nothing is coming in */
	}
#ifdef SOFTBR_C6_OFFSET_PROBE
	if (s->shift <= BR_OFFSET_MAX && s->long_win) {
		g_br_off_stat[s->shift].len_seen++;
	}
#endif
	uint32_t last = BR_LAND_WATCHED - 1u;
	while (last > 0u && b[last] == 0u) {
		last--;
	}
	if (last + 4u > BR_LAND_WATCHED) {
		return false; /* called far too late (the flash cache was off) */
	}
	uint32_t next = 0u;
	uint32_t now;
	do {
		now = BR_REG(BR_HW_CLOCK);
		for (uint32_t k = last + 1u; k <= last + 3u && next == 0u; k++) {
			next = (b[k] != 0u) ? k : 0u;
		}
	} while (next == 0u && now - t < 26u);
	if (next == 0u) {
		return false;
	}
	s->early_ts = now - (BR_LAND_BASE_US + s->shift) - 8u * next - (BR_STAMP_US - 40u);
	br_radio_rx_ind_t ind;
	br_hw_slot_t *x = &s_slots[s->mate];
#if SOFTBR_WITH_SECURE_CONNECTIONS
	/* Secure Connections: from the end of a packet with a MIC to the last moment for the restart are 29 us, and checking
	 * it takes longer (C3 to C6, 2026-12-25: 1231 answers of 1236 too late). So the header says which answer it will be, the
	 * timeline is restarted at that one as soon as the packet is in, and the real one is written over it after the check:
	 * the same length and channel, and its bytes have until after the frame's start. */
	const br_radio_tx_req_t *guess = NULL;
	if (s->mic) {
		uint8_t n = 0u;
		s->early = true;
		reply_ind(s, &ind);
		guess = br_engine_reply_guess(eng, s->slot_tag, &ind, &n);
		if (n != 1u) {
			guess = NULL;
		}
	}
#endif
	while ((int32_t)(BR_REG(BR_HW_CLOCK) - (s->early_ts + (s->ev3 ? BR_EARLY_HAVE_EV3_US : BR_EARLY_HAVE_US) +
	                                         (s->mic ? BR_EARLY_MIC_US : 0u) - BR_LONG_SHIFT + s->shift)) < 0 &&
	       BR_REG(BR_HW_CLOCK) - t < 60u) {
	}
#if SOFTBR_WITH_SECURE_CONNECTIONS
	if (guess != NULL) {
		const uint32_t start = reply_start(s->early_ts + 625u, guess->lead_us);
		if ((int32_t)(start + BR_SCH_PAD_US - BR_REG(BR_HW_CLOCK)) >= BR_RESTART_US) {
			reply_move(x, guess, start);
		} else {
			guess = NULL;
		}
	}
#endif
	s->early = true;
	reply_ind(s, &ind);
	const uint8_t pk = br_engine_peek(eng, s->slot_tag, &ind);
#ifdef SOFTBR_C6_OFFSET_PROBE
	if (s->shift <= BR_OFFSET_MAX && s->long_win) {
		g_br_off_stat[s->shift].head3 += ((pk & 0x7Fu) == 3u) ? 1u : 0u;
		g_br_off_stat[s->shift].head1 += ((pk & 0x7Fu) == 1u) ? 1u : 0u;
	}
#endif
	/* Local change 2026-12-19: a window for 1-slot packets whose length byte runs past the answer (br_pick_offsets) ends
	 * here unless the header says 3 slots: an FHS (no peek for it) or a header that does not read gains nothing later */
	const bool short_end = !s->long_win && (pk & 0x7Fu) != 3u;
	if ((pk & 0x7Fu) != 1u && !short_end) {
		s->early = false; /* a longer packet, or a header that does not read: to the end */
		if ((pk & 0x7Fu) == 3u) {
			br_c6_reply_kick_isr(); /* br_engine_rx_more */
		}
		if (s->cut && (pk & 0x7Fu) == 3u) {
			/* Local change: the length byte runs on past the answer. The TX-ready bit now, from the header (hack 75),
			 * and the packet when the reception is in (cut_now); the baseband ends a reception that is still running
			 * when the item behind it is due (P14), so the answer needs no restart of the timeline */
			if ((pk & BR_PEEK_ANSWER) != 0u) {
				const int32_t off = (int32_t)(reply_start(s->early_ts + 3u * 625u, x->tx_lead) - x->sch[11]);
				if (off >= -BR_REPLY_SLACK_US && off <= BR_REPLY_SLACK_US) {
					x->armed  = true;
					x->ls[5] |= BR_LS5_TX_READY;
				}
			}
			cut_arm(s);
		}
		return false;
	}
	const br_radio_tx_req_t *tx = br_engine_pick_reply(eng, s->slot_tag, &ind);
	now = BR_REG(BR_HW_CLOCK);
#if SOFTBR_WITH_SECURE_CONNECTIONS
	if (guess != NULL) {
		if (tx != NULL) {
			x->slot_tag = tx->slot_tag;
			load_tx_packet(x, tx);
			s_rstats.reply_early++;
		} else { /* never seen: the guess and the pick read the same header */
			x->ls[5] &= ~BR_LS5_TX_READY;
			x->armed  = false;
		}
		tx = NULL;
	}
#endif
	if (tx != NULL) {
		const uint32_t start = reply_start(tx->anchor_us, tx->lead_us);
		if ((int32_t)(start + BR_SCH_PAD_US - now) >= BR_RESTART_US) {
			x->slot_tag = tx->slot_tag;
			reply_move(x, tx, start);
			s_rstats.reply_early++;
		} else {
			s->late_tag = tx->slot_tag;
			s->late     = true;
			s_rstats.reply_late++;
		}
	}
	if (!x->armed) {
		reply_move(x, NULL, now + BR_REPLY_RETIRE_US);
	}
	s->ended = true;
	now = BR_REG(BR_HW_CLOCK) - t;
	if (now > s_rstats.reply_early_max_us) {
		s_rstats.reply_early_max_us = now;
	}
	br_c6_reply_kick_isr();
	return false;
}

/* Local change 2026-12-19: the cut. A window whose length byte asks for more than a 3-slot packet (br_pick_offsets) would
 * still be receiving when the answer's item starts. When the early look has read a 3-slot header, the timer comes again
 * when the packet is over; the answer is picked as at the END interrupt and the timeline restarted at it, which ends the
 * reception (as for the early look). */
static void BR_C6_ISR_CODE cut_arm(br_hw_slot_t *s)
{
	uint64_t count = 0u;
	(void)gptimer_get_raw_count(s_early_tmr, &count);
	const int32_t in = (int32_t)(s->early_ts + BR_CUT_US + (s->mic ? BR_CUT_MIC_US : 0u) + BR_CUT_LAND_US + s->shift -
	                              BR_REG(BR_HW_CLOCK));
	if (in < 5) {
		return;
	}
	const gptimer_alarm_config_t a = { .alarm_count = count + (uint32_t)in };
	s_early_idx = s->idx;
	s_early_cut = true;
	(void)gptimer_set_alarm_action(s_early_tmr, &a);
}

static bool BR_C6_ISR_CODE cut_now(br_hw_slot_t *s, br_engine_t *eng, uint32_t t)
{
	br_radio_rx_ind_t ind;
	s->early   = true;
	s->cutting = true;
	reply_ind(s, &ind);
	s->cutting = false;
	br_hw_slot_t *x = &s_slots[s->mate];
	const br_radio_tx_req_t *tx = br_engine_pick_reply(eng, s->slot_tag, &ind);
	uint32_t now = BR_REG(BR_HW_CLOCK);
#ifdef SOFTBR_C6_OFFSET_PROBE
	if (s->shift <= BR_OFFSET_MAX) {
		g_br_off_stat[s->shift].cut++;
	}
#endif
	if (tx != NULL) {
		if (x->armed) {
			/* the bit is set (early look): the packet now; the bytes have until after the frame's start */
			x->slot_tag = tx->slot_tag;
			load_tx_packet(x, tx);
			s_rstats.reply_cut++;
#ifdef SOFTBR_C6_OFFSET_PROBE
			if (s->shift <= BR_OFFSET_MAX) {
				g_br_off_stat[s->shift].answered++;
			}
#endif
		} else if ((int32_t)(reply_start(tx->anchor_us, tx->lead_us) - x->sch[11]) >= -BR_REPLY_SLACK_US &&
		           (int32_t)(reply_start(tx->anchor_us, tx->lead_us) - x->sch[11]) <= BR_REPLY_SLACK_US &&
		           x->chan == tx->chan_1mhz && (int32_t)(x->sch[2] - now) >= BR_REPLY_ARM_US) {
			x->armed    = true;
			x->ls[5]   |= BR_LS5_TX_READY;
			x->slot_tag = tx->slot_tag;
			load_tx_packet(x, tx);
			s_rstats.reply_cut++;
#ifdef SOFTBR_C6_OFFSET_PROBE
			if (s->shift <= BR_OFFSET_MAX) {
				g_br_off_stat[s->shift].answered++;
			}
#endif
		} else {
			s->late_tag = tx->slot_tag;
			s->late     = true;
			s_rstats.reply_late++;
#ifdef SOFTBR_C6_OFFSET_PROBE
			if (s->shift <= BR_OFFSET_MAX) {
				g_br_off_stat[s->shift].late++;
			}
#endif
		}
	} else if (x->armed) { /* br_engine_peek promised one: never seen */
		x->ls[5] &= ~BR_LS5_TX_READY;
		x->armed  = false;
	}
	if (!x->armed) {
		reply_move(x, NULL, now + BR_REPLY_RETIRE_US); /* ends the reception all the same */
	}
	s->ended = true;
	now = BR_REG(BR_HW_CLOCK) - t;
	if (now > s_rstats.reply_cut_max_us) {
		s_rstats.reply_cut_max_us = now;
	}
	br_c6_reply_kick_isr();
	return false;
}

static void early_init(void)
{
#if !CONFIG_GPTIMER_ISR_IRAM_SAFE
	/* the look runs while a bond is being written, with the flash cache off */
	ESP_LOGW(TAG, "CONFIG_GPTIMER_ISR_IRAM_SAFE is off: no 3-slot packets from a central");
	return;
#endif
	const gptimer_config_t c = {
		.clk_src       = GPTIMER_CLK_SRC_DEFAULT,
		.direction     = GPTIMER_COUNT_UP,
		.resolution_hz = 1000000u,
		.intr_priority = 1, /* the radio interrupt's: neither runs inside the other */
	};
	const gptimer_event_callbacks_t cbs = { .on_alarm = early_look };
	if (gptimer_new_timer(&c, &s_early_tmr) != ESP_OK) {
		s_early_tmr = NULL;
		ESP_LOGE(TAG, "no timer for the early look: 3-slot windows off");
		return;
	}
	if (gptimer_register_event_callbacks(s_early_tmr, &cbs, NULL) != ESP_OK || gptimer_enable(s_early_tmr) != ESP_OK ||
	    gptimer_start(s_early_tmr) != ESP_OK) {
		(void)gptimer_del_timer(s_early_tmr);
		s_early_tmr = NULL;
		ESP_LOGE(TAG, "the timer for the early look does not start: 3-slot windows off");
	}
}

/* LL task: the look comes BR_EARLY_US after s->expect. Both clocks run from the crystal. */
static void early_arm(const br_hw_slot_t *s)
{
	uint64_t count = 0u;
	const UBaseType_t key = portSET_INTERRUPT_MASK_FROM_ISR();
	(void)gptimer_get_raw_count(s_early_tmr, &count);
	const int32_t in = (int32_t)(s->expect + BR_EARLY_US + (s->mic ? BR_EARLY_MIC_US - BR_EARLY_GUESS_US : 0u) -
	                              BR_LONG_SHIFT + s->shift -
	                              BR_REG(BR_HW_CLOCK));
	portCLEAR_INTERRUPT_MASK_FROM_ISR(key);
	if (in < 20) {
		return;
	}
	const gptimer_alarm_config_t a = { .alarm_count = count + (uint32_t)in };
	s_early_idx = s->idx;
	(void)gptimer_set_alarm_action(s_early_tmr, &a);
}

#ifdef SOFTBR_C6_PROBE
static void pr_on_end(br_hw_slot_t *s, uint32_t t, uint32_t state);
#endif

#ifdef SOFTBR_C6_PROBE
/* After a direct-mode probe: the radio interrupt is watched, and if it runs again and again its enables are taken away
 * and what was pending is kept for the report (g_br_pr_direct). */
static volatile uint32_t s_pd_watch, s_pd_calls, s_pd_st0, s_pd_st1, s_pd_ev[5];
#endif

static void BR_C6_ISR_CODE phy_hook(void)
{
#ifdef SOFTBR_C6_PROBE
	if (s_pd_watch != 0u) {
		if (s_pd_calls++ == 0u) {
			s_pd_st0 = BR_REG(BR_INT0_ST);
			s_pd_st1 = BR_REG(0x600A131Cu);
			for (uint32_t i = 0; i < 5u; i++) {
				s_pd_ev[i] = BR_REG(0x600A1100u + 4u * i);
			}
		}
		if (s_pd_calls > 500u) {
			BR_REG(BR_INT0_EN)  = 0u;
			BR_REG(0x600A1314u) = 0u;
			s_pd_watch = 0u;
			return;
		}
	}
#endif
	const uint32_t st = BR_REG(BR_INT0_ST);
	BR_REG(BR_INT0_EN) |= BR_INT0_END;
	if ((st & BR_INT0_END) == 0u) {
		return;
	}
	BR_REG(BR_INT0_CLR) = BR_INT0_END;
	const uint32_t t     = BR_REG(BR_HW_CLOCK);
	const uint32_t state = BR_REG(BR_HW_SCH_STATE);
	br_hw_slot_t *s = slot_of_item(state & 0x000FFFFFu);
	s_rstats.end_irqs++;
	if (s != NULL && s->busy && SLOT_REPLY(s) && s->end_irq) {
		reply_on_end(s, t);
		return;
	}
#ifdef SOFTBR_C6_PROBE
	pr_on_end(s, t, state);
#endif
}

/* The controller's report of an executed item. The END interrupt has usually ended the slot before it. */
static void reply_recycled(br_hw_slot_t *s, bool skipped)
{
	if (s->is_tx) {
		if (!s->ended && s->armed && !s->cancelled) {
			/* let go, and the baseband did not send it */
			const uint32_t tag = s->slot_tag;
			s->busy = false;
			br_engine_t *eng = br_c6_engine_ll();
			if (eng != NULL) {
				br_engine_on_tx_done(eng, tag, true);
			}
		}
		return; /* not armed: reply_service frees it with its RX slot */
	}
	if (skipped && !s->ended) {
		s->due_tick = r_ble_lll_timer_current_tick_get(); /* never ran: reply_service reports it as skipped */
		rearm_rx_timer();
	}
}

/* LL task: reports the reply slots the END interrupt has ended, and RX slots it never came for. */
static void reply_service(void)
{
	for (uint8_t i = 0; i < BR_SLOT_COUNT; i++) {
		br_hw_slot_t *s = &s_slots[i];
		if (!s->busy || !SLOT_REPLY(s)) {
			continue;
		}
		br_engine_t *eng = br_c6_engine_ll();
		if (s->is_tx) {
			if (s->ended) {
				const bool dropped = s->cancelled;
				const uint32_t tag = s->slot_tag;
				s->busy = false;
				s_rstats.tx_done++;
				if (!dropped && eng != NULL) {
					br_engine_on_tx_done(eng, tag, false);
				}
			}
			continue;
		}
		const uint32_t now = r_ble_lll_timer_current_tick_get();
		if (!s->ended && (int32_t)(now - s->due_tick) < 0) {
			continue;
		}
		const bool ended = s->ended;
		if (!ended) {
			s_rstats.reply_no_end++;
			if (baseband_holds(s)) {
				last_mark(BR_AT_PHY_DISABLE);
				r_ble_phy_disable();
				/* on to the next item, if any: the radio's interrupts and the queue stay off otherwise (RE note 8c) */
				BR_REG(BR_HW_SCH_CUR) = s->sch[0] & 0x000FFFFFu;
				r_ble_lll_sched_run();
				BR_REG(BR_INT0_EN) |= BR_INT0_END;
				s_rstats.rx_overrun++;
				last_mark(BR_AT_ADAPTER);
			}
		}
		br_radio_rx_ind_t ind;
		uint8_t raw[256];
		memset(&ind, 0, sizeof(ind));
		if (ended) {
			reply_ind(s, &ind);
			memcpy(raw, ind.raw_payload, ind.raw_len);
			ind.raw_payload = raw;
		} else {
			ind.skipped = true;
		}
		const bool dropped  = s->cancelled;
		const bool late     = s->late;
		const uint32_t tag  = s->slot_tag;
		const uint32_t ltag = s->late_tag;
		if (s->mate != BR_NO_MATE) {
			br_hw_slot_t *x = &s_slots[s->mate];
			if (x->busy && x->reply && !x->armed) {
				x->busy = false; /* sends nothing; acquire_free_slot waits until the controller lets go of it */
			}
		}
		s->busy = false;
		if (ended) {
			s_rstats.rx_done++;
			if (ind.sync_matched) {
				s_rstats.rx_captured++;
			}
		} else {
			s_rstats.skipped++;
		}
		if (dropped || eng == NULL) {
			continue;
		}
		last_mark(BR_AT_ENGINE);
		if (late) {
			br_engine_on_tx_done(eng, ltag, true);
		}
		br_engine_on_rx_done(eng, tag, &ind); /* may queue the next pair from inside the engine */
		last_mark(BR_AT_ADAPTER);
		br_c6_live_mark(br_engine_get_state(eng) != BR_STATE_IDLE);
	}
	br_engine_t *const eng = br_c6_engine_ll();
	if (eng != NULL) {
		br_engine_rx_more(eng); /* a 3-slot packet is coming in (early_look) */
	}
}

/* rx->max_len is no limit here: this modem drops a packet whose length byte is above the limit instead of cutting it
 * off (probe P13, 2026-12-16), so the reception always takes what the sync word's length byte says. More than a 1-slot
 * packet asks for the shifted window, when the central's LAP has a length for it. */
int br_c6_schedule_rx_reply(void *ctx, const br_radio_rx_req_t *rx, const br_radio_tx_req_t *hint)
{
	(void)ctx;
	if (!rx || !hint) {
		return -1;
	}
	br_hw_slot_t *s = acquire_free_slot();
	if (!s) {
		return -1;
	}
	br_hw_slot_t *x = acquire_free_slot();
	if (!x) {
		s->busy = false;
		return -1;
	}
	s->reply = true;
	s->mate  = x->idx;
	if (!rx->id_only && rx->sync_word != 0u && s_early_tmr != NULL) {
		/* Local change 2026-12-19: the access address at the offsets chosen for this central (br_pick_offsets): for
		 * our own addresses bits 8..39 for 3-slot windows and 0..31 for 1-slot ones, as before */
		const br_offsets_t *of = offsets_of(rx->sync_word, rx->max_len);
		s->mic       = br_rx_len_mic(rx->max_len);
		s->sync_word = rx->sync_word;
		s->sw_32     = (uint8_t)(rx->sync_word >> 32);
		if (br_rx_len_long(rx->max_len) && of->has_long) {
			s->long_win = true;
			s->look     = true;
			s->shift    = of->k_long;
			s->cut      = of->cut_long;
#ifdef SOFTBR_C6_OFFSET_PROBE
			if (g_br_force_k <= BR_OFFSET_MAX && (++s_force_n % g_br_force_every) == 0u) {
				s->shift = g_br_force_k;
				s->cut   = br_offset_len(rx->sync_word, s->shift) > BR_LONG_LEN_MAX;
			}
			if (s->shift <= BR_OFFSET_MAX) {
				g_br_off_stat[s->shift].windows++;
				g_br_off_stat[s->shift].len = br_offset_len(rx->sync_word, s->shift);
			}
#endif
			s->long_len = br_offset_len(rx->sync_word, s->shift);
			s->expect   = hint->anchor_us - 3u * 625u; /* the engine hints at the answer after a 3-slot packet */
			s_rstats.rx_long++;
			s_rstats.rx_cut += s->cut ? 1u : 0u;
		} else if (rx->max_len == BR_EV3_RAW) {
			/* local change, voice: an EV3 (2 bytes more than a DH1) at the offset whose length takes it whole */
			s->ev3      = true;
			s->shift    = of->k_ev3;
			s->look     = of->cut_ev3;
			s->long_len = of->len_ev3;
			s->expect   = hint->anchor_us - 625u;
		} else if (rx->max_len != 0u && !br_rx_len_long(rx->max_len) && (of->k_short != 0u || of->cut_short)) {
			s->shift    = of->k_short;
			s->look     = of->cut_short; /* too long for the answer: the early look ends it */
			s->long_len = of->len_short;
			s->expect   = hint->anchor_us - 625u;
		}
		s_rstats.rx_offset += (s->shift != 0u && s->shift != BR_LONG_SHIFT) ? 1u : 0u;
	}
	if (insert_rx_item(s, rx, 0u, BR_RX_RECIPE_STOCK, rx->id_only ? BR_RX_REPLY_ID_LEN : 0xFFu, true, true) != 0) {
		x->busy = false;
		return -1;
	}
	BR_REG(BR_INT0_EN) |= BR_INT0_END; /* the insert may have stopped the radio, which clears it */

	mod_reapply();
	x->reply = true;
	(void)build_tx_item(x, hint);
	x->tx_lead = hint->lead_us;
	x->ls[5] &= ~BR_LS5_TX_READY;
	set_end_irq(x, true);
	const int32_t overlap = (int32_t)(s->sch[12] - x->sch[11]);
	if (overlap > 0) {
		/* a scan window is longer than the time to the answer: behind it, the interrupt moves the item */
		x->sch[11]  += (uint32_t)overlap;
		x->sch[2]    = x->sch[11];
		x->sch[12]   = x->sch[11] + BR_REPLY_IDLE_US; /* short: it must not keep the next window out of the queue */
		x->end_tick  = x->sch[12];
	}
	last_mark(BR_AT_SCHED_INSERT);
	const int rc = r_ble_lll_sched_insert(x->sch, NULL, NULL);
	qc_log(2, x->idx, rc, x->sch[11], x->sch[12]);
	qc_check("answer insert");
	last_mark(BR_AT_ADAPTER);
	BR_REG(BR_INT0_EN) |= BR_INT0_END;
	if (rc != 0) {
		s_rstats.reply_refused++; /* the window runs without an answer */
		x->busy = false;
		s->mate = BR_NO_MATE;
		return 0;
	}
	s_rstats.insert_ok++;
	s->go = true;
	if (s->look) {
		early_arm(s);
	}
	return 0;
}

static void hook_install(void)
{
	if (ble_phy_module_env_p == NULL) {
		return;
	}
	*(void (**)(void))(void *)(ble_phy_module_env_p + BR_PHY_HOOK_OFF) = phy_hook;
	BR_REG(BR_INT0_EN) |= BR_INT0_END;
}
#else
static void reply_recycled(br_hw_slot_t *s, bool skipped) { (void)s; (void)skipped; }
static void reply_service(void) {}
static void hook_install(void) {}
static void early_init(void) {}
#ifdef SOFTBR_C6_PROBE
#error "the bench probes need the peripheral role (SOFTBR_WITH_INCOMING)"
#endif
#endif /* SOFTBR_WITH_INCOMING */

#ifdef SOFTBR_C6_PROBE
/* ---- Bench probes of the peripheral role (docs/re/c6-slave-timing.md, "Probe results") ---- */
#define PR_RING 64u
static br_c6_pr_ev_t s_pr_ev[PR_RING];
static volatile uint32_t s_pr_ev_w;
static uint32_t s_pr_ev_r;
static br_c6_pr_cmd_t s_pr_cmd;
static br_c6_pr_out_t s_pr_out;
static volatile uint8_t s_pr_pending; /* 1: command waiting for the LL task, 2: done */
static br_hw_slot_t *volatile s_pr_rtx; /* TX slot that answers the next END of a probe RX */
static uint8_t s_pr_rmode;
static int32_t s_pr_rat;
static uint16_t s_pr_rlead;
static br_hw_slot_t *volatile s_pr_ctx; /* TX item queued behind the probe RX */
static uint8_t s_pr_chain;
static br_radio_tx_req_t s_pr_req, s_pr_alt;

/* A queued TX item that has not started becomes an RX item of 1 us search: nothing goes on the air. */
static void BR_C6_ISR_CODE tx_to_rx(br_hw_slot_t *x)
{
	uint8_t *schb = (uint8_t *)x->sch;
	x->ls[5]  = (x->ls[5] & 0xF3FFFFFFu) | 0x08000000u;
	x->ls[2]  = (1u << 20) | ((uint32_t)(((uintptr_t)x->rx_hdr + 4u) & 0x000FFFFFu));
	x->ls[12] = ~x->ls[12];
	x->sch[7] = 0x000F0001u;
	schb[2]   = (uint8_t)(schb[2] & ~0x50u);
}

static br_c6_pr_ev_t *BR_C6_ISR_CODE pr_ev_new(uint8_t kind, const br_hw_slot_t *s)
{
	br_c6_pr_ev_t *e = &s_pr_ev[s_pr_ev_w % PR_RING];
	memset(e, 0, sizeof(*e));
	e->kind  = kind;
	e->slot  = s ? s->idx : 0xFFu;
	e->latch = BR_REG(BR_HW_END_LATCH);
	e->state = BR_REG(BR_HW_SCH_STATE);
	if (s != NULL && !s->is_tx) {
		e->status = *(const uint32_t *)(s->rx_buf + RXD_STATUS);
		e->stamp  = *(const uint32_t *)(s->rx_buf + RXD_STAMP);
		e->hdr    = s->rx_buf[RXD_HDR];
		e->len    = s->rx_buf[RXD_LEN];
		memcpy(e->data, s->rx_buf + RXD_PAYLOAD, sizeof(e->data));
	}
	return e;
}

static void BR_C6_ISR_CODE pr_ev_done(void)
{
	__atomic_fetch_add(&s_pr_ev_w, 1u, __ATOMIC_RELEASE);
}

static void BR_C6_ISR_CODE pr_on_end(br_hw_slot_t *s, uint32_t t, uint32_t state)
{
	br_c6_pr_ev_t *e = pr_ev_new(BR_PR_EV_END, s);
	e->t = t;
	e->state = state;
	e->a = s ? s->sch[11] : 0u;
	e->b = s ? s->sch[2] : 0u;
	pr_ev_done();
	if (s != NULL && !s->is_tx && s->probe && s_pr_ctx != NULL) {
		br_hw_slot_t *q = s_pr_ctx;
		s_pr_ctx = NULL;
		if (s_pr_chain == 2u) {
			memcpy(&q->tx_buf[TXD_PAYLOAD], s_pr_alt.tx_payload, s_pr_alt.tx_len);
		} else if (s_pr_chain == 3u) {
			tx_to_rx(q);
		} else if (s_pr_chain == 4u || s_pr_chain == 5u) {
			/* a blank item (an RX of 1 us) becomes the packet, at s_pr_req's time whatever time it was queued for */
			(void)build_tx_item(q, &s_pr_req);
			q->sch[2] = q->sch[11] + 50u;
			q->sch[3] = q->sch[12];
			q->sch[9] = q->sch[11];
		} else if (s_pr_chain == 7u) {
			q->ls[5] |= BR_LS5_TX_READY; /* 6 leaves it off */
		} else if (s_pr_chain == 8u) {
			/* queued 300 us late: the timeline is restarted at it with its new time */
			(void)build_tx_item(q, &s_pr_req);
			q->sch[2] = q->sch[11] + 50u;
			q->sch[3] = q->sch[12];
			q->sch[9] = q->sch[11];
			r_ble_phy_disable();
			BR_REG(BR_HW_SCH_CUR) = (uint32_t)(uintptr_t)q->sch & 0x000FFFFFu;
			r_ble_lll_sched_run();
			BR_REG(BR_INT0_EN) |= BR_INT0_END;
		}
		br_c6_pr_ev_t *r = pr_ev_new(BR_PR_EV_REPLY, q);
		r->t = t;
		r->c = BR_REG(BR_HW_CLOCK);
		r->status = q->sch[2];
		pr_ev_done();
	}
	br_hw_slot_t *x = s_pr_rtx;
	if (s == NULL || s->is_tx || !s->probe || x == NULL || *(const uint32_t *)(s->rx_buf + RXD_HDR) == 0u) {
		return;
	}
	s_pr_rtx = NULL;
	const uint32_t stamp = *(const uint32_t *)(s->rx_buf + RXD_STAMP);
	const uint32_t air   = stamp + (uint32_t)s_pr_rat - (uint32_t)s_pr_rlead; /* first bit of the BLE frame */
	const uint32_t dur   = (uint32_t)(10u + (uint32_t)x->tx_buf[TXD_LEN]) * 8u;
	x->sch[11]    = air - sched_lead_us();
	x->sch[9]     = x->sch[11];
	x->sch[12]    = air + dur;
	x->end_tick   = air + dur;
	const uint32_t t1 = BR_REG(BR_HW_CLOCK);
	uint32_t t2 = t1;
	int32_t rc  = 0;
	if (s_pr_rmode == 1u) {
		/* ble_single_tx_rx_transition: word 2, radio stop, the item to start, timeline run */
		x->sch[2] = x->sch[11] + 50u;
		x->sch[3] = x->sch[12];
		r_ble_phy_disable();
		t2 = BR_REG(BR_HW_CLOCK);
		BR_REG(BR_HW_SCH_CUR) = (uint32_t)(uintptr_t)x->sch & 0x000FFFFFu;
		r_ble_lll_sched_run();
		BR_REG(BR_INT0_EN) |= BR_INT0_END;
	} else {
		s->sch[12] = t1; /* the RX has ended: no overlap with the reply */
		rc = r_ble_lll_sched_insert(x->sch, NULL, NULL);
		BR_REG(BR_INT0_EN) |= BR_INT0_END;
	}
	const uint32_t t3 = BR_REG(BR_HW_CLOCK);
	br_c6_pr_ev_t *r = pr_ev_new(BR_PR_EV_REPLY, x);
	r->t = t;
	r->a = t1;
	r->b = t2;
	r->c = t3;
	r->d = (uint32_t)rc;
	r->stamp  = stamp;
	r->status = x->sch[2];
	pr_ev_done();
}

static void pr_on_collect(br_hw_slot_t *s, bool skipped)
{
	br_c6_pr_ev_t *e = pr_ev_new(s->is_tx ? BR_PR_EV_TX : BR_PR_EV_RX, s);
	e->t = r_ble_lll_timer_current_tick_get();
	e->a = skipped;
	e->b = s->held;
	e->c = s->sch[10];
	e->d = s->sch[2];
	pr_ev_done();
}

bool br_c6_pr_ev_pop(br_c6_pr_ev_t *out)
{
	const uint32_t w = __atomic_load_n(&s_pr_ev_w, __ATOMIC_ACQUIRE);
	if (s_pr_ev_r == w) {
		return false;
	}
	if (w - s_pr_ev_r > PR_RING) {
		s_pr_ev_r = w - PR_RING;
	}
	*out = s_pr_ev[s_pr_ev_r % PR_RING];
	s_pr_ev_r++;
	return true;
}

/* P9, P10 (docs/re/c6-slave-timing.md 11): the nRF52-style face of the BT MAC (section 1.1), with the timeline idle and
 * its interrupts masked; every register it changes is put back. */
br_c6_pr_direct_t g_br_pr_direct;
extern void bt_track_pll_cap(void); /* libphy: what libbttestmode's ble_rx_a_frame calls right after RXEN */
#define DR(off) BR_REG(0x600A1000u + (off))
static int pr_direct(const br_c6_pr_cmd_t *c)
{
	for (uint8_t i = 0; i < BR_SLOT_COUNT; i++) {
		if (s_slots[i].busy) {
			return -11;
		}
	}
	br_c6_pr_direct_t *r = &g_br_pr_direct;
	memset(r, 0, sizeof(*r));
	static uint8_t rxb[300] __attribute__((aligned(4)));
	static uint8_t txb[300] __attribute__((aligned(4)));
	static const uint16_t saved_off[] = { 0x200, 0x508, 0x510, 0x514, 0x518, 0x51c, 0x524, 0x52c, 0x530, 0x534, 0x53c,
	                                      0x544, 0x554, 0x560, 0x830, 0x834 };
	uint32_t saved[sizeof(saved_off) / sizeof(saved_off[0])];
	const uint32_t n = c->cap ? c->cap : 20u;
	const UBaseType_t key = portSET_INTERRUPT_MASK_FROM_ISR();
	const uint32_t en0 = BR_REG(BR_INT0_EN), en1 = BR_REG(0x600A1314u);
	BR_REG(BR_INT0_EN) = 0u;
	BR_REG(0x600A1314u) = 0u;
	r_ble_phy_disable();
	r->state_before = DR(0x550);
	for (size_t i = 0; i < sizeof(saved_off) / sizeof(saved_off[0]); i++) {
		saved[i] = DR(saved_off[i]);
	}
	memset(rxb, 0xA5, sizeof rxb);
	for (uint32_t i = 0; i < sizeof txb; i++) {
		txb[i] = (uint8_t)(0x5Au ^ i);
	}
	DR(0x510) = 3u;                                              /* MODE Ble_1Mbit */
	if (c->late & 1u) {
		DR(0x514) = 0x00100108u;                                 /* the controller's: LFLEN 8, S0LEN 1, S1INCL */
		DR(0x518) = 0x000300FFu;
	} else {
		DR(0x514) = 0u;                                          /* no length field, no S0, no S1 */
		DR(0x518) = 0x00030000u | (n << 8) | n;                  /* BALEN 3, STATLEN N, MAXLEN N */
	}
	DR(0x51c) = c->aa << 8;                                      /* BASE0 */
	DR(0x524) = c->aa >> 24;                                     /* PREFIX0 AP0 */
	DR(0x52c) = 0u;
	DR(0x530) = 1u;
	DR(0x534) = 0u;                                              /* no CRC */
	DR(0x508) = c->chan;                                         /* 2402 + chan MHz */
	DR(0x554) = 0x40u;
	DR(0x834) = (uint32_t)(uintptr_t)rxb + 3u; /* as ble_rx_init: 3 bytes into the buffer */
	DR(0x830) = (uint32_t)(uintptr_t)txb;
	DR(0x544) = c->arg;
	r->tifs_read = DR(0x544);
	DR(0x560) = (c->late & 2u) ? 64u : 0u;
	r->bcc_read = DR(0x560);
	r->pcnf0_read = DR(0x514);
	r->pcnf1_read = DR(0x518);
	static const uint16_t evo[] = { 0x100, 0x104, 0x108, 0x10c, 0x110, 0x128 };
	for (size_t i = 0; i < sizeof evo / sizeof evo[0]; i++) {
		DR(evo[i]) = 0u;
	}
	DR(0x200) = 0x03u | (c->arg ? 0x04u : 0u) | ((c->late & 2u) ? 0x40u : 0u);
	/* times from the system timer: the BLE clock stops with the timeline (2026-12-18: the loop ran into the
	 * interrupt watchdog waiting for it) */
	r->clk0 = BR_REG(BR_HW_CLOCK);
	r->t0 = (uint32_t)esp_timer_get_time();
	DR(0x004) = 1u;                                              /* TASKS_RXEN */
	bt_track_pll_cap();
	const uint32_t until = r->t0 + (c->win ? c->win : 15000u);
	bool tx_on = false;
	uint32_t t;
	do {
		t = (uint32_t)esp_timer_get_time();
		for (size_t i = 0; i < sizeof evo / sizeof evo[0] && r->n_ev < 12u; i++) {
			if (DR(evo[i]) != 0u) {
				DR(evo[i]) = 0u;
				r->ev[r->n_ev]   = (uint8_t)(evo[i] / 4u);
				r->ev_t[r->n_ev] = t;
				r->n_ev++;
				if (evo[i] == 0x110u) {
					if (c->arg == 0u || tx_on) {
						t = until; /* done */
					}
					tx_on = true;
				}
			}
		}
	} while ((int32_t)(t - until) < 0 && r->n_ev < 12u);
	DR(0x010) = 1u;                                              /* TASKS_DISABLE */
	for (int i = 0; i < 2000 && DR(0x550) != 0u; i++) {
	}
	r->state_after = DR(0x550);
	r->clk1 = BR_REG(BR_HW_CLOCK);
	uint32_t w = sizeof rxb;
	while (w > 0u && rxb[w - 1u] == 0xA5u) {
		w--;
	}
	r->written = (uint8_t)(w > 255u ? 255u : w);
	memcpy(r->data, rxb, sizeof r->data);
	for (size_t i = 0; i < sizeof(saved_off) / sizeof(saved_off[0]); i++) {
		DR(saved_off[i]) = saved[i];
	}
	/* the events stay set and keep INT0 (the same bits, 0x600A1304 is the nRF INTEN) asserted: clear them all, else the
	 * controller's interrupt runs again and again (2026-12-18, task watchdog) */
	for (uint32_t off = 0x100u; off <= 0x13Cu; off += 4u) {
		DR(off) = 0u;
	}
	r->int0_st = BR_REG(BR_INT0_ST);
	r->int1_st = BR_REG(0x600A131Cu);
	BR_REG(BR_INT0_CLR) = 0xFFFFFFFFu;
	BR_REG(0x600A1318u) = 0xFFFFFFFFu;
	/* INT1 bit 3 (timeline idle) stays asserted while nothing runs: restored, it fired again and again (task
	 * watchdog, 2026-12-18). The controller turns it on again with its next item (r_ble_lll_sched_run). */
	r->en0 = en0;
	r->en1 = en1;
	BR_REG(BR_INT0_EN) = en0;
	BR_REG(0x600A1314u) = en1;
	s_pd_calls = 0u;
	s_pd_watch = 1u;
	portCLEAR_INTERRUPT_MASK_FROM_ISR(key);
	const int64_t w0 = esp_timer_get_time();
	while (esp_timer_get_time() - w0 < 2000) {
	}
	s_pd_watch = 0u;
	r->storm = s_pd_calls;
	r->storm_st0 = s_pd_st0;
	r->storm_st1 = s_pd_st1;
	for (uint32_t i = 0; i < 5u; i++) {
		r->storm_ev[i] = s_pd_ev[i];
	}
	return r->n_ev;
}
#undef DR

void br_c6_pr_ll(void)
{
	if (s_pr_pending != 1u) {
		return;
	}
	const br_c6_pr_cmd_t *c = &s_pr_cmd;
	br_c6_pr_out_t *o = &s_pr_out;
	memset(o, 0, sizeof(*o));
	o->slot = o->slot2 = 0xFFu;
	o->now  = r_ble_lll_timer_current_tick_get();
	switch (c->op) {
	case BR_PR_RX: {
		br_hw_slot_t *s = acquire_free_slot();
		if (s == NULL) {
			o->rc = -10;
			break;
		}
		s->probe    = true;
		s->probe_no = c->op;
		if (c->reply != 0u) {
			br_hw_slot_t *x = acquire_free_slot();
			if (x == NULL) {
				s->busy = false;
				o->rc = -11;
				break;
			}
			x->probe = true;
			br_radio_tx_req_t req;
			br_air_build_id_tx(c->sw, c->chan, 0u, BR_TX_MODE_IN_PAYLOAD, true, &req);
			mod_reapply();
			(void)build_tx_item(x, &req);
			set_end_irq(x, true);
			s_pr_rmode = c->reply;
			s_pr_rat   = c->reply_at;
			s_pr_rlead = req.lead_us;
			s_pr_rtx   = x;
			o->slot2   = x->idx;
		}
		br_radio_rx_req_t req = {
			.anchor_us       = c->at ? c->at : o->now + c->start_in,
			.max_duration_us = (uint16_t)c->win,
			.chan_1mhz       = c->chan,
			.access_addr     = c->aa,
			.allow_short     = true,
			.slot_tag        = 0xFFFF0000u | c->op,
		};
		const uint32_t t0 = r_ble_lll_timer_current_tick_get();
		o->rc    = insert_rx_item(s, &req, 0u, BR_RX_RECIPE_STOCK, c->cap ? c->cap : 0xFFu, c->end_irq, c->timed);
		BR_REG(BR_INT0_EN) |= BR_INT0_END;
		o->now   = t0;
		o->slot  = s->idx;
		o->sch11 = s->sch[11];
		o->word2 = s->sch[2];
		o->sch12 = s->sch[12];
		if (c->chain != 0u && o->rc == 0) {
			br_hw_slot_t *x = acquire_free_slot();
			if (x == NULL) {
				o->rc = -11;
				break;
			}
			x->probe = true;
			/* two NULLs on GIAC (UAP 0, whitening 0x41): ARQN 0 is queued, ARQN 1 is what the interrupt puts there */
			br_pkt_hdr_t h = { .lt_addr = 1u, .type = BR_PKT_NULL, .flow = 1u, .arqn = 0u, .seqn = 0u };
			(void)br_air_build_packet_tx(c->sw, 0x00u, 0x41u, &h, NULL, 0u, NULL, NULL, c->chan, c->tx_at,
					BR_TX_MODE_IN_PAYLOAD, &s_pr_req);
			h.arqn   = 1u;
			s_pr_alt = s_pr_req;
			(void)br_fast_tx_set_header(&s_pr_alt, br_fast_header_white(0x41u), 0x00u, &h);
			if (c->chain == 5u || c->chain == 8u) {
				s_pr_req.anchor_us += 300u; /* queued 300 us late, moved by the interrupt */
			}
			(void)build_tx_item(x, &s_pr_req);
			if (c->chain == 5u || c->chain == 8u) {
				s_pr_req.anchor_us -= 300u;
			}
			if (c->chain == 4u || c->chain == 5u) {
				tx_to_rx(x);
			} else if (c->chain == 6u || c->chain == 7u) {
				x->ls[5] &= ~BR_LS5_TX_READY;
			}
			set_end_irq(x, true);
			s_pr_chain = c->chain;
			s_pr_rtx   = NULL;
			s_pr_ctx   = x;
			o->rc    = r_ble_lll_sched_insert(x->sch, NULL, NULL);
			BR_REG(BR_INT0_EN) |= BR_INT0_END;
			o->slot2 = x->idx;
			if (o->rc != 0) {
				s_pr_ctx = NULL;
				x->busy = false;
			}
		}
		if (c->watch_to != 0u && o->rc == 0) {
			/* P11: when do the bytes of a packet land in the buffer? */
			static const uint8_t at[] = { RXD_STATUS, RXD_STAMP, RXD_HDR, RXD_LEN, RXD_PAYLOAD + 1, RXD_PAYLOAD + 3,
			                              RXD_PAYLOAD + 9, RXD_PAYLOAD + 19, RXD_PAYLOAD + 29, RXD_PAYLOAD + 39,
			                              RXD_PAYLOAD + 43 };
			uint32_t when[sizeof(at)] = { 0 };
			uint8_t  was[sizeof(at)];
			memset(s->rx_buf + RXD_HDR, 0xA5, 60u);
			for (size_t i = 0; i < sizeof(at); i++) {
				was[i] = s->rx_buf[at[i]];
			}
			const UBaseType_t key = portSET_INTERRUPT_MASK_FROM_ISR();
			uint32_t t;
			do {
				t = BR_REG(BR_HW_CLOCK);
				for (size_t i = 0; i < sizeof(at); i++) {
					if (when[i] == 0u && ((volatile uint8_t *)s->rx_buf)[at[i]] != was[i]) {
						when[i] = t;
					}
				}
			} while ((int32_t)(t - c->watch_to) < 0);
			portCLEAR_INTERRUPT_MASK_FROM_ISR(key);
			for (size_t i = 0; i < sizeof(at); i++) {
				br_c6_pr_ev_t *e = pr_ev_new(BR_PR_EV_WATCH, s);
				e->t = when[i];
				e->a = at[i];
				pr_ev_done();
			}
		}
		break;
	}
	case BR_PR_TX: {
		br_hw_slot_t *x = acquire_free_slot();
		if (x == NULL) {
			o->rc = -10;
			break;
		}
		x->probe = true;
		br_radio_tx_req_t req;
		if (c->tx_len == 0u) {
			br_air_build_id_tx(c->sw, c->chan, 0u, BR_TX_MODE_IN_PAYLOAD, true, &req);
		} else {
			uint8_t body[28];
			const uint8_t n = (c->tx_len > 27u) ? 27u : c->tx_len;
			for (uint8_t i = 0; i < n; i++) {
				body[i] = (uint8_t)(0xA0u + i);
			}
			const br_pkt_hdr_t h = { .lt_addr = 1u, .type = BR_PKT_DH1, .flow = 1u, .arqn = 0u, .seqn = 0u };
			(void)br_air_build_packet_tx(c->sw, 0x00u, 0x41u, &h, body, n, NULL, NULL, c->chan, 0u,
					BR_TX_MODE_IN_PAYLOAD, &req);
		}
		/* sch[11] = now + start_in */
		req.anchor_us = r_ble_lll_timer_current_tick_get() + c->start_in + sched_lead_us() + req.lead_us;
		mod_reapply();
		const uint32_t start = build_tx_item(x, &req);
		set_end_irq(x, c->end_irq);
		const uint32_t t0 = r_ble_lll_timer_current_tick_get();
		o->rc = r_ble_lll_sched_insert(x->sch, NULL, NULL);
		const uint32_t t1 = r_ble_lll_timer_current_tick_get();
		BR_REG(BR_INT0_EN) |= BR_INT0_END;
		o->slot2 = (uint8_t)((t1 - t0) > 255u ? 255u : (t1 - t0)); /* insert call in us */
		o->now   = t0;
		o->slot  = x->idx;
		o->sch11 = start;
		o->word2 = x->sch[2];
		o->sch12 = x->sch[12];
		if (o->rc != 0) {
			x->busy = false;
		}
		break;
	}
	case BR_PR_LATE: {
		/* P3 and P-e: a DH1 on GIAC (UAP 0) whose payload says what is done to it and when; the change is made
		 * reply_at us before the first bit of its BLE frame, with interrupts off, and the sniffer shows what
		 * went on the air. */
		br_hw_slot_t *x = acquire_free_slot();
		if (x == NULL) {
			o->rc = -10;
			break;
		}
		x->probe = true;
		static br_radio_tx_req_t req, alt;
		uint8_t body[20];
		memset(body, 0, sizeof(body));
		body[0] = (uint8_t)(0x02u | 0x04u | ((sizeof(body) - 1u) << 3)); /* payload header: LLID 2, FLOW 1 */
		body[1] = 0x5Au;
		body[2] = c->late;
		body[3] = (uint8_t)((uint32_t)c->reply_at & 0xFFu);
		body[4] = (uint8_t)(((uint32_t)c->reply_at >> 8) & 0xFFu);
		body[5] = c->seq;
		body[6] = c->tx_len; /* the mode of the run this packet belongs to */
		const br_pkt_hdr_t h = { .lt_addr = 1u, .type = BR_PKT_DH1, .flow = 1u, .arqn = 0u, .seqn = 0u };
		(void)br_air_build_packet_tx(c->sw, 0x00u, 0x41u, &h, body, sizeof(body), NULL, NULL, c->chan, 0u,
				BR_TX_MODE_IN_PAYLOAD, &req);
		req.anchor_us = r_ble_lll_timer_current_tick_get() + 1500u + sched_lead_us() + req.lead_us;
		mod_reapply();
		const uint32_t start = build_tx_item(x, &req);
		set_end_irq(x, true);
		if (c->late == 1u) {
			alt = req;
			const br_pkt_hdr_t h2 = { .lt_addr = 1u, .type = BR_PKT_DH1, .flow = 1u, .arqn = 1u, .seqn = 0u };
			(void)br_fast_tx_set_header(&alt, br_fast_header_white(0x41u), 0x00u, &h2);
		} else if (c->late == 3u) {
			const br_pkt_hdr_t h3 = { .lt_addr = 1u, .type = BR_PKT_NULL, .flow = 1u, .arqn = 1u, .seqn = 0u };
			(void)br_air_build_packet_tx(c->sw, 0x00u, 0x41u, &h3, NULL, 0u, NULL, NULL, c->chan, 0u,
					BR_TX_MODE_IN_PAYLOAD, &alt);
		}
		o->rc = r_ble_lll_sched_insert(x->sch, NULL, NULL);
		BR_REG(BR_INT0_EN) |= BR_INT0_END;
		o->slot  = x->idx;
		o->sch11 = start;
		o->sch12 = x->sch[12];
		if (o->rc != 0) {
			x->busy = false;
			break;
		}
		const uint32_t target = start + sched_lead_us() - (uint32_t)c->reply_at;
		const UBaseType_t key = portSET_INTERRUPT_MASK_FROM_ISR();
		while ((int32_t)(BR_REG(BR_HW_CLOCK) - target) < 0) {
		}
		const uint32_t t0 = BR_REG(BR_HW_CLOCK);
		if (c->late == 1u) {
			memcpy(&x->tx_buf[TXD_PAYLOAD], alt.tx_payload, alt.tx_len);
		} else if (c->late == 2u) {
			tx_to_rx(x);
		} else if (c->late == 3u) {
			x->tx_buf[TXD_HDR] = alt.tx_hdr;
			x->tx_buf[TXD_LEN] = alt.tx_len;
			memcpy(&x->tx_buf[TXD_PAYLOAD], alt.tx_payload, alt.tx_len);
			*(uint16_t *)x->tx_hdr = (uint16_t)((uint16_t)alt.tx_len << 3);
			x->ls[9] = (x->ls[9] & 0xFF000000u) | (alt.crc_preset & 0x00FFFFFFu);
		}
		const uint32_t t1 = BR_REG(BR_HW_CLOCK);
		portCLEAR_INTERRUPT_MASK_FROM_ISR(key);
		o->now   = t0;
		o->word2 = t1;
		break;
	}
	case BR_PR_DIRECT:
		o->rc = pr_direct(c);
		break;
	case BR_PR_PROC:
		r_priv_sdk_config_insert_proc_time_set(c->arg);
		break;
	case BR_PR_FREE:
		/* probe slots nothing reports (a reply started by the fast restart is in no queue) */
		s_pr_rtx = NULL;
		for (uint8_t i = 0; i < BR_SLOT_COUNT; i++) {
			br_hw_slot_t *s = &s_slots[i];
			if (s->busy && s->probe && s->is_tx && !controller_links(s)) {
				s->busy = false;
				o->rc++;
			}
		}
		break;
	case BR_PR_STATS:
		o->sch11 = s_rstats.end_irqs;
		o->word2 = BR_REG(BR_INT0_EN);
		o->sch12 = ble_lll_module_env_p ? ble_lll_module_env_p[5] : 0u;
		o->rc    = (int32_t)(ble_lll_sched_env_p ? *ble_lll_sched_env_p : 0u);
		break;
	default:
		o->rc = -1;
		break;
	}
	s_pr_pending = 2u;
}

int br_c6_pr_exec(const br_c6_pr_cmd_t *cmd, br_c6_pr_out_t *out)
{
	s_pr_cmd = *cmd;
	__atomic_store_n(&s_pr_pending, 1u, __ATOMIC_RELEASE);
	br_c6_probe_kick();
	for (int i = 0; i < 100 && __atomic_load_n(&s_pr_pending, __ATOMIC_ACQUIRE) != 2u; i++) {
		vTaskDelay(1);
	}
	if (s_pr_pending != 2u) {
		return -100;
	}
	*out = s_pr_out;
	s_pr_pending = 0u;
	return out->rc;
}
#endif /* SOFTBR_C6_PROBE */

#if CONFIG_CYBERDECK_BR_SELFTEST
/*
 * Bench probes (self-test image only, LL task). First hardware run, 2026-11-10: the TX item came back through the
 * recycle callback, the RX item never did. RX slots are now collected by br_c6_radio_service; these probes show
 * where a slot it missed stands and try the two ways of getting it back.
 */
#define BR_ST_LATE_US    20000u      /* a slot this far past its end was missed by br_c6_radio_service */
#define BR_ST_RX_LEAD_US 3000u       /* a lone probe RX starts this long after the call */

bool br_c6_st_stuck(br_c6_stuck_t *out)
{
	if (!s_slots_ready || out == NULL) {
		return false;
	}
	const uint32_t now = r_ble_lll_timer_current_tick_get();
	for (uint8_t i = 0; i < BR_SLOT_COUNT; i++) {
		const br_hw_slot_t *s = &s_slots[i];
		if (!s->allocated || !s->busy || (int32_t)(now - s->end_tick) < (int32_t)BR_ST_LATE_US) {
			continue;
		}
		out->idx        = i;
		out->is_tx      = s->is_tx;
		out->probe      = s->probe;
		out->late_us    = now - s->end_tick;
		out->sch0       = s->sch[0];
		out->sch_flags  = s->sch[13];
		out->hw_cur     = *(volatile uint32_t *)(uintptr_t)BR_HW_SCH_CUR;
		out->hw_state   = *(volatile uint32_t *)(uintptr_t)BR_HW_SCH_STATE;
		out->sch_off    = (uint32_t)(uintptr_t)s->sch & 0x000FFFFFu;
		out->hw_current = (out->hw_state & 0x000FFFFFu) == out->sch_off;
		return true;
	}
	return false;
}

/* Hands a stuck slot back to its owner the way a skipped slot comes back. */
static void st_return_slot(br_hw_slot_t *s)
{
	((uint8_t *)s->sch)[55] |= 0x02u;
	br_c6_recycle_cb(s->sch, s->ls, (uint8_t)s->sm_num);
}

bool br_c6_st_force(uint8_t idx, uint8_t step, uint16_t *deleted)
{
	if (!s_slots_ready || idx >= BR_SLOT_COUNT || deleted == NULL) {
		return false;
	}
	br_hw_slot_t *s = &s_slots[idx];
	*deleted = 0u;
	if (!s->busy) {
		return true;
	}
	if (step == 1u) {
		const uint32_t state = *(volatile uint32_t *)(uintptr_t)BR_HW_SCH_STATE;
		if ((state & 0x80000000u) == 0u) {
			/* Second hardware run, 2026-11-10: the baseband had finished the RX item (active bit clear), the
			 * scheduler held nothing to delete and no interrupt recycled it. Collect the result here, the way the
			 * recycle callback would have. */
			br_c6_recycle_cb(s->sch, s->ls, (uint8_t)s->sm_num);
			return true; /* not !s->busy: the engine may have queued the slot again from inside the callback */
		}
		/* Still running: ask the scheduler to drop it. If it did and no recycle followed, nothing references the
		 * item any more. */
		r_ble_lll_sched_delete_by_sm_num_and_type(s->sm_num, BR_SCHED_TYPE, deleted);
		if (*deleted > 0u && s->busy) {
			st_return_slot(s);
			return true;
		}
		return !s->busy;
	}
	/* Stop the radio the way the vendor test mode does before each of its items (dtm_hal_schedEvent+0x15a).
	 * The scheduler may still reference the item, so the slot is retired instead of reused. */
	r_ble_phy_disable();
	s->allocated = false;
	st_return_slot(s);
	return true;
}

int br_c6_st_lone_rx(uint8_t probe_no, uint8_t recipe, uint8_t chan_1mhz, uint32_t access_addr, uint16_t dur_us,
		uint32_t start_in_us, bool id_only)
{
	if (recipe >= BR_RX_RECIPE_COUNT) {
		return -1;
	}
	br_hw_slot_t *s = acquire_free_slot();
	if (s == NULL) {
		return -1;
	}
	s->probe    = true;
	s->probe_no = probe_no;
	const br_radio_rx_req_t req = {
		.anchor_us       = r_ble_lll_timer_current_tick_get() + BR_ST_RX_LEAD_US + start_in_us,
		.max_duration_us = dur_us,
		.chan_1mhz       = chan_1mhz,
		.access_addr     = access_addr,
		.id_only         = id_only,
	};
	return insert_rx_slot(s, &req, 0u, recipe);
}

bool br_c6_st_probe_pop(br_c6_probe_t *out)
{
	if (out == NULL || s_probe_r == s_probe_w) {
		return false;
	}
	if ((uint8_t)(s_probe_w - s_probe_r) > BR_PROBE_RING) {
		s_probe_r = (uint8_t)(s_probe_w - BR_PROBE_RING); /* older results were overwritten */
	}
	*out = s_probes[s_probe_r % BR_PROBE_RING];
	s_probe_r++;
	return true;
}
#endif /* CONFIG_CYBERDECK_BR_SELFTEST */
