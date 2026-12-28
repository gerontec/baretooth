/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * ESP32-C3 RivieraWaves Mode-0 raw radio adapter.
 * All register offsets, EM offsets, and ROM table slots verified against ESP-IDF v5.5.5
 * esp32c3_rev3_rom.elf + libbtdm_app.a (see docs/c3-baseband-re.md).
 */
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_attr.h"
#include "esp_bt.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "driver/gptimer.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "br_bb_time.h"
#include "br_c3_radio.h"
#include "softbr_features.h"

#if !defined(CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM) || !CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM
#error "br_c3_radio.c requires CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM=y"
#endif
#if (!defined(CONFIG_GPTIMER_ISR_IRAM_SAFE) || !CONFIG_GPTIMER_ISR_IRAM_SAFE) && \
    (!defined(CONFIG_GPTIMER_ISR_CACHE_SAFE) || !CONFIG_GPTIMER_ISR_CACHE_SAFE)
#error "br_c3_radio.c requires CONFIG_GPTIMER_ISR_IRAM_SAFE=y"
#endif

/* ---- Verified ROM globals & table slots ---- */
extern void **r_ip_funcs_p;
extern void **r_plf_funcs_p;
extern void **r_modules_funcs_p;
extern void  *p_lld_env;
extern uint8_t sch_prog_env[];

#define IP_SLOT_ACL_TX_ALLOC   (0x0c4 / 4)
#define IP_SLOT_ACL_TX_FREE    (0x0cc / 4)
#define IP_SLOT_SET_TX_PWR     (0x214 / 4)
#define IP_SLOT_RXDESC_CHECK   (0x2a4 / 4)
#define IP_SLOT_RXDESC_FREE    (0x2a8 / 4)
#define IP_SLOT_SCH_PROG_PUSH  (0x6c8 / 4)
#define IP_SLOT_PROG_RESET_ALL (0x900 / 4) /* r_sch_prog_et_state_reset(): after a core reset, reports every entry left as skipped or ended */
#define IP_SLOT_PROG_RESET_FLAG (0x920 / 4) /* uint8_t *(void): set when the core was reset */
#define IP_SLOT_SCH_ARB_INSERT (0x6b0 / 4) /* uint8_t r_sch_arb_insert(elt): 0 = taken */
#define IP_SLOT_SCH_ARB_REMOVE (0x6b8 / 4) /* r_sch_arb_remove(elt, true): the event is over */

#define PLF_SLOT_EM_ADDR       (0x0bc / 4)

#define MOD_SLOT_GET_ANT       (0x1e0 / 4) /* r_bt_rma_get_ant_by_act(act, 0, &tx_ant, &rx_ant): CS CNTL bits 7, 6 */
#define MOD_SLOT_FORCE_AGC     (0x1e8 / 4)
#define MOD_SLOT_PREVENT_SLEEP (0x2b4 / 4)

/* ---- BLE baseband registers (0x60031000) ---- */
#define REG32(addr)            (*(volatile uint32_t *)(uintptr_t)(addr))
#define BLE_RWBLECNTL          0x60031000u
#define BLE_RWBLECNTL_WHIT_DSB (1u << 14)
#define BLE_RWBLECNTL_ABORT    (1u << 26)
#define BLE_RWBLECNTL_SOFT_RST (1u << 31)
#define BLE_CLKNCNT            0x6003101cu
#define BLE_FINECNT            0x60031020u
#define BLE_FT_PTR             0x60031078u
#define BLE_RFTESTCNTL         0x600310d0u
#define BLE_RFTEST_INFINITETX  (1u << 11)
#define BLE_RFTEST_TXPLDSRC    (1u << 12)
#define BLE_RFTEST_INFINITERX  (1u << 27)

/* ---- Exchange Memory layout ---- */
#define EM_ET_OFF              0x0000u
#define EM_FT_OFF              0x0100u
#define EM_CS_OFF              0x0400u
#define EM_CS_STRIDE           90u
#define EM_RXDESC_OFF          0x1000u
#define EM_RXDESC_STRIDE       20u
#define EM_TXDESC_OFF          0x1400u
#define EM_TXDESC_STRIDE       14u   /* 90 entries (1260 B) at 0x1400; verified in r_lld_con_tx */

#define CS_FMT_TX_TEST         28u
#define CS_FMT_RX_TEST         29u

/* Control structure half-word offsets (bytes / 2) */
#define CS_W_CNTL              (0x00 / 2)
#define CS_W_LINK              (0x02 / 2)
#define CS_W_THRC              (0x04 / 2)
#define CS_W_SYNCWL            (0x0c / 2)
#define CS_W_SYNCWH            (0x0e / 2)
#define CS_W_CRCINIT0          (0x10 / 2)
#define CS_W_CRCINIT1          (0x12 / 2)
#define CS_W_HOPCNTL           (0x16 / 2)
#define CS_W_TXPWR             (0x18 / 2)
#define CS_W_RXWINSZDEF        (0x1a / 2)
#define CS_W_TXDESCPTR         (0x1c / 2)
#define CS_W_MAXEVT            (0x20 / 2) /* maximum event time, 625 us slots (formats 2 and 3) */
#define CS_W_RXMAXBUF          (0x28 / 2)
#define CS_W_RXMAXTIME         (0x2a / 2)

/* Control Structure & slot pool layout (verified against C3/S3 ROM & libbtdm_app.a, ESP-IDF v5.5.5):
 * - r_emi_em_base_init allocates 1080 B at EM 0x0400 = 12 CS entries (CS[0..11], 90 B stride);
 *   the next EM region starts at 0x0c00, so CS[0..11] are contiguous with no overlap.
 * - r_lld_core_init initializes CS[i][CS_W_LINK] LINKLBL (bits 4:0) = i for all i = 0..11.
 * - While the BLE controller is idle (Soft-BR owns the baseband; no BLE adv/scan/init/conn/DTM),
 *   none of CS[0..11], TXDESC[0..89] (EM 0x1400, 14 B stride), or EM_FT[1..11] (CH_IDX 0..10)
 *   are used by BLE.
 * - Pool layout: up to C3_POOL_MAX_PAIRS (4) concurrent TX/RX pairs = 8 slots (default 2 pairs):
 *     TX slot k (k = 0..pairs-1): slot_id = 2*k,     CS[2*k],     CH_IDX 2*k     (EM_FT[2*k + 1]),
 *                                 TXDESC[k] at 0x1400 + k*14, ACL TX buffer s_pool[2*k].tx_buf_em
 *     RX slot k (k = 0..pairs-1): slot_id = 2*k + 1, CS[2*k + 1], CH_IDX 2*k + 1 (EM_FT[2*k + 2])
 *   3 pairs use CS[0..5] (within CONFIG_BT_CTRL_BLE_MAX_ACT=6), EM_FT[1..6], TXDESC[0..2],
 *   and 3 ACL TX buffers. Falling back to 1 pair (-DC3_POOL_DEFAULT_PAIRS=1 or
 *   br_c3_radio_set_pool_pairs(1)) uses CS[0..1], EM_FT[1..2], TXDESC[0], and 1 TX buffer
 *   (identical to the original single-pair adapter).
 */
#define C3_CS_TX               0u
#define C3_CS_RX               1u
#define C3_CH_TX               0u
#define C3_CH_RX               1u

#define C3_POOL_MAX_PAIRS      4u
#define C3_POOL_MAX_SLOTS      (C3_POOL_MAX_PAIRS * 2u)
#define C3_POOL_USE_PAIRS      (C3_POOL_MAX_PAIRS - 1u) /* pair 3's TX slot is the peripheral role's (C3_REPLY_SLOT) */
#ifndef C3_POOL_DEFAULT_PAIRS
#ifdef CONFIG_SOFTBR_RW_POOL_PAIRS
#define C3_POOL_DEFAULT_PAIRS  ((uint8_t)CONFIG_SOFTBR_RW_POOL_PAIRS)
#else
#define C3_POOL_DEFAULT_PAIRS  2u /* builds without Kconfig (PlatformIO, Arduino): the Kconfig default */
#endif
#endif
_Static_assert(C3_POOL_MAX_PAIRS >= 1u && C3_POOL_MAX_PAIRS <= 4u,
               "pool max pairs must fit CS[0..7] and EM_FT[1..8]");
_Static_assert(C3_POOL_DEFAULT_PAIRS >= 1u && C3_POOL_DEFAULT_PAIRS <= C3_POOL_MAX_PAIRS,
               "C3_POOL_DEFAULT_PAIRS must be in 1..C3_POOL_MAX_PAIRS");

#define C3_SCHED_LEAD_US       250u /* default; br_c3_radio_set_lead() */
#define C3_WIN_LEAD_US         300u /* the same for a peripheral's window (reply_lead_us): C3_PUSH_LEAD_US and the time to set
                                    * it up */
#define C3_PUSH_LEAD_US        230u /* a push straight into the ROM ring at least this long before the item (probe stage 2:
                                     * 218 ok, 198 not) */
#define C3_PAIR_SETUP_US       60u  /* c3_sched_tx_rx usually takes less than that until the pair is queued */
#define C3_PAIR_ARB_US         260u /* and with cold caches up to 208 (an e-paper reader that plays, 2026-12-26): a pair
                                     * with less than that to spare for the arbiter goes past it */
#define C3_RX_EARLY_US         80u
#define C3_ARB_MARGIN_US       60u  /* between the engine's last look at the clock and the arbiter's check */
/* A packet that starts at its slot matches the access address about this much later: 36 us of preamble and access
 * address, the receiver's delay, and a margin. */
#define C3_RX_SYNC_TAIL_US     70u
/* The baseband pre-fetches each ET entry about 150 us before it starts; if the entry before it is still on air then,
 * the new one never starts (ERRORTYPESTAT bit 4, EVT_SCHDL_APFM_ERROR) and the ROM ring stalls until sch_prog.c
 * 563/560. C3, 2026-12-09: a speculative FHS (456 us) aborted 104 us before the next RX did that; with one pair
 * the gaps are about 250 us. So a TX item ends at its last Classic bit (the 24 us BLE CRC behind it carries
 * nothing) and an RX item starts up to C3_RX_EARLY_US - C3_RX_EARLY_MIN_US later to keep C3_PREFETCH_GAP_US. */
#define C3_TX_END_MARGIN_US    20u
/* The engine's max_len says what may come (br_rx_len_long). As the central the reception takes the length byte of our own
 * LAP (46) in a window for 1-slot packets, which holds an EV3 whole, and a DM1 with a MIC up to the payload's last bit. */
#define C3_PREFETCH_GAP_US     190u
/* The baseband itself ends an item that is still on the air some time before the next one: TIMGENCNTL [25:16], 200 us
 * after init. A transmission goes on for about 5 us then and its item is over after 20, which has to be before the
 * pre-fetch: 165 us was too late by 5 (C3, 2026-12-25). */
#define C3_TIMGENCNTL          0x600310E0u
#define C3_ABORT_INIT          200u
#define C3_ABORT_LONG          175u /* after a packet that needs the time (c3_long_tx) */
#define C3_RX_EARLY_LONG_US    20u  /* and the window for its answer opens this long before its anchor */
#define C3_RX_EARLY_MIN_US     30u

typedef struct {
    void (*frm_cbk)(uint32_t timestamp, uint32_t dummy, uint8_t irq_type);
    uint32_t time_hs;
    uint32_t time_hus;
    uint32_t bandwidth;
    uint32_t dummy;
    uint8_t  prio_1;
    uint8_t  prio_2;
    uint8_t  prio_3;
    uint8_t  pti_prio;
    uint8_t  cs_idx;
    uint8_t  mode;
    uint8_t  add_asap;
    uint8_t  add_ae_nps;
    uint8_t  is_ext;
    uint8_t  add_pti_mode;
    uint8_t  add_rsv;
    uint8_t  pad;
} sch_prog_params_t;

_Static_assert(sizeof(sch_prog_params_t) == 32, "sch_prog_params_t must be 32 bytes");

typedef void    *(*em_addr_fn)(uint16_t);
typedef uint16_t (*acl_tx_alloc_fn)(uint16_t);
typedef void     (*set_txpwr_fn)(uint8_t, uint8_t);
typedef bool     (*rxdesc_check_fn)(uint8_t);
typedef void     (*rxdesc_free_fn)(void);
typedef void     (*sch_prog_push_fn)(const sch_prog_params_t *);
typedef void     (*force_agc_fn)(bool);
typedef void     (*prevent_sleep_fn)(uint16_t);

/* ---- Event queue from IRAM frm_cbk to task context ---- */
#ifndef SOFTBR_C3_EVT_Q_LEN
#define SOFTBR_C3_EVT_Q_LEN 16u /* radio events (276 B each) between the radio interrupt and the engine task */
#endif
#define EVT_Q_LEN SOFTBR_C3_EVT_Q_LEN

typedef struct {
    bool     is_tx;
    bool     skipped;
    bool     sync_matched;
    uint8_t  chan_1mhz;
    uint8_t  irq_type;
    uint8_t  rx_hdr;
    uint8_t  rx_len;
    int8_t   rssi_dbm;
    uint16_t rxstat;
    uint16_t raw_len;
    uint32_t slot_tag;
    uint32_t rx_timestamp_us;
    uint32_t irq_us;          /* RX: when the packet's interrupt came (0: reported at the item's end) */
    uint8_t  probe;           /* SOFTBR_C3_PROBE: 1 + the setting, 0 none */
    uint8_t  raw[BR_RAW_BUF_MAX];
} radio_evt_t;

/* Self-test single-shot capture record */
typedef struct {
    volatile uint32_t irq_mask;
    volatile uint32_t rx_count;
    volatile uint32_t eof_count;
    volatile uint32_t skip_count;
    volatile uint32_t eof_hs;
    volatile uint16_t eof_hus;
    uint16_t          last_rxstat;
    uint16_t          last_rxph;
    int8_t            last_rssi;
    uint8_t           last_linklbl;
    uint16_t          last_raw_len;
    uint8_t           last_raw[32];
} selftest_cap_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
/* sch_prog_push priorities prio_1..3, pti_prio (the TX diagnosis tries the ROM DTM's 20/0/0/15) */
static uint8_t s_prio[4] = {20u, 20u, 20u, 15u};
/* the live adapter's: TX format 2 at priority 0 (the ROM DTM's); RX switchable (br_c3_radio_set_rx_prio0) */
#define C3_TX_FMT 2u
static const uint8_t s_tx_prio[4] = {0u, 0u, 0u, 15u};
static uint8_t       s_rx_prio[4] = {20u, 20u, 20u, 15u};

/* C3, 2026-12-05: with the engine's 250 us lead nearly every live item was skipped, while the self-test (1250 us
 * ahead, hus 0) ran: sweep how far ahead items are queued, and whether a non-zero hus is what gets them skipped */
static uint32_t s_lead_us      = C3_SCHED_LEAD_US;
static uint32_t s_min_delta_us = 120u;
static bool     s_hus_zero;

void br_c3_radio_set_lead(uint32_t lead_us, bool hus_zero)
{
    s_lead_us      = lead_us;
    s_min_delta_us = lead_us > 130u ? lead_us - 130u : 120u;
    s_hus_zero     = hus_zero;
}

void br_c3_radio_set_rx_prio0(bool prio0)
{
    const uint8_t p = prio0 ? 0u : 20u;
    s_rx_prio[0] = p;
    s_rx_prio[1] = p;
    s_rx_prio[2] = p;
}
/* TX diagnosis switches for run_tx_selftest */
#define CS_HALFWORDS (EM_CS_STRIDE / 2)
typedef void (*get_ant_fn)(uint8_t act, uint8_t idx, uint8_t *ant_tx, uint8_t *ant_rx);
static bool            s_tx_ant;
static const uint16_t *s_cs_override;
static uint32_t        s_rftest_override;
static uint16_t s_tx_buf_em;
static uint32_t s_last_push_hs = 0xFFFFFFFFu;
static br_c3_stats_t s_stats;

/* Live engine state */
static br_engine_t *s_eng;
static void (*s_hci_cb)(void *ctx, const uint8_t *h4, uint16_t len);
static void *s_hci_ctx;
static TaskHandle_t s_poll_task;

/* ---- Through the arbiter, as the ROM's own DTM does (C3, 2026-12-05: pushed straight from a task, every live item
 * after the first one or two was skipped whatever the lead or hus) ----
 * r_lld_test_start fills a sch_arb element and hands it to r_sch_arb_insert; just before its time the arbiter calls the
 * element's start callback, which pushes the ET entry (r_lld_test_evt_start_cbk); at the end of the event the frame
 * callback gives it back with r_sch_arb_remove(elt, true) (r_lld_test_frm_isr). Element layout read from those:
 * +4 time hs, +8 time hus, +16 duration (hus), +20 asap settings (DTM 0x6000 | prio increment = as soon as possible;
 * 0 here = at its time), +22 current priority, +24 start cb, +28 stop cb, +32 cancel cb. */
typedef struct {
    void    *hdr;
    uint32_t time_hs;
    uint32_t time_hus;
    uint32_t rsvd12;
    uint32_t duration_hus;
    uint16_t asap_settings;
    uint8_t  current_prio;
    uint8_t  rsvd23;
    void   (*cb_start)(void *elt);
    void   (*cb_stop)(void *elt);
    void   (*cb_cancel)(void *elt);
    uint8_t  rsvd36[8];   /* DTM's element is 44 B */
    /* ours */
    uint32_t hus;          /* exact start within the half-slot, for sch_prog_push */
    uint32_t dummy;        /* frame callback cookie (is_tx | gen<<8 | slot_id) */
    uint32_t end_off_us;   /* abort this long after the start (0: duration + C3_END_MARGIN_US) */
    uint8_t  cs_idx;
    uint8_t  slot_id;
    bool     is_tx;
    bool     inserted;
} c3_arb_elt_t;

_Static_assert(offsetof(c3_arb_elt_t, cb_start) == 24, "sch_arb element: cb_start at +24");
_Static_assert(offsetof(c3_arb_elt_t, current_prio) == 22, "sch_arb element: priority at +22");

/* Per-slot state in the TX/RX pool (even slot_id = TX, odd slot_id = RX). */
typedef struct {
    c3_arb_elt_t      elt;
    uint8_t           slot_id;
    uint8_t           cs_idx;
    uint8_t           ch_idx;
    bool              is_tx;
    uint16_t          txdesc_em;
    uint16_t          tx_buf_em;
    volatile bool     active;
    volatile uint32_t gen;          /* non-zero 23-bit activation tag for stale-ISR guard */
    volatile uint32_t slot_tag;
    uint32_t          deadline_hs;  /* reap deadline if hardware never reports completion */
    uint32_t          deadline_hus;
    volatile uint8_t  rx_chan;
    volatile bool     rx_got_pkt;
    uint8_t           rx_shift;     /* RX: 8 when the access address is sync word bits 8..39 (a window for 3-slot packets) */
    uint8_t           rx_sw_32;     /* RX, shifted: sync word bits 32..39, which the correlator took */
    bool              rx_reported;  /* RX: the packet went to the engine before the item's end */
    uint8_t           probe;        /* SOFTBR_C3_PROBE: 1 + the setting this window probes, 0 none */
    uint64_t          rx_sw;        /* RX, shifted: the whole sync word */
    uint32_t          rx_anchor_us; /* RX: the slot boundary asked for */
    bool              reply;        /* RX: a window of schedule_rx_reply (the peripheral role) */
    radio_evt_t       rx_staged;
} c3_slot_t;

static volatile bool     s_in_selftest;
static selftest_cap_t    s_st;
static c3_slot_t        *s_pool;   /* C3_POOL_MAX_SLOTS, allocated at init (static, it cost RAM unused) */
static uint8_t           s_alloc_pairs;
static uint8_t           s_pool_pairs = C3_POOL_DEFAULT_PAIRS;
static uint8_t           s_next_tx;
static uint8_t           s_next_rx;
static uint32_t          s_slot_gen;

static radio_evt_t      *s_evt_q;  /* EVT_Q_LEN, allocated at init */
static volatile uint8_t  s_evt_head;
static volatile uint8_t  s_evt_tail;

/* Pack/unpack sch_prog dummy cookie: bit 31 = is_tx, bits 30..8 = 23-bit gen, bits 7..0 = slot_id. */
IRAM_ATTR static inline uint32_t c3_make_dummy(bool is_tx, uint8_t slot_id, uint32_t gen)
{
    return (is_tx ? 0x80000000u : 0u) | ((gen & 0x7FFFFFu) << 8) | (uint32_t)slot_id;
}

/* Soft timer for br_engine */
static esp_timer_handle_t s_eng_timer;
static volatile bool      s_timer_fired;

/* The controller finds a place in the exchange memory by going through a table, 40 to 100 instructions. The five places
 * that are asked for most are looked up once, in br_c3_radio_init. */
static uint8_t *s_em_et, *s_em_ft, *s_em_cs, *s_em_rxd, *s_em_txd;

IRAM_ATTR static __attribute__((always_inline)) inline uint8_t *em_ptr(uint16_t off)
{
    if (__builtin_constant_p(off)) {
        uint8_t *const p = off == EM_ET_OFF ? s_em_et : off == EM_FT_OFF ? s_em_ft : off == EM_CS_OFF ? s_em_cs :
                           off == EM_RXDESC_OFF ? s_em_rxd : off == EM_TXDESC_OFF ? s_em_txd : NULL;
        if (p != NULL) {
            return p;
        }
    }
    em_addr_fn fn = (em_addr_fn)r_plf_funcs_p[PLF_SLOT_EM_ADDR];
    return (uint8_t *)fn(off);
}

IRAM_ATTR static inline volatile uint16_t *cs_ptr(uint8_t cs_idx)
{
    return (volatile uint16_t *)(em_ptr(EM_CS_OFF) + (uint32_t)cs_idx * EM_CS_STRIDE);
}

/* Direct lock-free baseband clock read matching r_rwip_time_get() */
IRAM_ATTR static void bb_time_get(uint32_t *out_hs, uint16_t *out_hus)
{
    REG32(BLE_CLKNCNT) |= 0x80000000u;
    while (REG32(BLE_CLKNCNT) & 0x80000000u) {
    }
    uint32_t hs   = REG32(BLE_CLKNCNT) & 0x0FFFFFFFu;
    uint32_t fine = REG32(BLE_FINECNT) & 0x03FFu;
    *out_hs  = hs;
    *out_hus = (uint16_t)(fine <= 624u ? (624u - fine) : 0u);
}

#if CONFIG_SOFTBR_RW_PROG_TRACE
/* Diagnostic (SOFTBR_RW_PROG_TRACE): the last C3_TR_N schedule events with the ROM ring's curr/next/nb at that moment,
 * printed with the ring and every ET status by the first baseband error or controller assert (hooked through a RAM
 * copy of r_plf_funcs_p) or by br_c3_radio_dump_prog(). Events: P push (a dummy, b time_hs low 20 bits | hus << 20),
 * w its bandwidth (a hus, b prio), B baseband error (a ERRORTYPESTAT), E frame callback (a dummy,
 * b irq type), A abort (a slot, b ET status), R reap (a slot, b running seq), I arbiter insert (a dummy, b time_hs),
 * X insert refused, C arbiter cancel (a dummy). */
#include "esp_rom_sys.h"
#ifndef C3_TR_N
#define C3_TR_N 192u /* fewer when the interrupt watchdog cuts the dump short */
#endif
typedef struct {
    uint32_t hs;
    uint32_t a;
    uint32_t b;
    uint16_t hus;
    char     ev;
    uint8_t  cnn; /* curr << 4 | next */
    uint8_t  nb;
} c3_tr_t;
static c3_tr_t           s_tr[C3_TR_N];
static volatile uint32_t s_tr_w;
static portMUX_TYPE      s_tr_mux = portMUX_INITIALIZER_UNLOCKED;

IRAM_ATTR static void tr(char ev, uint32_t a, uint32_t b)
{
    uint32_t hs;
    uint16_t hus;
    bb_time_get(&hs, &hus);
    portENTER_CRITICAL_SAFE(&s_tr_mux);
    c3_tr_t *t = &s_tr[s_tr_w % C3_TR_N];
    s_tr_w++;
    t->hs  = hs;
    t->hus = hus;
    t->a   = a;
    t->b   = b;
    t->ev  = ev;
    t->cnn = (uint8_t)(((sch_prog_env[256] & 15u) << 4) | (sch_prog_env[257] & 15u));
    t->nb  = sch_prog_env[258];
    portEXIT_CRITICAL_SAFE(&s_tr_mux);
}
#define TR(ev, a, b) tr((ev), (uint32_t)(a), (uint32_t)(b))
#else
#define TR(ev, a, b) do { } while (0)
#endif

IRAM_ATTR static uint32_t bb_now_us(void)
{
    uint32_t hs;
    uint16_t hus;
    bb_time_get(&hs, &hus);
    uint64_t total_hus = (uint64_t)hs * 625u + hus;
    return (uint32_t)(total_hus >> 1);
}

static bool us_to_bb_time_from(uint32_t cur_hs, uint16_t cur_hus, uint32_t target_us,
                               uint32_t *out_hs, uint32_t *out_hus, int32_t *out_delta_us)
{
    uint64_t cur_hus64 = (uint64_t)cur_hs * 625u + cur_hus;
    uint32_t cur_us    = (uint32_t)(cur_hus64 >> 1);
    int32_t  delta_us  = (int32_t)(target_us - cur_us);
    if (out_delta_us) {
        *out_delta_us = delta_us;
    }
    if (delta_us < 60) {
        return false;
    }
    uint64_t tgt_hus64 = cur_hus64 + (uint64_t)(uint32_t)delta_us * 2u;
    *out_hs  = (uint32_t)((tgt_hus64 / 625u) & 0x0FFFFFFFu);
    *out_hus = (uint32_t)(tgt_hus64 % 625u);
    return true;
}

IRAM_ATTR static void evt_push_isr(const radio_evt_t *ev)
{
    uint8_t next = (uint8_t)((s_evt_head + 1u) % EVT_Q_LEN);
    if (next != s_evt_tail) {
        s_evt_q[s_evt_head] = *ev;
        s_evt_head = next;
    }
    if (s_poll_task) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(s_poll_task, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

#ifdef SOFTBR_C3_PROBE
static void end_tmr_now(uint8_t slot_id);

/* Bench probes of the receiver (docs/re/c3-slave-timing.md section 10), -DSOFTBR_C3_PROBE=1 on a2dp_sink: every fourth
 * window of the central for 3-slot packets (access address one byte on, length byte about 200) is changed as the current
 * setting says, the others keep the link going. Each setting runs for C3_PROBE_PER windows, then the next. The buffer
 * the next packet lands in is filled with 0xA5 beforehand, so what the modem wrote can be counted. */
#define C3_PROBE_PER  120u
#define C3_PROBE_FILL 210u
typedef struct {
    uint8_t     mode;  /* 0 control, 1 RXMAXBUF, 2 RXMAXTIME, 3 RXMAXBUF 255 -> 20 at +param, 4 abort at +param,
                        * 5 access address on sync word bits param..param+31, 6 the global maximum length (0x600312d4
                        * [8:0]) = param from the item's start to its packet, 7 RXMAXBUF = param */
    uint16_t    param;
    const char *what;
} c3_probe_set_t;
static const c3_probe_set_t k_probe[] = {
#if SOFTBR_C3_PROBE == 2
    /* the length the modem takes, and when the packet is in, for each bit the access address can start at */
    {0, 0, "control"},
    {5, 0, "access address on bits 0..31"}, {5, 1, "bits 1..32"}, {5, 2, "bits 2..33"}, {5, 3, "bits 3..34"},
    {5, 4, "bits 4..35"}, {5, 5, "bits 5..36"}, {5, 6, "bits 6..37"}, {5, 7, "bits 7..38"}, {5, 9, "bits 9..40"},
    {5, 10, "bits 10..41"}, {5, 11, "bits 11..42"}, {5, 12, "bits 12..43"}, {5, 13, "bits 13..44"},
    {5, 14, "bits 14..45"}, {5, 15, "bits 15..46"}, {5, 16, "bits 16..47"}, {5, 17, "bits 17..48"},
    {5, 18, "bits 18..49"}, {5, 19, "bits 19..50"}, {5, 20, "bits 20..51"},
#else
    {0, 0, "control"},
    {1, 20, "RXMAXBUF 20"}, {1, 46, "RXMAXBUF 46"}, {1, 120, "RXMAXBUF 120"}, {1, 199, "RXMAXBUF 199"},
    {2, 300, "RXMAXTIME 300"}, {2, 700, "RXMAXTIME 700"}, {2, 1300, "RXMAXTIME 1300"},
    {3, 40, "RXMAXBUF 255, 20 at +40"}, {3, 56, "RXMAXBUF 255, 20 at +56"}, {3, 90, "RXMAXBUF 255, 20 at +90"},
    {3, 400, "RXMAXBUF 255, 20 at +400"},
    {4, 300, "abort at +300"}, {4, 700, "abort at +700"}, {4, 1300, "abort at +1300"},
    {5, 4, "access address on bits 4..35"}, {5, 12, "access address on bits 12..43"},
    {5, 1, "access address on bits 1..32"}, {5, 20, "access address on bits 20..51"},
    {6, 100, "global RX max length 100"}, {7, 0, "RXMAXBUF 0"},
#endif
    {0, 0, "control again"},
};
#define C3_PROBE_N (sizeof(k_probe) / sizeof(k_probe[0]))
typedef struct {
    uint32_t n, sync, irq_n, irq_sum, irq_min, irq_max, eof_n, eof_sum, eof_max, empty_n, empty_sum;
    uint32_t stat_or, stat_and, len_min, len_max, wr_min, wr_max, at_n, at_min, at_max;
    uint32_t hec, crc_bearing, crc_ok, fed;
    uint8_t  hdr, b0; /* the modem's header byte and the first byte after its length byte, last seen */
} c3_probe_acc_t;
static c3_probe_acc_t    s_pacc[C3_PROBE_N];
static uint32_t          s_probe_long;     /* windows for 3-slot packets so far */
static uint8_t           s_probe_idx;      /* the setting in use */
static uint8_t           s_probe_printed;  /* settings printed by br_c3_radio_text */
static gptimer_handle_t  s_probe_tmr;
static volatile uint8_t  s_probe_tmr_slot = 0xFFu;
static uint32_t          s_probe_glob;     /* the global maximum length while a probe changes it */
#define C3_RX_MAX_LEN_REG 0x600312d4u /* [8:0] RX MAX LENGTH, 255 (docs/re/c3-slave-timing.md 3) */

IRAM_ATTR static void probe_fill_next(void)
{
    const uint8_t idx = ((volatile uint8_t *)p_lld_env)[216];
    volatile uint16_t *rxd = (volatile uint16_t *)(em_ptr(EM_RXDESC_OFF) + (uint32_t)idx * EM_RXDESC_STRIDE);
    if (rxd[9] != 0u) {
        memset(em_ptr(rxd[9]), 0xA5, C3_PROBE_FILL);
    }
}

/* the bytes the modem wrote into the buffer of descriptor idx so far: the last one that is not the fill, plus one */
IRAM_ATTR static uint32_t probe_written(uint8_t idx)
{
    volatile uint16_t *rxd = (volatile uint16_t *)(em_ptr(EM_RXDESC_OFF) + (uint32_t)idx * EM_RXDESC_STRIDE);
    if (rxd[9] == 0u) {
        return 0u;
    }
    const uint8_t *b = em_ptr(rxd[9]);
    uint32_t n = C3_PROBE_FILL;
    while (n > 0u && b[n - 1u] == 0xA5u) {
        n--;
    }
    return n;
}

IRAM_ATTR static void probe_minmax(uint32_t v, uint32_t *mn, uint32_t *mx, bool first)
{
    if (first || v < *mn) {
        *mn = v;
    }
    if (first || v > *mx) {
        *mx = v;
    }
}

IRAM_ATTR static bool probe_tmr_cb(gptimer_handle_t t, const gptimer_alarm_event_data_t *ev, void *ctx)
{
    (void)t;
    (void)ev;
    (void)ctx;
    const uint8_t i = s_probe_tmr_slot;
    s_probe_tmr_slot = 0xFFu;
    if (i >= C3_POOL_MAX_SLOTS || !s_pool[i].active || s_pool[i].probe == 0u) {
        return false;
    }
    c3_slot_t *sl = &s_pool[i];
    const c3_probe_set_t *ps = &k_probe[sl->probe - 1u];
    if (ps->mode == 3u) {
        cs_ptr(sl->cs_idx)[CS_W_RXMAXBUF] = 20u;
    } else if (ps->mode == 4u) {
        c3_probe_acc_t *a = &s_pacc[sl->probe - 1u];
        const uint32_t w = probe_written(((volatile uint8_t *)p_lld_env)[216]);
        probe_minmax(w, &a->at_min, &a->at_max, a->at_n == 0u);
        a->at_n++;
        end_tmr_now(i);
    }
    return false;
}

static void probe_init(void)
{
    gptimer_config_t c = {.clk_src = GPTIMER_CLK_SRC_DEFAULT, .direction = GPTIMER_COUNT_UP, .resolution_hz = 1000000u};
    gptimer_event_callbacks_t cbs = {.on_alarm = probe_tmr_cb};
    if (gptimer_new_timer(&c, &s_probe_tmr) != ESP_OK || gptimer_register_event_callbacks(s_probe_tmr, &cbs, NULL) != ESP_OK ||
        gptimer_enable(s_probe_tmr) != ESP_OK || gptimer_start(s_probe_tmr) != ESP_OK) {
        printf("c3_radio: probe timer failed\n");
        s_probe_tmr = NULL;
    }
    probe_fill_next();
}

/* RX setup (task, s_mux held): which windows probe, and how. aa: in, out. */
static void probe_setup(c3_slot_t *sl, volatile uint16_t *csr, uint32_t *aa)
{
    sl->probe = 0u;
    if (sl->rx_shift == 0u || s_probe_idx >= C3_PROBE_N) {
        return;
    }
    if ((++s_probe_long & 3u) != 0u) {
        return;
    }
    const c3_probe_set_t *ps = &k_probe[s_probe_idx];
    sl->probe = (uint8_t)(s_probe_idx + 1u);
    if (ps->mode == 1u || ps->mode == 7u) {
        csr[CS_W_RXMAXBUF] = ps->param;
    } else if (ps->mode == 2u) {
        csr[CS_W_RXMAXTIME] = ps->param;
    } else if (ps->mode == 5u) {
        sl->rx_shift = (uint8_t)ps->param;
        *aa = (uint32_t)(sl->rx_sw >> ps->param);
        csr[CS_W_SYNCWL] = (uint16_t)*aa;
        csr[CS_W_SYNCWH] = (uint16_t)(*aa >> 16);
    }
    if (++s_pacc[s_probe_idx].n >= C3_PROBE_PER) {
        s_probe_idx++;
    }
}

/* the item starts (start callback): a timed change at the anchor + param */
IRAM_ATTR static void probe_start(uint8_t slot_id)
{
    c3_slot_t *sl = &s_pool[slot_id];
    if (sl->probe == 0u || s_probe_tmr == NULL) {
        return;
    }
    const c3_probe_set_t *ps = &k_probe[sl->probe - 1u];
    if (ps->mode == 6u) {
        s_probe_glob = REG32(C3_RX_MAX_LEN_REG);
        REG32(C3_RX_MAX_LEN_REG) = (s_probe_glob & ~0x1FFu) | ps->param;
        return;
    }
    if (ps->mode != 3u && ps->mode != 4u) {
        return;
    }
    const int32_t d = (int32_t)(sl->rx_anchor_us + ps->param - bb_now_us());
    uint64_t now = 0u;
    gptimer_get_raw_count(s_probe_tmr, &now);
    s_probe_tmr_slot = slot_id;
    gptimer_alarm_config_t a = {.alarm_count = now + (uint64_t)(d > 5 ? d : 5), .reload_count = 0u,
                                .flags.auto_reload_on_alarm = false};
    gptimer_set_alarm_action(s_probe_tmr, &a);
}

/* the packet's descriptor (ISR) */
IRAM_ATTR static void probe_rx(c3_slot_t *sl, uint8_t idx, uint16_t rxstat, uint8_t hdr, uint8_t len, uint16_t dataptr)
{
    c3_probe_acc_t *a = &s_pacc[sl->probe - 1u];
    a->hdr = hdr;
    a->b0  = dataptr ? *em_ptr(dataptr) : 0u;
    const bool first = (a->sync == 0u);
    a->sync++;
    a->stat_or |= rxstat;
    a->stat_and = first ? rxstat : (a->stat_and & rxstat);
    probe_minmax(len, &a->len_min, &a->len_max, first);
    probe_minmax(probe_written(idx), &a->wr_min, &a->wr_max, first);
}

IRAM_ATTR static void probe_time(c3_slot_t *sl, int what)
{
    if (k_probe[sl->probe - 1u].mode == 6u && s_probe_glob != 0u) {
        REG32(C3_RX_MAX_LEN_REG) = s_probe_glob;
        s_probe_glob = 0u;
    }
    c3_probe_acc_t *a = &s_pacc[sl->probe - 1u];
    const uint32_t t = bb_now_us() - sl->rx_anchor_us;
    if (what == 0) {
        probe_minmax(t, &a->irq_min, &a->irq_max, a->irq_n == 0u);
        a->irq_n++;
        a->irq_sum += t;
    } else if (what == 1) {
        a->eof_n++;
        a->eof_sum += t;
        if (t > a->eof_max) {
            a->eof_max = t;
        }
    } else {
        a->empty_n++;
        a->empty_sum += t;
    }
}

static size_t probe_text(char *out, size_t size)
{
    size_t len = 0;
    while (s_probe_printed < s_probe_idx && len + 400u < size) {
        const c3_probe_acc_t *a = &s_pacc[s_probe_printed];
        const int n = snprintf(out + len, size - len,
            "probe %u %s: %lu windows, %lu packets | in after %lu..%lu (avg %lu) us, %lu in | over after avg %lu (max %lu) "
            "us, %lu | empty %lu, over avg %lu | stat or %04lx and %04lx | len %lu..%lu | written %lu..%lu | at the timer "
            "%lu..%lu (%lu) | engine: %lu fed, hec %lu, with crc %lu, crc ok %lu | hdr %02x b0 %02x\n",
            (unsigned)s_probe_printed, k_probe[s_probe_printed].what, (unsigned long)a->n, (unsigned long)a->sync,
            (unsigned long)a->irq_min, (unsigned long)a->irq_max, (unsigned long)(a->irq_n ? a->irq_sum / a->irq_n : 0u),
            (unsigned long)a->irq_n, (unsigned long)(a->eof_n ? a->eof_sum / a->eof_n : 0u), (unsigned long)a->eof_max,
            (unsigned long)a->eof_n, (unsigned long)a->empty_n,
            (unsigned long)(a->empty_n ? a->empty_sum / a->empty_n : 0u), (unsigned long)a->stat_or,
            (unsigned long)a->stat_and, (unsigned long)a->len_min, (unsigned long)a->len_max, (unsigned long)a->wr_min,
            (unsigned long)a->wr_max, (unsigned long)a->at_min, (unsigned long)a->at_max, (unsigned long)a->at_n,
            (unsigned long)a->fed, (unsigned long)a->hec, (unsigned long)a->crc_bearing, (unsigned long)a->crc_ok,
            (unsigned)a->hdr, (unsigned)a->b0);
        if (n <= 0) {
            break;
        }
        len += (size_t)n < size - len ? (size_t)n : size - len - 1u;
        s_probe_printed++;
    }
    return len;
}
#endif

/* Drain hardware RX descriptor ring for cs_idx inside IRAM ISR */
IRAM_ATTR static void drain_rx_descs_isr(uint8_t cs_idx, c3_slot_t *sl)
{
    rxdesc_check_fn rx_chk  = (rxdesc_check_fn)r_ip_funcs_p[IP_SLOT_RXDESC_CHECK];
    rxdesc_free_fn  rx_free = (rxdesc_free_fn)r_ip_funcs_p[IP_SLOT_RXDESC_FREE];
    uint8_t *rxdesc_base    = em_ptr(EM_RXDESC_OFF);

    for (int guard = 0; guard < 10; guard++) {
        uint8_t idx = ((volatile uint8_t *)p_lld_env)[216];
        volatile uint16_t *rxd = (volatile uint16_t *)(rxdesc_base + (uint32_t)idx * EM_RXDESC_STRIDE);
        bool chk = rx_chk(cs_idx);
        if (!chk) {
            /* Also check if RXDONE is set for a different linklbl during self-test debugging */
            if (!(rxd[0] & 0x8000u)) {
                break;
            }
            if (!s_in_selftest) {
                break;
            }
        }
        s_stats.rx_descs_seen++;
        uint16_t rxstat  = rxd[1];
        uint16_t rxph    = rxd[2];
        uint16_t rxchass = rxd[3];
        uint32_t clkn    = (uint32_t)rxd[4] | ((uint32_t)(rxd[5] & 0x0FFFu) << 16);
        uint16_t rxfcnt  = rxd[6];
        uint16_t dataptr = rxd[9];

        uint8_t  linklbl = (uint8_t)(rxfcnt >> 11);
        uint16_t fcnt    = rxfcnt & 0x03FFu;
        uint16_t hus     = fcnt <= 624u ? (624u - fcnt) : 0u;
        uint32_t ts_us   = (uint32_t)(((uint64_t)clkn * 625u + hus) >> 1);
        int8_t   rssi    = (int8_t)(rxchass & 0xFFu);
        uint8_t  hdr     = (uint8_t)(rxph & 0xFFu);
        uint8_t  len     = (uint8_t)(rxph >> 8);
        bool     sync_ok = ((rxstat & 0x0001u) == 0u);
        bool     crc_err = ((rxstat & 0x0008u) != 0u);

        if (crc_err) {
            s_stats.rx_crc_err++;
        }

        if (s_in_selftest) {
            s_st.rx_count++;
            s_st.last_rxstat  = rxstat;
            s_st.last_rxph    = rxph;
            s_st.last_rssi    = rssi;
            s_st.last_linklbl = linklbl;
            uint16_t copy = len > sizeof(s_st.last_raw) ? sizeof(s_st.last_raw) : len;
            s_st.last_raw_len = len;
            if (dataptr && copy > 0u) {
                memcpy(s_st.last_raw, em_ptr(dataptr), copy);
            }
        } else if (sl && sync_ok && !sl->rx_got_pkt) {
            sl->rx_got_pkt = true;
            s_stats.rx_sync_hits++;
            if (sl->rx_chan & 1u) {
                s_stats.rx_sync_odd++;
            } else {
                s_stats.rx_sync_even++;
            }
            memset(&sl->rx_staged, 0, sizeof(sl->rx_staged));
            sl->rx_staged.is_tx           = false;
            sl->rx_staged.skipped         = false;
            sl->rx_staged.sync_matched    = true;
            sl->rx_staged.chan_1mhz       = sl->rx_chan;
            sl->rx_staged.rx_hdr          = hdr;
            sl->rx_staged.rx_len          = len;
            sl->rx_staged.rssi_dbm        = rssi;
            sl->rx_staged.rxstat          = rxstat;
            sl->rx_staged.slot_tag        = sl->slot_tag;
            sl->rx_staged.rx_timestamp_us = ts_us;
            uint16_t copy = len;
            sl->rx_staged.raw_len = copy;
#ifdef SOFTBR_C3_PROBE
            if (sl->probe != 0u) {
                probe_rx(sl, idx, rxstat, hdr, len, dataptr);
            }
#endif
            if (sl->rx_shift != 0u && sl->rx_shift != 8u) {
                /* the access address at another offset of the sync word (br_pick_offsets): the modem's two bytes and
                 * its payload moved back by its bits, byte by byte (br_frame_from_offset) */
                static uint8_t q[2u + 255u]; /* static: interrupts run on the interrupted task's small stack */
                q[0] = hdr;
                q[1] = len;
                if (dataptr && len > 0u) {
                    memcpy(&q[2], em_ptr(dataptr), len);
                }
                static uint8_t e[BR_RAW_BUF_MAX + 2u];
                const uint16_t n = br_frame_from_offset(sl->rx_sw, sl->rx_shift, q, (uint16_t)(2u + len), e, sizeof e);
                sl->rx_staged.rx_hdr          = e[0];
                sl->rx_staged.rx_len          = e[1];
                sl->rx_staged.raw_len         = n > 2u ? (uint16_t)(n - 2u) : 0u;
                memcpy(sl->rx_staged.raw, &e[2], sl->rx_staged.raw_len);
                sl->rx_staged.rx_timestamp_us = ts_us - sl->rx_shift;
                s_stats.rx_long_sync++;
            } else if (sl->rx_shift != 0u) {
                /* The correlator sat on sync word bits 8..39: the modem's header byte is bits 40..47 (the engine's
                 * rx_len), its length byte bits 48..55, the first byte of the engine's raw_payload; the engine's rx_hdr
                 * is the byte the correlator took (br_long_window_frame). The sync came 8 us later. */
                s_stats.rx_long_sync++;
                if ((rxstat & 0x0004u) != 0u) {
                    s_stats.rx_long_len_err++;
                }
                sl->rx_staged.rx_hdr          = sl->rx_sw_32;
                sl->rx_staged.rx_len          = hdr;
                sl->rx_staged.raw[0]          = len;
                sl->rx_staged.rx_timestamp_us = ts_us - sl->rx_shift;
                copy = (uint16_t)len + 1u > BR_RAW_BUF_MAX ? (uint16_t)(BR_RAW_BUF_MAX - 1u) : len;
                sl->rx_staged.raw_len = (uint16_t)(copy + 1u);
                if (dataptr && copy > 0u) {
                    memcpy(&sl->rx_staged.raw[1], em_ptr(dataptr), copy);
                }
            } else if (dataptr && copy > 0u) {
                memcpy(sl->rx_staged.raw, em_ptr(dataptr), copy);
            }
#ifdef SOFTBR_C3_PROBE
            sl->rx_staged.probe = sl->probe;
#endif
        }
        rx_free();
    }
#ifdef SOFTBR_C3_PROBE
    if (!s_in_selftest) {
        probe_fill_next();
    }
#endif
}

/* Direct hardware frame callback invoked by r_sch_prog_{end,rx,tx,skip}_isr in IRAM */
static void arb_done(c3_arb_elt_t *elt);
static void end_tmr_clear(uint8_t slot_id);
static void end_tmr_now(uint8_t slot_id);

/* When a reception was over and when its item was, after the slot boundary (br_c3_radio_text). */
IRAM_ATTR static void rx_time_note(uint32_t *sum, uint32_t *max, const c3_slot_t *sl)
{
    const uint32_t t = bb_now_us() - sl->rx_anchor_us;
    *sum += t;
    if (t > *max) {
        *max = t;
    }
}

#ifdef SOFTBR_C3_SPROBE
static volatile bool s_sp_on;
static void sp_frm(uint8_t slot_id, uint32_t gen, uint8_t irq_type);
#endif

#if (defined(SOFTBR_C3_PROBE) || defined(SOFTBR_C3_SPROBE)) && !SOFTBR_WITH_INCOMING
#error "the bench probes need the peripheral role (SOFTBR_WITH_INCOMING)"
#endif
/* peripheral role (schedule_rx_reply), below; nothing without it (SOFTBR_WITH_INCOMING 0) */
#define SL_REPLY(sl) (SOFTBR_WITH_INCOMING != 0 && (sl)->reply)
static void rep_rx_irq(c3_slot_t *sl);
static void rep_rx_end(c3_slot_t *sl, uint8_t irq_type);
static void rep_tx_end(uint8_t irq_type);
static void rep_start(uint8_t slot_id);
static void rep_init(void);
static void rep_reaped(c3_slot_t *sl);
static void rep_tx_reaped(void);
static void rep_remark(void);
static bool rep_cancel(uint8_t slot_id);
#define C3_REPLY_SLOT 6u /* the TX slot of pair 3 (CS 6, TXDESC 3, its own TX buffer), kept out of the pool */

/* Arbiter items on air (indexed by slot_id 0..C3_POOL_MAX_SLOTS-1): running sequence number (0 = none),
 * set on start, cleared on end/cancel. */
static volatile uint32_t s_item_running[C3_POOL_MAX_SLOTS];

IRAM_ATTR static void c3_frm_cbk(uint32_t timestamp, uint32_t dummy, uint8_t irq_type)
{
    (void)timestamp;
    TR('E', dummy, irq_type);
    const bool     is_tx   = ((dummy & 0x80000000u) != 0u);
    const uint8_t  slot_id = (uint8_t)(dummy & 0xFFu);
    const uint32_t gen     = (dummy >> 8) & 0x7FFFFFu;

#ifdef SOFTBR_C3_SPROBE
    if (s_sp_on) {
        sp_frm(slot_id, gen, irq_type);
        return;
    }
#endif
    if (s_in_selftest) {
        if ((irq_type == 0u || irq_type == 1u || irq_type == 4u) && slot_id < C3_POOL_MAX_SLOTS) {
            end_tmr_clear(slot_id);
            arb_done(&s_pool[slot_id].elt);
        }
        s_st.irq_mask |= (1u << (irq_type & 7u));
        if (irq_type == 2u) { /* RX */
            drain_rx_descs_isr(slot_id, NULL);
        } else if (irq_type == 0u || irq_type == 1u) { /* EOF / EOF_ABORT */
            if (!is_tx) {
                drain_rx_descs_isr(slot_id, NULL);
            }
            uint32_t eof_hs;
            uint16_t eof_hus;
            bb_time_get(&eof_hs, &eof_hus);
            s_st.eof_hs = eof_hs;
            s_st.eof_hus = eof_hus;
            s_st.eof_count++;
        } else if (irq_type == 4u) { /* SKIP */
            s_st.skip_count++;
        }
        return;
    }

    if (slot_id >= C3_POOL_MAX_SLOTS) {
        return;
    }
    c3_slot_t *sl = &s_pool[slot_id];
    const uint8_t cs = sl->cs_idx;

    /* Ignore stale callbacks from a cancelled or reaped activation of this slot. */
    if (!sl->active || sl->gen != gen) {
        if (irq_type == 2u) {
            rxdesc_check_fn rx_chk  = (rxdesc_check_fn)r_ip_funcs_p[IP_SLOT_RXDESC_CHECK];
            rxdesc_free_fn  rx_free = (rxdesc_free_fn)r_ip_funcs_p[IP_SLOT_RXDESC_FREE];
            for (int guard = 0; guard < 10 && rx_chk(cs); guard++) {
                rx_free();
            }
        }
        return;
    }

    if (irq_type == 0u || irq_type == 1u || irq_type == 4u) {
        end_tmr_clear(slot_id);
        arb_done(&sl->elt); /* the event is over: give the element back to the arbiter (r_lld_test_frm_isr does) */
    }

    if (!is_tx && SL_REPLY(sl)) {
        portENTER_CRITICAL_ISR(&s_mux);
        if (irq_type == 2u) {
            drain_rx_descs_isr(cs, sl);
            rep_rx_irq(sl);
            end_tmr_now(slot_id);
        } else if (irq_type == 0u || irq_type == 1u || irq_type == 4u) {
            if (irq_type != 4u) {
                drain_rx_descs_isr(cs, sl);
                if (sl->rx_got_pkt) {
                    rep_rx_irq(sl);
                }
            }
            rep_rx_end(sl, irq_type);
        }
        portEXIT_CRITICAL_ISR(&s_mux);
        return;
    }
    if (is_tx && slot_id == C3_REPLY_SLOT) {
        if (irq_type == 2u) {
            rxdesc_check_fn rx_chk  = (rxdesc_check_fn)r_ip_funcs_p[IP_SLOT_RXDESC_CHECK];
            rxdesc_free_fn  rx_free = (rxdesc_free_fn)r_ip_funcs_p[IP_SLOT_RXDESC_FREE];
            bool freed = false;
            for (int guard = 0; guard < 10 && rx_chk(cs); guard++) {
                rx_free();
                s_stats.tx_rx_discarded++;
                freed = true;
            }
            if (freed) {
                portENTER_CRITICAL_ISR(&s_mux);
                rep_remark(); /* the next window's packet lands one descriptor on */
                portEXIT_CRITICAL_ISR(&s_mux);
            }
        } else if (irq_type == 0u || irq_type == 1u || irq_type == 4u) {
            portENTER_CRITICAL_ISR(&s_mux);
            rep_tx_end(irq_type);
            portEXIT_CRITICAL_ISR(&s_mux);
        }
        return;
    }

    if (is_tx) {
        if (irq_type == 2u) {
            /* the format-2 TX item's own receive phase: free what it caught, it is not the engine's RX slot */
            rxdesc_check_fn rx_chk  = (rxdesc_check_fn)r_ip_funcs_p[IP_SLOT_RXDESC_CHECK];
            rxdesc_free_fn  rx_free = (rxdesc_free_fn)r_ip_funcs_p[IP_SLOT_RXDESC_FREE];
            for (int guard = 0; guard < 10 && rx_chk(cs); guard++) {
                rx_free();
                s_stats.tx_rx_discarded++;
            }
        } else if (irq_type == 3u) {
            s_stats.tx_irq++;
        } else if (irq_type == 0u || irq_type == 1u) {
            s_stats.tx_eof++;
            const uint32_t tag = sl->slot_tag;
            sl->active = false;
            radio_evt_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.is_tx    = true;
            ev.skipped  = (irq_type == 1u);
            ev.irq_type = irq_type;
            ev.slot_tag = tag;
            evt_push_isr(&ev);
        } else if (irq_type == 4u) {
            s_stats.tx_skip++;
            const uint32_t tag = sl->slot_tag;
            sl->active = false;
            radio_evt_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.is_tx    = true;
            ev.skipped  = true;
            ev.irq_type = irq_type;
            ev.slot_tag = tag;
            evt_push_isr(&ev);
        }
    } else {
        const uint8_t tk = sl->rx_shift != 0u ? 1u : 0u;
        if (irq_type == 2u) {
            s_stats.rx_irq++;
            const bool had = sl->rx_got_pkt;
            drain_rx_descs_isr(cs, sl);
#ifdef SOFTBR_C3_PROBE
            if (!had && sl->rx_got_pkt && sl->probe != 0u) {
                probe_time(sl, 0);
            }
#endif
            if (!had && sl->rx_got_pkt) {
                /* The packet is in, but the item stays on air until it is aborted. End it now instead of at the close
                 * of its window, and let the engine go on: with a second pair in the pool the next one can be queued
                 * before this item's end is reported. */
                s_stats.rx_t_n[tk]++;
                rx_time_note(&s_stats.rx_t_irq_sum[tk], &s_stats.rx_t_irq_max[tk], sl);
                if (s_pool_pairs >= 2u && s_alloc_pairs >= 2u) {
                    sl->rx_staged.irq_type = irq_type;
                    sl->rx_staged.irq_us   = bb_now_us();
                    sl->rx_reported        = true;
                    evt_push_isr(&sl->rx_staged);
                }
                end_tmr_now(slot_id);
            }
        } else if (irq_type == 0u || irq_type == 1u) {
            s_stats.rx_eof++;
            drain_rx_descs_isr(cs, sl);
#ifdef SOFTBR_C3_PROBE
            if (sl->probe != 0u) {
                probe_time(sl, sl->rx_got_pkt ? 1 : 2);
            }
#endif
            if (sl->rx_got_pkt) {
                rx_time_note(&s_stats.rx_t_end_sum[tk], &s_stats.rx_t_end_max[tk], sl);
            } else {
                s_stats.rx_t_empty_n[tk]++;
                rx_time_note(&s_stats.rx_t_empty_sum[tk], &s_stats.rx_t_empty_max[tk], sl);
            }
            if (sl->rx_reported) {
                sl->rx_got_pkt  = false;
                sl->rx_reported = false;
                sl->active      = false;
            } else if (sl->rx_got_pkt) {
                radio_evt_t ev = sl->rx_staged;
                ev.irq_type    = irq_type;
                sl->rx_got_pkt = false;
                sl->active     = false;
                evt_push_isr(&ev);
            } else {
                const uint32_t tag = sl->slot_tag;
                const uint8_t  ch  = sl->rx_chan;
                sl->active = false;
                radio_evt_t ev;
                memset(&ev, 0, sizeof(ev));
                ev.is_tx     = false;
                ev.skipped   = (irq_type == 1u);
                ev.chan_1mhz = ch;
                ev.irq_type  = irq_type;
                ev.slot_tag  = tag;
                evt_push_isr(&ev);
            }
        } else if (irq_type == 4u) {
            s_stats.rx_skip++;
            const uint32_t tag = sl->slot_tag;
            const uint8_t  ch  = sl->rx_chan;
            sl->rx_got_pkt = false;
            sl->active     = false;
            radio_evt_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.is_tx     = false;
            ev.skipped   = true;
            ev.chan_1mhz = ch;
            ev.irq_type  = irq_type;
            ev.slot_tag  = tag;
            evt_push_isr(&ev);
        }
    }
}

static void eng_timer_cb(void *arg)
{
    (void)arg;
    s_timer_fired = true;
    if (s_poll_task) {
        xTaskNotifyGive(s_poll_task);
    }
}

/* Set EM_FT entry for logical channel ch_idx (0..10 -> EM_FT[ch_idx + 1]; 37 -> EM_FT[0]) */
IRAM_ATTR static void set_chan_1mhz(uint8_t ch_idx, uint8_t chan_1mhz)
{
    uint8_t *ft = em_ptr(EM_FT_OFF);
    uint8_t rf_idx = (ch_idx == 37u) ? 0u
                   : (ch_idx == 38u) ? 12u
                   : (ch_idx == 39u) ? 39u
                   : (ch_idx <= 10u) ? (uint8_t)(ch_idx + 1u)
                   : (uint8_t)(ch_idx + 2u);
    ft[rf_idx] = chan_1mhz;
}

IRAM_ATTR static void prep_cs_common(uint8_t cs_idx, uint8_t fmt, uint8_t ch_idx, uint32_t aa, uint32_t crc_init)
{
    volatile uint16_t *cs = cs_ptr(cs_idx);
    cs[CS_W_CNTL]     = fmt;          /* FORMAT in bits 4:0, ant=0 */
    cs[CS_W_LINK]     = (uint16_t)((cs[CS_W_LINK] & ~0x001Fu) | (cs_idx & 0x1Fu)); /* LINKLBL = cs_idx */
    cs[CS_W_THRC]     = 0x1000u;      /* 1M uncoded TX & RX, bit 12 set (as in lld_test) */
    cs[CS_W_SYNCWL]   = (uint16_t)(aa & 0xFFFFu);
    cs[CS_W_SYNCWH]   = (uint16_t)(aa >> 16);
    cs[CS_W_CRCINIT0] = (uint16_t)(crc_init & 0xFFFFu);
    cs[CS_W_CRCINIT1] = (uint16_t)((crc_init >> 16) & 0xFFu);
    cs[CS_W_HOPCNTL]  = (uint16_t)((cs[CS_W_HOPCNTL] & 0xFFC0u) | (ch_idx & 0x3Fu));
}

IRAM_ATTR static void push_et(uint8_t cs_idx, uint32_t dummy, uint32_t time_hs, uint32_t time_hus,
                              uint32_t bw_hus, const uint8_t prio[4])
{
    sch_prog_push_fn push = (sch_prog_push_fn)r_ip_funcs_p[IP_SLOT_SCH_PROG_PUSH];
    sch_prog_params_t p;
    memset(&p, 0, sizeof(p));
    p.frm_cbk   = c3_frm_cbk;
    /* Guard sch_prog.c:555 assert (no two consecutive pushes with identical time_hs) */
    if (time_hs == s_last_push_hs) {
        time_hs = (time_hs + 1u) & 0x0FFFFFFFu;
    }
    s_last_push_hs = time_hs;
    p.time_hs   = time_hs;
    p.time_hus  = time_hus;
    p.bandwidth = bw_hus;
    p.dummy     = dummy;
    p.prio_1    = prio[0];
    p.prio_2    = prio[1];
    p.prio_3    = prio[2];
    p.pti_prio  = prio[3];
    p.cs_idx    = cs_idx;
    p.mode      = 0u; /* BLE */
    TR('P', dummy, (time_hs & 0xFFFFFu) | (time_hus << 20));
    TR('w', bw_hus, prio[0]);
    push(&p);
}

/* ---- Baseband error interrupts: count them instead of asserting ----
 * IDF's r_rwble_isr_hack reads ERRORTYPESTAT (0x60031060) on the error interrupt (INTSTAT bit 8) and passes it to
 * r_ip_funcs_p[0x90c] (r_rwble_isr_hw_fixed), which tolerates only 0x00020000 and 0x00400001; anything else prints
 * DIAG/BB DIAG/FSMERR and asserts (rwble.c 513). Returning 0 skips that. C3, 2026-12-05: 0x00400020 (bit 5, by the
 * DA14531's RivieraWaves map EVT_SCHDL_ENTRY_ERROR, "invalid timing on two consecutive ET entries"). */
#define IP_SLOT_ISR_HW_FIXED (0x90c / 4)
static volatile uint32_t s_err_count;
static volatile uint32_t s_err_or;
static volatile uint32_t s_err_last;
static volatile bool     s_ring_bad;

#if CONFIG_SOFTBR_RW_PROG_TRACE
static void dump_at_first_error(uint32_t err);
#endif

IRAM_ATTR static int err_filter(uint32_t err)
{
    s_err_count++;
    s_err_or  |= err;
    s_err_last = err;
    if ((err & 0x30u) != 0u) {
        s_ring_bad = true; /* bits 4 and 5: the scheduler met two entries too close together, and stands still */
    }
#if CONFIG_SOFTBR_RW_PROG_TRACE
    TR('B', err, s_err_count);
    dump_at_first_error(err);
#endif
    return 0;
}

/* r_sch_arb_insert refuses a fixed-time element that starts before now + rwip_prog_delay half-slots + 500 us
 * (ROM 0x4002fcca..0x4002fd14); rwip_prog_delay comes from sdk_cfg_priv_opts + 0x2c at r_rwip_driver_init. */
extern uint8_t rwip_prog_delay;
static uint32_t s_arb_min_lead_us;

uint32_t br_c3_radio_min_lead_us(void)
{
    return s_arb_min_lead_us;
}

void br_c3_radio_errors(uint32_t *count, uint32_t *or_bits, bool reset)
{
    *count   = s_err_count;
    *or_bits = s_err_or;
    if (reset) {
        s_err_count = 0u;
        s_err_or    = 0u;
    }
}

typedef uint8_t (*sch_arb_insert_fn)(void *elt);
typedef void    (*sch_arb_remove_fn)(void *elt, bool indicate);
extern const uint8_t rwip_priority[];

static bool         s_use_arb;

void br_c3_radio_set_arbiter(bool on)
{
    s_use_arb = on;
}

/* The DTM test formats (28 TX, 29 RX) run until aborted (C3 2026-12-05: live inquiry pairs every 1.25 ms without an
 * abort overran the ET ring, sch_prog.c 560/563). One shared 1 MHz timer covers all pool slots (0..C3_POOL_MAX_SLOTS-1):
 * each started item gets a non-zero sequence number and a pending deadline; the ISR aborts only if that sequence
 * number is still running, then re-arms for the next pending entry. */
#define C3_END_MARGIN_US 40u
/* An abort only ends whatever is on air at that moment. With two or more pairs queued back to back, an item can start
 * late (the one before it ran over), so an abort timed from its planned start can miss it; it then runs forever, the
 * ROM's ring head (sch_prog_env curr) stops and pushes pile up until sch_prog.c 563/560 assert. So after the
 * deadline the ISR checks the item's own ET entry and aborts again every C3_REABORT_US while it is on air or still
 * waiting behind something that is. */
#define C3_REABORT_US    150u
#define C3_REWAIT_MAX    200u /* checks (30 ms) while the item has not started or its end callback is pending */
#define C3_ABORT_TRIES   20u  /* an item still on air after so many aborts (3 ms): the baseband stands still, see ring_unstick */
typedef struct {
    uint32_t seq;    /* 0 = empty */
    uint64_t due_us; /* s_end_tmr counter value when this item must be aborted (then: next check) */
    uint32_t dummy;  /* the item's dummy word, to find its entry in the ROM ring */
    uint16_t waits;
    uint16_t again;  /* aborts for this item so far */
} end_pend_t;

static gptimer_handle_t  s_end_tmr;
static portMUX_TYPE      s_end_mux = portMUX_INITIALIZER_UNLOCKED;
static end_pend_t        s_end_pend[C3_POOL_MAX_SLOTS];
static uint32_t          s_item_seq;
static volatile uint32_t s_end_aborts;
static volatile uint32_t s_end_reaborts;
static bool              s_radio_inited;

void br_c3_radio_set_pool_pairs(uint8_t pairs)
{
    uint8_t limit = s_radio_inited ? s_alloc_pairs : C3_POOL_MAX_PAIRS;
    if (limit > C3_POOL_USE_PAIRS) {
        limit = C3_POOL_USE_PAIRS;
    }
    if (limit < 1u) {
        limit = 1u;
    }
    if (pairs < 1u) {
        pairs = 1u;
    }
    if (pairs > limit) {
        pairs = limit;
    }
    portENTER_CRITICAL(&s_mux);
    s_pool_pairs = pairs;
    s_next_tx    = 0u;
    s_next_rx    = 0u;
    portEXIT_CRITICAL(&s_mux);
}

uint8_t br_c3_radio_get_pool_pairs(void)
{
    return s_pool_pairs;
}

/* Caller holds s_end_mux. Stops any active alarm, then arms for the earliest pending entry. */
IRAM_ATTR static void end_tmr_program_locked(uint64_t now)
{
    gptimer_set_alarm_action(s_end_tmr, NULL);
    bool have = false;
    uint64_t earliest = 0u;
    for (uint8_t i = 0u; i < C3_POOL_MAX_SLOTS; i++) {
        if (s_end_pend[i].seq != 0u && (!have || s_end_pend[i].due_us < earliest)) {
            earliest = s_end_pend[i].due_us;
            have = true;
        }
    }
    if (!have) {
        return;
    }
    if (earliest <= now + 5u) {
        earliest = now + 5u;
    }
    gptimer_alarm_config_t a = {
        .alarm_count = earliest,
        .reload_count = 0u,
        .flags.auto_reload_on_alarm = false,
    };
    gptimer_set_alarm_action(s_end_tmr, &a);
}

IRAM_ATTR static void end_tmr_clear(uint8_t slot_id)
{
    if (slot_id >= C3_POOL_MAX_SLOTS) {
        return;
    }
    portENTER_CRITICAL_ISR(&s_end_mux);
    s_item_running[slot_id] = 0u;
    if (s_end_pend[slot_id].seq != 0u) {
        s_end_pend[slot_id].seq = 0u;
        if (s_end_tmr) {
            uint64_t now = 0u;
            gptimer_get_raw_count(s_end_tmr, &now);
            end_tmr_program_locked(now);
        }
    }
    portEXIT_CRITICAL_ISR(&s_end_mux);
}

/* Ends an item of ours that is on air: its abort is due now (end_tmr_cb checks that it still runs). */
IRAM_ATTR static void end_tmr_now(uint8_t slot_id)
{
    portENTER_CRITICAL_ISR(&s_end_mux);
    end_pend_t *pe = &s_end_pend[slot_id];
    if (s_end_tmr && pe->seq != 0u && s_item_running[slot_id] == pe->seq) {
        uint64_t now = 0u;
        gptimer_get_raw_count(s_end_tmr, &now);
        if (pe->due_us > now) {
            pe->due_us = now;
            end_tmr_program_locked(now);
        }
    }
    portEXIT_CRITICAL_ISR(&s_end_mux);
}

/* ET status (bits 5:3) of the ring entry holding `dummy`: 1 programmed (waiting to start), 2 on air, 3..5 ended
 * (4 aborted), 6 skipped (C3 self-test dumps; sch_prog end/skip ISRs); 0xFF when no valid entry between curr and next
 * holds it. Ring entries (16 bytes): time, frm_cbk, dummy, valid (byte 12). */
IRAM_ATTR static uint8_t et_status_of(uint32_t dummy)
{
    const uint8_t next = sch_prog_env[257] & 15u;
    volatile uint16_t *et = (volatile uint16_t *)em_ptr(EM_ET_OFF);
    for (uint8_t i = sch_prog_env[256] & 15u, n = 0u; i != next && n < 16u; i = (uint8_t)((i + 1u) & 15u), n++) {
        const uint8_t *e = &sch_prog_env[(uint32_t)i * 16u];
        const uint32_t d = (uint32_t)e[8] | ((uint32_t)e[9] << 8) | ((uint32_t)e[10] << 16) | ((uint32_t)e[11] << 24);
        if (e[12] != 0u && d == dummy) {
            return (uint8_t)((et[(uint32_t)i * 8u] >> 3) & 7u);
        }
    }
    return 0xFFu;
}

/* The baseband reads an entry 150 us before its start. When the item before it is still on air then, because something
 * kept the interrupts off and it was ended too late, the entry never starts or the baseband reports an error, its
 * scheduler stands still, and the controller asserts when the ROM's ring is full (sch_prog.c 563 and 560;
 * docs/hardware-hacks.md 119). What gets it going again is what the controller does after some of its scheduler errors
 * (r_sch_prog_hw_reset_try): a soft reset of the core, which keeps the registers and the clock, and a pass over the ring
 * that reports every entry to c3_frm_cbk. This runs in the end timer's interrupt, which cannot come into the
 * controller's own (level 3, the same core). */
IRAM_ATTR static void ring_unstick(bool dead)
{
    portENTER_CRITICAL_ISR(&s_mux);
    const uint8_t  curr = sch_prog_env[256] & 15u;
    const uint8_t *e    = &sch_prog_env[(uint32_t)curr * 16u];
    if (sch_prog_env[258] != 0u && e[12] != 0u) {
        const uint32_t hs = (uint32_t)e[0] | ((uint32_t)e[1] << 8) | ((uint32_t)e[2] << 16) | ((uint32_t)e[3] << 24);
        const uint8_t  st = (((volatile uint16_t *)em_ptr(EM_ET_OFF))[(uint32_t)curr * 8u] >> 3) & 7u;
        uint32_t now_hs;
        uint16_t now_hus;
        bb_time_get(&now_hs, &now_hus);
        /* not read (0) or read and not started (1), and past the end of the half slot it was to start in */
        if (dead || (st <= 1u && br_bb_diff_us(hs, 624u, now_hs, now_hus) < 0)) {
            TR('U', curr | ((uint32_t)st << 8) | (dead ? 0x10000u : 0u), hs);
            REG32(BLE_RWBLECNTL) |= BLE_RWBLECNTL_SOFT_RST;
            for (uint32_t i = 0u; i < 1000u && (REG32(BLE_RWBLECNTL) & BLE_RWBLECNTL_SOFT_RST) != 0u; i++) {
            }
            *((uint8_t *(*)(void))r_ip_funcs_p[IP_SLOT_PROG_RESET_FLAG])() = 1u;
            ((void (*)(void))r_ip_funcs_p[IP_SLOT_PROG_RESET_ALL])();
            s_stats.ring_unstuck++;
        }
    }
    portEXIT_CRITICAL_ISR(&s_mux);
}

IRAM_ATTR static bool end_tmr_cb(gptimer_handle_t t, const gptimer_alarm_event_data_t *ev, void *ctx)
{
    (void)t;
    (void)ctx;
    portENTER_CRITICAL_ISR(&s_end_mux);
    uint64_t now = ev->count_value;
    bool aborted = false, stuck = false, dead = s_ring_bad;
    s_ring_bad = false;
    for (int pass = 0; pass < 2; pass++) {
        for (uint8_t i = 0u; i < C3_POOL_MAX_SLOTS; i++) {
            end_pend_t *pe = &s_end_pend[i];
            if (pe->seq == 0u || pe->due_us > now) {
                continue;
            }
            if (s_item_running[i] != pe->seq) {
                pe->seq = 0u;
                continue;
            }
            const uint8_t st = et_status_of(pe->dummy);
            if (st == 0xFFu) {
                pe->seq = 0u;
                continue;
            }
            /* 2: still on air. 1: past its deadline and not started, so whatever is on air is overrunning it */
            const bool on_air = (st == 1u || st == 2u || st == 7u);
            stuck = stuck || st <= 1u;
            if (on_air && ++pe->again >= C3_ABORT_TRIES) {
                pe->again = 0u;
                dead = true; /* it never started, or does not end */
            }
            if (on_air && !aborted) {
                TR('A', i, st);
                REG32(BLE_RWBLECNTL) |= BLE_RWBLECNTL_ABORT;
                if (pe->waits == 0u) {
                    s_end_aborts++;
                } else {
                    s_end_reaborts++;
                }
                aborted = true;
            }
            if (!on_air && ++pe->waits > C3_REWAIT_MAX) {
                pe->seq = 0u;
                continue;
            }
            if (on_air) {
                pe->waits = 1u;
            }
            pe->due_us = now + C3_REABORT_US;
        }
        gptimer_get_raw_count(s_end_tmr, &now);
    }
    end_tmr_program_locked(now);
    portEXIT_CRITICAL_ISR(&s_end_mux);
    if (stuck || dead) {
        ring_unstick(dead);
    }
    return false;
}

IRAM_ATTR static void end_tmr_arm(uint8_t slot_id, uint32_t dummy, uint32_t hs, uint32_t hus, uint32_t end_off_us)
{
    if (slot_id >= C3_POOL_MAX_SLOTS) {
        return;
    }
    uint32_t now_hs;
    uint16_t now_hus;
    bb_time_get(&now_hs, &now_hus);
    int64_t delay = br_bb_diff_us(hs, hus, now_hs, now_hus) + (int64_t)end_off_us;
    if (delay < 10) {
        delay = 10;
    }
    portENTER_CRITICAL_ISR(&s_end_mux);
    if (++s_item_seq == 0u) {
        s_item_seq = 1u;
    }
    const uint32_t seq = s_item_seq;
    s_item_running[slot_id] = seq;
    if (s_end_tmr) {
        uint64_t now = 0u;
        gptimer_get_raw_count(s_end_tmr, &now);
        s_end_pend[slot_id].seq = seq;
        s_end_pend[slot_id].due_us = now + (uint64_t)delay;
        s_end_pend[slot_id].dummy = dummy;
        s_end_pend[slot_id].waits = 0u;
        s_end_pend[slot_id].again = 0u;
        end_tmr_program_locked(now);
    }
    portEXIT_CRITICAL_ISR(&s_end_mux);
}

static void end_tmr_deinit(void)
{
    if (!s_end_tmr) {
        return;
    }
    gptimer_handle_t tmr = s_end_tmr;
    portENTER_CRITICAL(&s_end_mux);
    s_end_tmr = NULL;
    for (uint8_t i = 0u; i < C3_POOL_MAX_SLOTS; i++) {
        s_end_pend[i].seq = 0u;
        s_item_running[i] = 0u;
    }
    portEXIT_CRITICAL(&s_end_mux);
    gptimer_set_alarm_action(tmr, NULL);
    gptimer_stop(tmr);
    gptimer_disable(tmr);
    gptimer_del_timer(tmr);
}

static int end_tmr_init(void)
{
    gptimer_handle_t tmr = NULL;
    gptimer_config_t c = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000u,
    };
    gptimer_event_callbacks_t cbs = {.on_alarm = end_tmr_cb};

    if (gptimer_new_timer(&c, &tmr) != ESP_OK) {
        printf("c3_radio: end timer alloc failed\n");
        return -1;
    }
    if (gptimer_register_event_callbacks(tmr, &cbs, NULL) != ESP_OK) {
        printf("c3_radio: end timer callback register failed\n");
        gptimer_del_timer(tmr);
        return -1;
    }
    if (gptimer_enable(tmr) != ESP_OK) {
        printf("c3_radio: end timer enable failed\n");
        gptimer_del_timer(tmr);
        return -1;
    }
    if (gptimer_start(tmr) != ESP_OK) {
        printf("c3_radio: end timer start failed\n");
        gptimer_disable(tmr);
        gptimer_del_timer(tmr);
        return -1;
    }
    for (uint8_t i = 0u; i < C3_POOL_MAX_SLOTS; i++) {
        s_end_pend[i].seq = 0u;
        s_item_running[i] = 0u;
    }
    s_end_tmr = tmr;
    return 0;
}

uint32_t br_c3_radio_end_aborts(void)
{
    return s_end_aborts;
}

uint32_t br_c3_radio_end_reaborts(void)
{
    return s_end_reaborts;
}

/* the item goes into the ROM ring for its own time. Caller holds s_mux. */
IRAM_ATTR static void arb_start(c3_arb_elt_t *elt)
{
    /* as r_lld_test_evt_start_cbk: prio_1 from the element, 0, 0, pti 15 */
    const uint8_t prio[4] = {elt->current_prio, 0u, 0u, 15u};
    /* s_mux as for the answer's push (look_cb, the RX interrupt): one ROM ring and s_last_push_hs. On one core the
     * look timer's interrupt (level 1 to 3) cannot come in here (the controller's is level 3), but the lock does not
     * rest on that (review, 2026-12-22) */
    push_et(elt->cs_idx, elt->dummy, elt->time_hs, elt->hus, elt->duration_hus, prio);
    end_tmr_arm(elt->slot_id, elt->dummy, elt->time_hs, elt->hus,
                elt->end_off_us ? elt->end_off_us : elt->duration_hus / 2u + C3_END_MARGIN_US);
    if (!elt->is_tx) {
        rep_start(elt->slot_id);
    }
}

IRAM_ATTR static void arb_start_cb(void *e)
{
    c3_arb_elt_t *elt = (c3_arb_elt_t *)e;
    portENTER_CRITICAL_ISR(&s_mux);
    arb_start(elt);
    portEXIT_CRITICAL_ISR(&s_mux);
#ifdef SOFTBR_C3_PROBE
    if (!elt->is_tx) {
        probe_start(elt->slot_id);
    }
#endif
    s_stats.arb_started++;
}

IRAM_ATTR static void arb_cancel_cb(void *e)
{
    /* the arbiter could not fit it: report the item skipped, as the hardware's skip would */
    c3_arb_elt_t *elt = (c3_arb_elt_t *)e;
    TR('C', elt->dummy, elt->time_hs);
    elt->inserted = false;
    end_tmr_clear(elt->slot_id);
    s_stats.arb_cancelled++;
    c3_frm_cbk(0u, elt->dummy, 4u);
}

IRAM_ATTR static void arb_done(c3_arb_elt_t *elt)
{
    if (s_use_arb && elt->inserted) {
        elt->inserted = false;
        ((sch_arb_remove_fn)r_ip_funcs_p[IP_SLOT_SCH_ARB_REMOVE])(elt, true);
    }
}

/* An element out of the arbiter's list and filled in anew */
static void arb_fill(c3_arb_elt_t *elt, uint8_t cs_idx, uint8_t slot_id, bool is_tx, uint32_t dummy,
                     uint32_t hs, uint32_t hus, uint32_t bw_hus, uint32_t end_off_us)
{
    /* An element still in the arbiter's list asserts when inserted again (sch_arb.c 602; C3 crash loops, 2026-12-05).
     * Our flag can't tell: a cancelled element stays listed. r_sch_arb_remove has no asserts and walks the list, so
     * always take it out first. */
    if (elt->inserted) {
        s_stats.arb_stale_removed++;
    }
    elt->inserted = false;
    ((sch_arb_remove_fn)r_ip_funcs_p[IP_SLOT_SCH_ARB_REMOVE])(elt, false);
    memset(elt, 0, sizeof(*elt));
    /* r_sch_arb_insert asserts (sch_arb.c 517) unless 625 <= duration <= ~0x62000 hus, and (518) hus <= 624: the C3
     * crash-looped on a 304 hus TX element (2026-12-05) */
    elt->time_hs       = hs;
    elt->time_hus      = hus <= 624u ? hus : 624u;
    elt->duration_hus  = bw_hus < 625u ? 625u : bw_hus;
    elt->asap_settings = 0u;
    elt->current_prio  = rwip_priority[12]; /* DTM's entry */
    elt->cb_start      = arb_start_cb;
    elt->cb_cancel     = arb_cancel_cb;
    elt->hus           = hus;
    elt->dummy         = dummy;
    elt->end_off_us    = end_off_us;
    elt->cs_idx        = cs_idx;
    elt->slot_id       = slot_id;
    elt->is_tx         = is_tx;
}

static bool arb_insert(c3_arb_elt_t *elt, uint8_t cs_idx, uint8_t slot_id, bool is_tx, uint32_t dummy,
                       uint32_t hs, uint32_t hus, uint32_t bw_hus, uint32_t end_off_us)
{
    arb_fill(elt, cs_idx, slot_id, is_tx, dummy, hs, hus, bw_hus, end_off_us);
    elt->inserted = true;
    TR('I', dummy, hs);
    if (((sch_arb_insert_fn)r_ip_funcs_p[IP_SLOT_SCH_ARB_INSERT])(elt) != 0u) {
        TR('X', dummy, hs);
        elt->inserted = false;
        s_stats.arb_refused++;
        return false;
    }
    return true;
}

static void force_abort_if_stuck(void)
{
    REG32(BLE_RWBLECNTL) |= BLE_RWBLECNTL_ABORT;
    s_stats.aborts_forced++;
}

#if CONFIG_SOFTBR_RW_PROG_TRACE
/* r_plf_funcs_ro is 0x118 bytes (70 entries) on the C3 and S3 (IDF v5.5.5, nm -S); entries 2 and 3 are the
 * controller's assert_err(cond, file, line) and assert_param(p0, p1, file, line) (sch_prog.o call sites). */
#define C3_PLF_FUNCS_N 70u
typedef void (*assert_err_fn)(const char *cond, const char *file, int line);
typedef void (*assert_param_fn)(int p0, int p1, const char *file, int line);
static void           *s_plf_copy[C3_PLF_FUNCS_N];
static assert_err_fn   s_assert_err_orig;
static assert_param_fn s_assert_param_orig;
static volatile bool   s_tr_dumped;

IRAM_ATTR void br_c3_radio_dump_prog(void)
{
    const uint32_t w = s_tr_w;
    const uint32_t n = w < C3_TR_N ? w : C3_TR_N;
    esp_rom_printf("c3 regs: 000 %08x 010 %08x 050 %08x 060 %08x 104 %08x\n", (unsigned)REG32(0x60031000u),
                   (unsigned)REG32(0x60031010u), (unsigned)REG32(0x60031050u), (unsigned)REG32(0x60031060u),
                   (unsigned)REG32(0x60031104u));
    esp_rom_printf("c3 trace: %u events (last %u), now curr %u next %u nb %u, err %u bits 0x%08x, reap %u cancel %u "
                   "refused %u late %u reabort %u\n", (unsigned)w, (unsigned)n, sch_prog_env[256], sch_prog_env[257],
                   sch_prog_env[258], (unsigned)s_err_count, (unsigned)s_err_or, (unsigned)s_stats.pairs_reaped,
                   (unsigned)s_stats.arb_cancelled, (unsigned)s_stats.arb_refused, (unsigned)s_stats.push_late,
                   (unsigned)s_end_reaborts);
    volatile uint16_t *et = (volatile uint16_t *)em_ptr(EM_ET_OFF);
    for (uint32_t i = 0u; i < 16u; i++) {
        const uint8_t *e = &sch_prog_env[i * 16u];
        if (e[12] == 0u) {
            continue; /* over */
        }
        const uint32_t tm = (uint32_t)e[0] | ((uint32_t)e[1] << 8) | ((uint32_t)e[2] << 16) | ((uint32_t)e[3] << 24);
        const uint32_t d = (uint32_t)e[8] | ((uint32_t)e[9] << 8) | ((uint32_t)e[10] << 16) | ((uint32_t)e[11] << 24);
        esp_rom_printf(" ring %2u time %07x dummy %08x | ET %04x %04x %04x %04x st %u\n", (unsigned)i,
                       (unsigned)tm, (unsigned)d, et[i * 8u], et[i * 8u + 1u], et[i * 8u + 2u],
                       et[i * 8u + 3u], (unsigned)((et[i * 8u] >> 3) & 7u));
    }
    for (uint32_t k = w - n; k != w; k++) {
        const c3_tr_t *t = &s_tr[k % C3_TR_N];
        esp_rom_printf(" %c hs %07x.%03u c%u n%u nb%u a %08x b %08x\n", t->ev, (unsigned)t->hs, (unsigned)t->hus,
                       (unsigned)(t->cnn >> 4), (unsigned)(t->cnn & 15u), (unsigned)t->nb, (unsigned)t->a,
                       (unsigned)t->b);
    }
}

IRAM_ATTR static void dump_at_first_error(uint32_t err)
{
    if (!s_tr_dumped) {
        s_tr_dumped = true;
        esp_rom_printf("c3 trace: baseband error 0x%08x\n", (unsigned)err);
        br_c3_radio_dump_prog();
    }
}

IRAM_ATTR static void hook_assert_err(const char *cond, const char *file, int line)
{
    if (!s_tr_dumped) {
        s_tr_dumped = true;
        esp_rom_printf("c3 trace: assert %s %d\n", file ? file : "?", line);
        br_c3_radio_dump_prog();
    }
    s_assert_err_orig(cond, file, line);
}

IRAM_ATTR static void hook_assert_param(int p0, int p1, const char *file, int line)
{
    if (!s_tr_dumped) {
        s_tr_dumped = true;
        esp_rom_printf("c3 trace: assert %s %d (%d, %d)\n", file ? file : "?", line, p0, p1);
        br_c3_radio_dump_prog();
    }
    s_assert_param_orig(p0, p1, file, line);
}

static void hook_controller_asserts(void)
{
    memcpy(s_plf_copy, r_plf_funcs_p, sizeof(s_plf_copy));
    s_assert_err_orig   = (assert_err_fn)s_plf_copy[2];
    s_assert_param_orig = (assert_param_fn)s_plf_copy[3];
    s_plf_copy[2] = (void *)hook_assert_err;
    s_plf_copy[3] = (void *)hook_assert_param;
    r_plf_funcs_p = s_plf_copy;
}
#else
void br_c3_radio_dump_prog(void)
{
}
#endif

int br_c3_radio_init(void)
{
    if (s_radio_inited) {
        return 0;
    }
    if (!r_ip_funcs_p || !r_plf_funcs_p || !r_modules_funcs_p || !p_lld_env) {
        printf("c3_radio: ROM table pointer NULL (ip=%p plf=%p mod=%p lld=%p)\n",
               (void *)r_ip_funcs_p, (void *)r_plf_funcs_p, (void *)r_modules_funcs_p, p_lld_env);
        return -1;
    }
    em_addr_fn at = (em_addr_fn)r_plf_funcs_p[PLF_SLOT_EM_ADDR];
    s_em_et  = (uint8_t *)at(EM_ET_OFF);
    s_em_ft  = (uint8_t *)at(EM_FT_OFF);
    s_em_cs  = (uint8_t *)at(EM_CS_OFF);
    s_em_rxd = (uint8_t *)at(EM_RXDESC_OFF);
    s_em_txd = (uint8_t *)at(EM_TXDESC_OFF);
    /* Internal RAM: the radio interrupts read both. */
    if (!s_pool) {
        s_pool = heap_caps_calloc(C3_POOL_MAX_SLOTS, sizeof(*s_pool), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!s_evt_q) {
        s_evt_q = heap_caps_calloc(EVT_Q_LEN, sizeof(*s_evt_q), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!s_pool || !s_evt_q) {
        printf("c3_radio: out of memory for the slot pool and event queue\n");
        return -1;
    }
#if CONFIG_SOFTBR_RW_PROG_TRACE
    hook_controller_asserts();
#endif
    if (end_tmr_init() != 0) {
        return -1;
    }
#ifdef SOFTBR_C3_PROBE
    probe_init();
#endif
    rep_init();

    /* Create software timer for br_engine */
    const esp_timer_create_args_t ta = {
        .callback = eng_timer_cb,
        .name = "br_eng_tmr",
    };
    if (esp_timer_create(&ta, &s_eng_timer) != ESP_OK) {
        printf("c3_radio: esp_timer_create failed\n");
        end_tmr_deinit();
        return -1;
    }

    /* Initialize pool slot descriptors and allocate one 255-byte EM TX buffer per TX pool slot. */
    memset(s_pool, 0, C3_POOL_MAX_SLOTS * sizeof(*s_pool));
    for (uint8_t i = 0u; i < C3_POOL_MAX_SLOTS; i++) {
        s_pool[i].slot_id   = i;
        s_pool[i].cs_idx    = i;
        s_pool[i].ch_idx    = i;
        s_pool[i].is_tx     = ((i & 1u) == 0u);
        s_pool[i].txdesc_em = s_pool[i].is_tx ? (uint16_t)(EM_TXDESC_OFF + (uint16_t)(i / 2u) * EM_TXDESC_STRIDE) : 0u;
    }

    acl_tx_alloc_fn tx_alloc = (acl_tx_alloc_fn)r_ip_funcs_p[IP_SLOT_ACL_TX_ALLOC];
    s_alloc_pairs = 0u;
    for (uint8_t k = 0u; k < C3_POOL_MAX_PAIRS; k++) {
        uint16_t buf_em = tx_alloc(255u);
        if (!buf_em) {
            if (k == 0u) {
                printf("c3_radio: ble_util_buf_acl_tx_alloc(255) failed\n");
                esp_timer_delete(s_eng_timer);
                s_eng_timer = NULL;
                end_tmr_deinit();
                return -1;
            }
            printf("c3_radio: ACL TX pool exhausted after %u buffers; capping pool to %u pairs\n",
                   (unsigned)k, (unsigned)k);
            break;
        }
        s_pool[k * 2u].tx_buf_em = buf_em;
        s_alloc_pairs = (uint8_t)(k + 1u);
    }
    s_tx_buf_em = s_pool[0].tx_buf_em;
    if (s_pool_pairs > s_alloc_pairs) {
        s_pool_pairs = s_alloc_pairs;
    }
    if (s_pool_pairs > C3_POOL_USE_PAIRS) {
        s_pool_pairs = C3_POOL_USE_PAIRS; /* pair 3's TX slot is the peripheral role's answer item (C3_REPLY_SLOT) */
    }
    if (SOFTBR_WITH_INCOMING != 0 && s_pool[C3_REPLY_SLOT].tx_buf_em == 0u) {
        printf("c3_radio: no TX buffer for the peripheral role's answers (%u of 4): no peripheral role\n",
               (unsigned)s_alloc_pairs);
    }
    if (s_pool_pairs < 1u) {
        s_pool_pairs = 1u;
    }
    s_next_tx = 0u;
    s_next_rx = 0u;

    /* Prevent BT controller sleep while Soft-BR owns the baseband */
    prevent_sleep_fn no_sleep = (prevent_sleep_fn)r_modules_funcs_p[MOD_SLOT_PREVENT_SLEEP];
    no_sleep(0x0200u);

    /* Configure TX power on CS 0, then mirror CS_W_TXPWR to the other TX pool CS slots. */
    set_txpwr_fn set_pwr = (set_txpwr_fn)r_ip_funcs_p[IP_SLOT_SET_TX_PWR];
    set_pwr(C3_CS_TX, CS_FMT_TX_TEST);
    const uint16_t txpwr_word = cs_ptr(C3_CS_TX)[CS_W_TXPWR];
    for (uint8_t k = 1u; k < s_alloc_pairs; k++) {
        cs_ptr(s_pool[k * 2u].cs_idx)[CS_W_TXPWR] = txpwr_word;
    }

    /* Disable forced AGC like lld_test_start */
    force_agc_fn force_agc = (force_agc_fn)r_modules_funcs_p[MOD_SLOT_FORCE_AGC];
    force_agc(false);

    /* count baseband errors instead of asserting on them */
    void *orig_filter = r_ip_funcs_p[IP_SLOT_ISR_HW_FIXED];
    r_ip_funcs_p[IP_SLOT_ISR_HW_FIXED] = (void *)err_filter;
    /* earliest start the arbiter takes, plus 150 us for our own push */
    /* The arbiter's start callback comes rwip_prog_delay half-slots before the item, and an insert must be 500 us
     * earlier still. The default of 3 is for LE, which does not run here. 1 leaves the callback 312 us to push the
     * item, which needs 175 (docs/re/c3-slave-timing.md 1.3, 1.4), and every exchange is 625 us shorter. */
    rwip_prog_delay = 1u;
    s_arb_min_lead_us = ((uint32_t)rwip_prog_delay * 625u + 1000u) / 2u + C3_ARB_MARGIN_US;
    s_radio_inited = true;
    printf("c3_radio: rwip_prog_delay=%u half-slots -> arbiter needs >= %lu us lead (using %lu); error filter %p -> %p\n",
           (unsigned)rwip_prog_delay, (unsigned long)(((uint32_t)rwip_prog_delay * 625u + 1000u) / 2u),
           (unsigned long)s_arb_min_lead_us, orig_filter, (void *)err_filter);
    printf("c3_radio: init ok (pool=%u/%u pairs, CS 0..%u, tx_buf0=0x%04x, ip=%p plf=%p lld=%p)\n",
           (unsigned)s_pool_pairs, (unsigned)s_alloc_pairs, (unsigned)(s_pool_pairs * 2u - 1u),
           s_tx_buf_em, (void *)r_ip_funcs_p, (void *)r_plf_funcs_p, p_lld_env);
    return 0;
}

void br_c3_radio_dump_hw(void)
{
    uint32_t rwble  = REG32(BLE_RWBLECNTL);
    uint32_t ft_ptr = REG32(BLE_FT_PTR);
    uint32_t rftest = REG32(BLE_RFTESTCNTL);
    uint8_t *ft     = em_ptr(EM_FT_OFF);
    volatile uint16_t *cs0 = cs_ptr(0);
    volatile uint16_t *cs1 = cs_ptr(1);

    printf("hw: RWBLECNTL=0x%08lx FT_PTR=0x%08lx RFTESTCNTL=0x%08lx\n",
           (unsigned long)rwble, (unsigned long)ft_ptr, (unsigned long)rftest);
    printf("hw: EM_FT[0..7]=%u,%u,%u,%u,%u,%u,%u,%u  EM_FT[36..39]=%u,%u,%u,%u\n",
           ft[0], ft[1], ft[2], ft[3], ft[4], ft[5], ft[6], ft[7],
           ft[36], ft[37], ft[38], ft[39]);
    printf("hw: CS0[0..3]=0x%04x,0x%04x,0x%04x,0x%04x  CS1[0..3]=0x%04x,0x%04x,0x%04x,0x%04x\n",
           cs0[0], cs0[1], cs0[2], cs0[3], cs1[0], cs1[1], cs1[2], cs1[3]);

    uint32_t hs0, hs1;
    uint16_t hus0, hus1;
    bb_time_get(&hs0, &hus0);
    int64_t  e0 = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(20));
    bb_time_get(&hs1, &hus1);
    int64_t  e1 = esp_timer_get_time();
    printf("hw: clock check 20ms -> bb_dt=%lld us, esp_dt=%lld us\n",
           (long long)br_bb_diff_us(hs1, hus1, hs0, hus0), (long long)(e1 - e0));
}

static void dump_et_state(const char *tag, uint8_t et_idx)
{
    volatile uint16_t *et = (volatile uint16_t *)(em_ptr(EM_ET_OFF) + (uint32_t)(et_idx & 15u) * 16u);
    uint32_t errstat = REG32(0x60031050u);
    uint32_t intstat = REG32(0x60031010u);
    uint32_t actfifo = REG32(0x60031104u);
    printf("  [%s] ET[%u]=%04x %04x %04x %04x %04x %04x %04x %04x (st=%u) | prog(c=%u n=%u nb=%u) err=0x%08lx int=0x%08lx fifo=0x%08lx\n",
           tag, (unsigned)et_idx, et[0], et[1], et[2], et[3], et[4], et[5], et[6], et[7],
           (unsigned)((et[0] >> 3) & 7u),
           (unsigned)sch_prog_env[256], (unsigned)sch_prog_env[257], (unsigned)sch_prog_env[258],
           (unsigned long)errstat, (unsigned long)intstat, (unsigned long)actfifo);
}

static void run_rx_selftest(const char *label, uint8_t cs_idx, uint8_t ch_idx, uint8_t chan_1mhz,
                            bool whit_dsb, uint32_t rftest_val, uint16_t win_halfslots)
{
    memset(&s_st, 0, sizeof(s_st));
    s_in_selftest = true;
    uint8_t et_before = sch_prog_env[257];

    portENTER_CRITICAL(&s_mux);
    if (whit_dsb) {
        REG32(BLE_RWBLECNTL) |= BLE_RWBLECNTL_WHIT_DSB;
    } else {
        REG32(BLE_RWBLECNTL) &= ~BLE_RWBLECNTL_WHIT_DSB;
    }
    REG32(BLE_RFTESTCNTL) = rftest_val;

    set_chan_1mhz(ch_idx, chan_1mhz);
    prep_cs_common(cs_idx, CS_FMT_RX_TEST, ch_idx, 0x8E89BED6u, 0x555555u);
    volatile uint16_t *cs = cs_ptr(cs_idx);
    cs[CS_W_RXWINSZDEF] = (uint16_t)(0x8000u | (win_halfslots & 0x7FFFu));
    cs[CS_W_RXMAXBUF]   = 255u;
    cs[CS_W_RXMAXTIME]  = 0u;
    cs[74 / 2] = 0u;
    cs[76 / 2] = 0u;
    cs[78 / 2] = 0u;

    uint32_t hs;
    uint16_t hus;
    bb_time_get(&hs, &hus);
    hs = (hs + 4u) & 0x0FFFFFFFu;
    uint32_t bw_hus = (uint32_t)win_halfslots * 625u;
    push_et(cs_idx, c3_make_dummy(false, cs_idx, 0u), hs, 0u, bw_hus, s_prio);
    portEXIT_CRITICAL(&s_mux);

    uint32_t wait_ms = (uint32_t)win_halfslots / 3u + 50u;
    for (uint32_t i = 0; i < wait_ms && s_st.eof_count == 0u && s_st.skip_count == 0u; i++) {
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    bool aborted = false;
    if (s_st.eof_count == 0u && s_st.skip_count == 0u) {
        aborted = true;
        portENTER_CRITICAL(&s_mux);
        REG32(BLE_RFTESTCNTL) = 0u;
        force_abort_if_stuck();
        portEXIT_CRITICAL(&s_mux);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    s_in_selftest = false;

    int64_t dur_us = s_st.eof_count ? br_bb_diff_us(s_st.eof_hs, s_st.eof_hus, hs, 0u) : 0;
    printf("st %-22s: irq=0x%lx rx=%lu eof=%lu skip=%lu ab=%d dur=%lld us",
           label, (unsigned long)s_st.irq_mask, (unsigned long)s_st.rx_count,
           (unsigned long)s_st.eof_count, (unsigned long)s_st.skip_count, (int)aborted, (long long)dur_us);
    if (s_st.rx_count > 0u) {
        printf(" | stat=0x%04x ph=0x%04x rssi=%d lbl=%u raw(%u):",
               s_st.last_rxstat, s_st.last_rxph, (int)s_st.last_rssi,
               (unsigned)s_st.last_linklbl, (unsigned)s_st.last_raw_len);
        uint16_t n = s_st.last_raw_len > 10u ? 10u : s_st.last_raw_len;
        for (uint16_t i = 0; i < n; i++) {
            printf(" %02x", s_st.last_raw[i]);
        }
    }
    printf("\n");
    dump_et_state(label, et_before);
}

static void run_tx_selftest(const char *label, uint8_t fmt, uint32_t rftest_val)
{
    memset(&s_st, 0, sizeof(s_st));
    s_in_selftest = true;
    uint8_t et_before = sch_prog_env[257];
    uint8_t *tx_payload = em_ptr(s_tx_buf_em);
    memset(tx_payload, 0xAA, 16);
    volatile uint16_t *txd = (volatile uint16_t *)em_ptr(EM_TXDESC_OFF);

    portENTER_CRITICAL(&s_mux);
    REG32(BLE_RWBLECNTL) |= BLE_RWBLECNTL_WHIT_DSB;
    REG32(BLE_RFTESTCNTL) = rftest_val;
    txd[0] = 0x0000u;           /* TXDONE=0, TXNEXTPTR=0 */
    txd[1] = (uint16_t)((16u << 8) | 0x00u);
    txd[2] = s_tx_buf_em;

    set_chan_1mhz(C3_CH_TX, 2u); /* 2404 MHz */
    prep_cs_common(C3_CS_TX, fmt, C3_CH_TX, 0x55555555u, 0x555555u);
    volatile uint16_t *cs = cs_ptr(C3_CS_TX);
    cs[CS_W_TXDESCPTR] = EM_TXDESC_OFF;
    cs[CS_W_RXWINSZDEF] = 20u;
    cs[68 / 2] = 0u;
    cs[70 / 2] = 0u;
    cs[72 / 2] = 0u;
    if (s_tx_ant) {
        /* as r_lld_test_evt_start_cbk: the radio arbiter's antenna for this activity into CNTL bits 7 (TX), 6 (RX) */
        get_ant_fn get_ant = (get_ant_fn)r_modules_funcs_p[MOD_SLOT_GET_ANT];
        uint8_t ant_tx = 0u, ant_rx = 0u;
        get_ant(fmt, 0u, &ant_tx, &ant_rx);
        cs[CS_W_CNTL] = (uint16_t)((cs[CS_W_CNTL] & ~0x00C0u) | ((ant_tx & 1u) << 7) | ((ant_rx & 1u) << 6));
    }
    if (s_cs_override) {
        for (int i = 0; i < CS_HALFWORDS; i++) {
            cs[i] = s_cs_override[i];
        }
        REG32(BLE_RFTESTCNTL) = s_rftest_override;
    }

    uint32_t hs;
    uint16_t hus;
    bb_time_get(&hs, &hus);
    hs = (hs + 4u) & 0x0FFFFFFFu;
    push_et(C3_CS_TX, c3_make_dummy(true, C3_CS_TX, 0u), hs, 0u, 2500u, s_prio);
    portEXIT_CRITICAL(&s_mux);

    for (int i = 0; i < 20 && s_st.eof_count == 0u && s_st.skip_count == 0u; i++) {
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    bool aborted = false;
    if (s_st.eof_count == 0u && s_st.skip_count == 0u) {
        aborted = true;
        portENTER_CRITICAL(&s_mux);
        REG32(BLE_RFTESTCNTL) = 0u;
        force_abort_if_stuck();
        portEXIT_CRITICAL(&s_mux);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    s_in_selftest = false;
    printf("st %-22s: irq=0x%lx eof=%lu skip=%lu ab=%d dur=%lld us\n",
           label, (unsigned long)s_st.irq_mask, (unsigned long)s_st.eof_count,
           (unsigned long)s_st.skip_count, (int)aborted,
           (long long)(s_st.eof_count ? br_bb_diff_us(s_st.eof_hs, s_st.eof_hus, hs, 0u) : 0));
    dump_et_state(label, et_before);
}

void br_c3_radio_self_test(void)
{
    printf("=== Phase 1: C3 baseband single-shot TX & raw RX self-tests\n");

    /* Run RX tests FIRST so a stuck TX can't mask them! */
    /* 1a: BLE Ch 37 (2402 MHz, CH_IDX=37) RX with whitening ON, INFINITERX=0 */
    run_rx_selftest("rx ch37 whit=ON inf=0",  C3_CS_RX, 37u, 0u, false, 0u, 480u);

    /* 1b: Same with INFINITERX=1 (aborted after 150ms) if 1a didn't receive */
    if (s_st.rx_count == 0u) {
        run_rx_selftest("rx ch37 whit=ON inf=1", C3_CS_RX, 37u, 0u, false, BLE_RFTEST_INFINITERX, 480u);
    }

    /* 1c: BLE Ch 37 RX with whitening OFF (proves A-RAW: raw bytes on CRCERR!) */
    run_rx_selftest("rx ch37 whit=OFF", C3_CS_RX, 37u, 0u, true, 0u, 480u);

    /* 1d: Remapped CH_IDX=1 -> EM_FT[2]=0 (2402 MHz) with whitening ON (proves CH_IDX->EM_FT!) */
    run_rx_selftest("rx remap ch1->2402", C3_CS_RX, C3_CH_RX, 0u, false, 0u, 480u);

    /* 1e: Single-shot TX tests: FMT=28 (TX_TEST, inf=0), FMT=28 (inf=1), FMT=2 (MST_BEGIN) */
    /* no format-28 TX here: at priority 20 it never runs and breaks the ROM's ET ring (C3, 2026-12-04) */
    run_tx_selftest("tx fmt02 mst",   2u, 0u);

    /* Restore EM_FT[0..2] */
    set_chan_1mhz(37u, 0u);
    set_chan_1mhz(0u, 2u);
    set_chan_1mhz(1u, 4u);
}

/* ---- TX diagnosis: the ROM's own DTM transmitter as the reference, then our TX with one difference at a time ---- */

static volatile uint32_t s_vhci_evts;
static int diag_vhci_recv(uint8_t *data, uint16_t len)
{
    (void)data;
    (void)len;
    s_vhci_evts++;
    return 0;
}
static void diag_vhci_avail(void) {}
static const esp_vhci_host_callback_t s_diag_vhci = {
    .notify_host_send_available = diag_vhci_avail,
    .notify_host_recv           = diag_vhci_recv,
};

static void diag_hci(const uint8_t *cmd, uint16_t len)
{
    uint8_t buf[16];
    memcpy(buf, cmd, len);
    for (int i = 0; i < 100 && !esp_vhci_host_check_send_available(); i++) {
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    uint32_t before = s_vhci_evts;
    esp_vhci_host_send_packet(buf, len);
    for (int i = 0; i < 100 && s_vhci_evts == before; i++) {
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

void br_c3_radio_dtm_tx(uint8_t ble_chan, uint8_t len, uint8_t pattern, uint32_t ms)
{
    esp_vhci_host_register_callback(&s_diag_vhci);
    const uint8_t tx_test[] = {0x01, 0x1e, 0x20, 0x03, ble_chan, len, pattern};
    static const uint8_t test_end[] = {0x01, 0x1f, 0x20, 0x00};
    diag_hci(tx_test, sizeof tx_test);
    vTaskDelay(pdMS_TO_TICKS(30));
    volatile uint16_t *txd = (volatile uint16_t *)em_ptr(EM_TXDESC_OFF);
    const uint8_t *pl = em_ptr(txd[2]);
    volatile uint16_t *cs0 = cs_ptr(0);
    printf("DTMTX RWBLECNTL %08lx RFTESTCNTL %08lx TXDESC %04x %04x %04x payload %02x %02x %02x %02x\n",
           (unsigned long)REG32(BLE_RWBLECNTL), (unsigned long)REG32(BLE_RFTESTCNTL), txd[0], txd[1], txd[2],
           pl[0], pl[1], pl[2], pl[3]);
    printf("DTMTX CS0");
    for (int i = 0; i < CS_HALFWORDS; i++) {
        printf(" %04x", cs0[i]);
    }
    printf("\n");
    vTaskDelay(pdMS_TO_TICKS(ms));
    diag_hci(test_end, sizeof test_end);
    vTaskDelay(pdMS_TO_TICKS(5));
    REG32(BLE_RFTESTCNTL) = 0u;
}

void br_c3_radio_tx_diag(void)
{
    static uint16_t dtm_cs[CS_HALFWORDS];
    printf("=== Phase 1T: TX diagnosis\n");
    esp_vhci_host_register_callback(&s_diag_vhci);
    /* no HCI Reset: it re-initialises the controller's buffer pools and our EM TX buffer stops mapping (first run:
     * store fault in run_tx_selftest's memset right after it) */
    static const uint8_t tx_test[] = {0x01, 0x1e, 0x20, 0x03, 0x01, 0x25, 0x00}; /* LE Transmitter Test, 2404 MHz, 37 B PRBS9 */
    static const uint8_t test_end[] = {0x01, 0x1f, 0x20, 0x00};
    uint8_t et_before = sch_prog_env[257];
    diag_hci(tx_test, sizeof tx_test);
    vTaskDelay(pdMS_TO_TICKS(30));
    /* the reference: what the ROM programmed for a TX that works */
    uint32_t rwble  = REG32(BLE_RWBLECNTL);
    uint32_t rftest = REG32(BLE_RFTESTCNTL);
    volatile uint16_t *cs0 = cs_ptr(0);
    for (int i = 0; i < CS_HALFWORDS; i++) {
        dtm_cs[i] = cs0[i];
    }
    volatile uint16_t *txd = (volatile uint16_t *)em_ptr(EM_TXDESC_OFF);
    uint8_t et_now = sch_prog_env[257];
    printf("dtm: RWBLECNTL=0x%08lx RFTESTCNTL=0x%08lx TXDESC=%04x %04x %04x  ET pushes %u -> %u\n",
           (unsigned long)rwble, (unsigned long)rftest, txd[0], txd[1], txd[2], (unsigned)et_before, (unsigned)et_now);
    printf("dtm: CS0 =");
    for (int i = 0; i < CS_HALFWORDS; i++) {
        printf(" %04x", dtm_cs[i]);
    }
    printf("\n");
    dump_et_state("dtm last ET", (uint8_t)((et_now + 15u) & 15u));
    diag_hci(test_end, sizeof test_end);
    vTaskDelay(pdMS_TO_TICKS(5));

    /* our TX, one difference at a time. First C3 capture of the DTM reference (2026-12-04): CNTL 0x001c (antenna
     * bits 0, so not those), HOPCNTL 0, TXPWR 0x000b, TXDESCPTR 0x1400, RFTESTCNTL 0x1800 (infinite TX + PRBS payload),
     * ET word 6 (priorities) 0x0000 where ours is 0x1414, and ET word 0 0x2812 where ours is 0xa0x2. */
    run_tx_selftest("V0 as before", CS_FMT_TX_TEST, 0u);
    s_prio[0] = 0u; s_prio[1] = 0u; s_prio[2] = 0u; s_prio[3] = 15u;
    run_tx_selftest("V2 DTM priorities 0/0/0", CS_FMT_TX_TEST, 0u);
    s_cs_override     = dtm_cs;
    s_rftest_override = rftest;
    run_tx_selftest("V3 +DTM CS+RFTEST", CS_FMT_TX_TEST, rftest);
    s_cs_override = NULL;
    /* format 2 (BLE master connection event) TX completed in the self-test of the same run: TX then RX in one item */
    run_tx_selftest("V4 fmt 2, prio 0", 2u, 0u);
    s_prio[0] = 20u; s_prio[1] = 20u; s_prio[2] = 20u; s_prio[3] = 15u;
    run_tx_selftest("V5 fmt 2, prio 20", 2u, 0u);
    REG32(BLE_RFTESTCNTL) = 0u;
}

/* ---- Arbiter self-test: which kind of item makes the baseband's state machine fail (FSMERR 2, rwble.c 513, C3
 * 2026-12-05)? Each stage prints before it starts, so a crash still shows which one. ---- */
/* sch_arb_env (ROM 0x3fcdfbac): +0 waiting list head, +8 current element, +12 cancelled list (r_sch_arb_remove,
 * r_sch_arb_event_start_isr). Printed to see whether later items sit in the list with the arbiter timer unarmed. */
extern uint32_t sch_arb_env[];

static void arb_dump(const char *tag, int i)
{
    uint32_t hs;
    uint16_t hus;
    bb_time_get(&hs, &hus);
    const c3_arb_elt_t *h = (const c3_arb_elt_t *)sch_arb_env[0];
    printf("  arb %s #%d: now %lu.%u | head %p (t %lu) cur %p canc %p | tgt ec=%08lx f0=%08lx intcntl=%08lx raw=%08lx\n",
           tag, i, (unsigned long)hs, (unsigned)hus, (void *)sch_arb_env[0], (unsigned long)(h ? h->time_hs : 0u),
           (void *)sch_arb_env[2], (void *)sch_arb_env[3], (unsigned long)REG32(0x600310ecu),
           (unsigned long)REG32(0x600310f0u), (unsigned long)REG32(0x6003100cu), (unsigned long)REG32(0x60031014u));
}

static uint32_t s_stage_rftest; /* RFTESTCNTL for arb_stage items (beacon payload checks) */
static uint8_t  s_stage_hdr;    /* PDU header byte for arb_stage TX items (beacon payload checks) */
static uint8_t  s_stage_fmt = CS_FMT_TX_TEST; /* CS format for arb_stage TX items */

static void arb_stage(const char *label, bool do_tx, bool do_rx, uint32_t rx_gap_hs, bool abort_each, uint8_t chan_1mhz,
                      int n_items, bool quiet, uint32_t aa, uint16_t rx_win_us)
{
    if (!quiet) {
        printf("arb stage %s: start\n", label);
    }
    vTaskDelay(pdMS_TO_TICKS(20)); /* let the line out before anything can crash */
    const bool use_arb = s_use_arb;
    s_use_arb = true;
    memset(&s_st, 0, sizeof(s_st));
    const br_c3_stats_t before = s_stats;
    const uint32_t err0 = s_err_count;
    s_err_or = 0u;
    /* far enough ahead for the arbiter (rwip_prog_delay half-slots + 500 us), in half-slots, plus one */
    const uint32_t lead_hs = (s_arb_min_lead_us * 2u + 624u) / 625u + 1u;
    s_in_selftest = true;

    /* a payload an SDR can tell from the alternating lead and from a constant carrier */
    static const uint8_t pattern[16] = {0x00, 0xFF, 0x00, 0xFF, 0xF0, 0xF0, 0x0F, 0x0F,
                                        0x33, 0x33, 0xCC, 0xCC, 0x12, 0x34, 0x56, 0x78};
    uint8_t *tx_payload = em_ptr(s_tx_buf_em);
    memcpy(tx_payload, pattern, sizeof(pattern));
    volatile uint16_t *txd = (volatile uint16_t *)em_ptr(EM_TXDESC_OFF);
    portENTER_CRITICAL(&s_mux);
    REG32(BLE_RWBLECNTL) |= BLE_RWBLECNTL_WHIT_DSB;
    REG32(BLE_RFTESTCNTL) = s_stage_rftest;
    txd[0] = 0x0000u;
    txd[1] = (uint16_t)((16u << 8) | s_stage_hdr);
    txd[2] = s_tx_buf_em;
    set_chan_1mhz(C3_CH_TX, chan_1mhz);
    prep_cs_common(C3_CS_TX, s_stage_fmt, C3_CH_TX, aa, 0x555555u);
    volatile uint16_t *cst = cs_ptr(C3_CS_TX);
    cst[CS_W_TXDESCPTR]  = EM_TXDESC_OFF;
    cst[CS_W_RXWINSZDEF] = 20u;
    set_chan_1mhz(C3_CH_RX, chan_1mhz);
    prep_cs_common(C3_CS_RX, CS_FMT_RX_TEST, C3_CH_RX, aa, 0x555555u);
    volatile uint16_t *csr = cs_ptr(C3_CS_RX);
    csr[CS_W_RXWINSZDEF] = rx_win_us;
    csr[CS_W_RXMAXBUF]   = 255u;
    csr[CS_W_RXMAXTIME]  = 0u;
    portEXIT_CRITICAL(&s_mux);

    for (int i = 0; i < n_items; i++) {
        uint32_t hs;
        uint16_t hus;
        bb_time_get(&hs, &hus);
        hs = (hs + lead_hs) & 0x0FFFFFFFu;
        portENTER_CRITICAL(&s_mux);
        if (do_tx) {
            arb_insert(&s_pool[0].elt, C3_CS_TX, 0u, true, c3_make_dummy(true, 0u, 0u), hs, 0u, 625u, 0u);
        }
        if (do_rx) {
            arb_insert(&s_pool[1].elt, C3_CS_RX, 1u, false, c3_make_dummy(false, 1u, 0u),
                       do_tx ? ((hs + rx_gap_hs) & 0x0FFFFFFFu) : hs, 0u, (uint32_t)rx_win_us * 2u, 0u);
        }
        portEXIT_CRITICAL(&s_mux);
        if (i < 3 && !quiet) {
            arb_dump("inserted", i);
            vTaskDelay(pdMS_TO_TICKS(2));
            arb_dump("+2 ms", i);
        }
        if (abort_each) {
            /* DTM's test formats run until aborted (HCI LE Test End -> r_lld_test_stop sets RWBLECNTL bit 26); end
             * each one after it has had its time, so the next can start */
            vTaskDelay(pdMS_TO_TICKS(4));
            portENTER_CRITICAL(&s_mux);
            force_abort_if_stuck();
            portEXIT_CRITICAL(&s_mux);
            vTaskDelay(pdMS_TO_TICKS(4));
        } else {
            /* the element is reused: the next insert must wait until this item is over (lead + window) */
            vTaskDelay(pdMS_TO_TICKS(do_rx ? 3u + rx_win_us / 1000u : 3u));
        }
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    s_in_selftest = false;
    s_use_arb     = use_arb;
    printf("arb stage %s: lead %lu hs | errors %lu (or 0x%08lx)\n", label, (unsigned long)lead_hs,
           (unsigned long)(s_err_count - err0), (unsigned long)s_err_or);
    printf("arb stage %s: eof %lu skip %lu rx %lu irq 0x%lx | started %lu cancelled %lu refused %lu\n", label,
           (unsigned long)s_st.eof_count, (unsigned long)s_st.skip_count, (unsigned long)s_st.rx_count,
           (unsigned long)s_st.irq_mask, (unsigned long)(s_stats.arb_started - before.arb_started),
           (unsigned long)(s_stats.arb_cancelled - before.arb_cancelled),
           (unsigned long)(s_stats.arb_refused - before.arb_refused));
}

void br_c3_radio_arb_selftest(void)
{
    printf("=== Phase 1A: arbiter self-test\n");
    /* C3, 2026-12-05: without an end, only the first item of each stage ever started (test formats are continuous,
     * like DTM), and the next entry's start then raised EVT_SCHDL_ENTRY. Now each item is aborted after 4 ms. */
    arb_stage("TX only (fmt 28), abort", true, false, 0u, true, 2u, 20, false, 0x71764129u, 300u);
    arb_stage("RX only (fmt 29), abort", false, true, 0u, true, 2u, 20, false, 0x71764129u, 500u);
}

/* Over-the-air check (an SDR listening): TX-only test-format items, 16 bytes of 0xAA, whitening off, access address
 * 0x71764129, on 2402 + chan_1mhz MHz, about one every 3 ms for ms milliseconds. */
void *br_c3_radio_em_addr(uint16_t off)
{
    return em_ptr(off);
}

uint16_t br_c3_radio_tx_buf_em(void)
{
    return s_tx_buf_em;
}

void br_c3_radio_beacon_rftest(uint8_t chan_1mhz, uint32_t ms, uint32_t rftest)
{
    s_stage_rftest = rftest;
    br_c3_radio_beacon(chan_1mhz, ms);
    s_stage_rftest = 0u;
}

void br_c3_radio_beacon_hdr(uint8_t chan_1mhz, uint32_t ms, uint8_t hdr)
{
    s_stage_hdr = hdr;
    br_c3_radio_beacon(chan_1mhz, ms);
    s_stage_hdr = 0u;
}

void br_c3_radio_beacon_fmt(uint8_t chan_1mhz, uint32_t ms, uint8_t fmt, uint8_t hdr)
{
    s_stage_fmt = fmt;
    s_stage_hdr = hdr;
    br_c3_radio_beacon(chan_1mhz, ms);
    s_stage_hdr = 0u;
    s_stage_fmt = CS_FMT_TX_TEST;
}

void br_c3_radio_beacon(uint8_t chan_1mhz, uint32_t ms)
{
    arb_stage("beacon", true, false, 0u, false, chan_1mhz, (int)(ms / 3u), true, 0x71764129u, 300u);
}

/* Over-the-air RX check: RX-only items (1 ms windows every 4 ms; C3 2026-12-05: 2.5 ms windows assert sch_prog.c 560/563) on 2402 + chan_1mhz MHz for an access
 * address (the low 32 bits of a Classic sync word), for ms milliseconds. Returns packets received; *rssi = last RSSI. */
uint32_t br_c3_radio_listen(uint8_t chan_1mhz, uint32_t aa, uint32_t ms, int8_t *rssi)
{
    arb_stage("listen", false, true, 0u, false, chan_1mhz, (int)(ms / 4u), true, aa, 1000u);
    if (rssi) {
        *rssi = s_st.rx_count ? s_st.last_rssi : 0;
    }
    return s_st.rx_count;
}

/* ---- br_platform_ops_t implementation ---- */

static uint32_t next_slot_gen_locked(void)
{
    s_slot_gen = (s_slot_gen + 1u) & 0x7FFFFFu;
    if (s_slot_gen == 0u) {
        s_slot_gen = 1u;
    }
    return s_slot_gen;
}

/* Dropping a slot (cancel, reap): an item already pushed to the ROM ring (s_item_running set) will still go on air
 * and, being a test format, run until aborted, so its end abort stays armed (end_tmr_cb clears it once the entry is
 * gone) and find_free_slot_locked does not hand the slot out until then. C3, 2026-12-09: clearing it here left an
 * RX on air for good after the engine cancelled a page pipeline; the next entry then hit EVT_SCHDL_ENTRY_ERROR. */
static void drop_slot_keep_abort(uint8_t i)
{
    if (s_item_running[i] == 0u) {
        end_tmr_clear(i);
    }
}

/* Reap any active slot that is >3 ms past its expected air window without reporting back.
 * Caller holds s_mux. Only triggers RFTEST_ABORT if a reaped slot was still marked running. */
static void reap_expired_slots_locked(uint32_t now_hs, uint16_t now_hus)
{
    bool abort_needed = false;
    for (uint8_t i = 0u; i < C3_POOL_MAX_SLOTS; i++) {
        c3_slot_t *sl = &s_pool[i];
        if (!sl->active) {
            continue;
        }
        if (br_bb_diff_us(sl->deadline_hs, sl->deadline_hus, now_hs, now_hus) > 0) {
            continue;
        }
        if (s_item_running[i] != 0u) {
            abort_needed = true;
        }
        TR('R', i, s_item_running[i]);
        drop_slot_keep_abort(i);
        if (s_use_arb) {
            sl->elt.inserted = false;
            ((sch_arb_remove_fn)r_ip_funcs_p[IP_SLOT_SCH_ARB_REMOVE])(&sl->elt, false);
        }
        sl->active     = false;
        sl->rx_got_pkt = false;
        s_stats.pairs_reaped++;
        if (SL_REPLY(sl)) {
            rep_reaped(sl);
        }
        if (i == C3_REPLY_SLOT) {
            rep_tx_reaped();
        }
    }
    if (abort_needed) {
        force_abort_if_stuck();
    }
}

/* What c3_cancel_all leaves behind: an abort ends only what is on air, so an entry that waits for its start in the ROM
 * ring still runs then, a scan window for up to 2.9 ms. The baseband reads the next entry 150 us before its start; one it
 * reads while such a window is on air never starts, the ring stands still and the controller asserts (sch_prog.c 563).
 * Two cases ran into it: a call that began in the 0.3 ms between the queueing of a scan window and its start, and a
 * second call right after one that nobody had answered (2026-12-26, docs/hardware-hacks.md 118). So nothing is queued
 * until the ring is empty. */
#define C3_LEFT_MAX_US 10000u
static bool     s_left;
static uint32_t s_left_us;

static bool ring_waits(void)
{
    const uint8_t next = sch_prog_env[257] & 15u;
    volatile uint16_t *et = (volatile uint16_t *)em_ptr(EM_ET_OFF);
    for (uint8_t i = sch_prog_env[256] & 15u, n = 0u; i != next && n < 16u; i = (uint8_t)((i + 1u) & 15u), n++) {
        if (sch_prog_env[(uint32_t)i * 16u + 12u] != 0u && ((et[(uint32_t)i * 8u] >> 3) & 7u) < 2u) {
            return true; /* 0 not read yet, 1 programmed (et_status_of) */
        }
    }
    return false;
}

static bool left_in_ring_locked(void)
{
    if (s_left && (sch_prog_env[258] == 0u || bb_now_us() - s_left_us > C3_LEFT_MAX_US)) {
        s_left = false;
    }
    return s_left;
}

/* Find a free pool slot in the requested direction (round-robin over 0..s_pool_pairs-1).
 * Caller holds s_mux. Does not advance the cursor until the caller commits the slot. */
static c3_slot_t *find_free_slot_locked(bool is_tx, uint8_t *out_pair_idx)
{
    if (left_in_ring_locked()) {
        s_stats.ring_left++;
        return NULL;
    }
    const uint8_t pairs = s_pool_pairs < s_alloc_pairs ? s_pool_pairs : s_alloc_pairs;
    const uint8_t start = is_tx ? s_next_tx : s_next_rx;
    for (uint8_t n = 0u; n < pairs; n++) {
        const uint8_t p = (uint8_t)((start + n) % pairs);
        c3_slot_t *sl = &s_pool[is_tx ? (p * 2u) : (p * 2u + 1u)];
        /* a dropped slot whose item is still in the ROM ring keeps its end abort until that item is gone */
        if (!sl->active && s_end_pend[sl->slot_id].seq == 0u) {
            *out_pair_idx = p;
            return sl;
        }
    }
    return NULL;
}

static void update_max_in_flight_locked(void)
{
    uint32_t active = 0u;
    for (uint8_t i = 0u; i < C3_POOL_MAX_SLOTS; i++) {
        if (s_pool[i].active) {
            active++;
        }
    }
    if (active > s_stats.pool_max_in_flight) {
        s_stats.pool_max_in_flight = active;
    }
}

/* Ensure whitening is disabled and RFTESTCNTL is 0 without accidentally re-latching ABORT. */
static void prep_baseband_mode_locked(void)
{
    const uint32_t cntl = REG32(BLE_RWBLECNTL);
    if ((cntl & BLE_RWBLECNTL_WHIT_DSB) == 0u) {
        REG32(BLE_RWBLECNTL) = (cntl & ~BLE_RWBLECNTL_ABORT) | BLE_RWBLECNTL_WHIT_DSB;
    }
    if (REG32(BLE_RFTESTCNTL) != 0u) {
        REG32(BLE_RFTESTCNTL) = 0u;
    }
}

static uint16_t clamp_rx_win_us(uint16_t max_duration_us)
{
    uint32_t w = (uint32_t)max_duration_us + C3_RX_EARLY_US;
    if (w < 200u) {
        w = 200u;
    }
    if (w > 16000u) {
        w = 16000u;
    }
    return (uint16_t)w;
}

/* Program a TX pool slot's EM buffer, TXDESC, EM_FT entry, CS, and metadata. Caller holds s_mux. */
static uint32_t setup_tx_slot_locked(c3_slot_t *sl, const br_radio_tx_req_t *tx,
                                     uint32_t tx_hs, uint32_t tx_hus, uint32_t tx_bw_hus)
{
    uint8_t *tx_payload = em_ptr(sl->tx_buf_em);
    if (tx->tx_len > 0u) {
        memcpy(tx_payload, tx->tx_payload, tx->tx_len);
    }

    volatile uint16_t *txd = (volatile uint16_t *)em_ptr(sl->txdesc_em);
    txd[0] = 0x0000u;
    txd[1] = (uint16_t)(((uint16_t)tx->tx_len << 8) | tx->tx_hdr);
    txd[2] = sl->tx_buf_em;

    const uint32_t crc_init = tx->crc_preset_set ? (tx->crc_preset & 0x00FFFFFFu) : 0x555555u;
    set_chan_1mhz(sl->ch_idx, tx->chan_1mhz);
    /* C3, 2026-12-04: a test-format (28) TX item at priority 20 never runs and breaks the ROM's ET ring; at priority 0
     * it ends at once. A format-2 item (BLE master connection event) transmits; its own receive phase after the TX gets
     * a short window and whatever it catches is thrown away (c3_frm_cbk).
     * C3, 2026-12-05: through the arbiter, back-to-back format-2 items end in a baseband FSM error (FSMERR 2, rwble.c
     * 513 assert): a connection event wants a CS we don't fill. Through the arbiter, use the ROM DTM's own formats:
     * 28 for TX (29 is the RX item's already).
     * C3, 2026-12-09 (S3 SDR, probe beacon): format 28 never sends the EM buffer. It sends a pattern the hardware
     * makes from the PDU header's low bits (0 PRBS9, 5 all zeros, 8 and up 0xAA), so every Classic packet went out
     * as zeros behind the lead. Format 2 sends the buffer byte for byte, so TX items use it again. */
    prep_cs_common(sl->cs_idx, C3_TX_FMT, sl->ch_idx, tx->access_addr, crc_init);
    volatile uint16_t *cst = cs_ptr(sl->cs_idx);
    cst[CS_W_TXDESCPTR]  = sl->txdesc_em;
    cst[CS_W_RXWINSZDEF] = 20u;
    cst[CS_W_RXMAXBUF]   = 255u;
    cst[68 / 2] = 0u;
    cst[70 / 2] = 0u;
    cst[72 / 2] = 0u;

    const uint32_t eff_dur_us = (tx_bw_hus < 625u ? 625u : tx_bw_hus) / 2u;
    br_bb_add_us(tx_hs, tx_hus, eff_dur_us + 3000u, &sl->deadline_hs, &sl->deadline_hus);
    sl->gen      = next_slot_gen_locked();
    sl->slot_tag = tx->slot_tag;
    sl->active   = true;
    return c3_make_dummy(true, sl->slot_id, sl->gen);
}

/* Program an RX pool slot's EM_FT entry, CS, and metadata. Caller holds s_mux. */
static uint32_t setup_rx_slot_locked(c3_slot_t *sl, const br_radio_rx_req_t *rx,
                                     uint32_t rx_hs, uint32_t rx_hus, uint16_t rx_win_us)
{
    /* The modem takes as many bytes as the byte after the first one behind the access address says (RXMAXBUF does not
     * cut a packet short): sync word bits 40..47 = LAP[13:6], 46 for our addresses, a full 1-slot packet. A window for
     * longer packets takes the access address at the offset of the sync word whose length byte holds a 3-slot packet
     * (br_pick_offsets: bits 8..39 for our addresses, docs/hardware-hacks.md 12 and 82). Within a connection both directions use the central's access
     * code, so as the central this is our own LAP, whatever the peripheral. */
    uint32_t aa = rx->access_addr;
    sl->rx_shift = 0u;
    if (!rx->id_only && br_rx_len_long(rx->max_len) && rx->sync_word != 0u) {
        /* 2026-12-19: the offset whose length byte holds a 3-slot packet (br_pick_offsets): bits 8..39 for our own
         * addresses; as the central nothing has to follow at a set time, so a longer length byte is as good */
        static uint64_t last_sw;
        static bool last_mic;
        static br_offsets_t of;
        if (rx->sync_word != last_sw || br_rx_len_mic(rx->max_len) != last_mic) {
            br_pick_offsets_for(rx->sync_word, rx->max_len, &of);
            last_sw  = rx->sync_word;
            last_mic = br_rx_len_mic(rx->max_len);
        }
        if (of.has_long) {
            sl->rx_shift = of.k_long;
            sl->rx_sw    = rx->sync_word;
            sl->rx_sw_32 = (uint8_t)(rx->sync_word >> 32);
            aa           = (uint32_t)(rx->sync_word >> of.k_long);
            s_stats.rx_long++;
        }
    }
    set_chan_1mhz(sl->ch_idx, rx->chan_1mhz);
    prep_cs_common(sl->cs_idx, CS_FMT_RX_TEST, sl->ch_idx, aa, 0x555555u);
    volatile uint16_t *csr = cs_ptr(sl->cs_idx);
    /* bit 15 = 0: microseconds. An item without a packet searches this long, again and again, until it is aborted, and
     * the abort takes effect when the running search ends (C3, 2026-12-17: 1.9 ms late with 1880 here, 0.3 with 119). An
     * answer on a connection (max_len) comes at its slot or not at all, so search only that long; a packet once matched
     * is received to its end. */
    uint16_t win = rx_win_us;
    if (rx->max_len != 0u && !rx->id_only) {
        win = (uint16_t)((C3_RX_EARLY_US + rx->rx_sync_win_us + C3_RX_SYNC_TAIL_US + sl->rx_shift + 1u) / 2u);
    }
    csr[CS_W_RXWINSZDEF] = win;
    csr[CS_W_RXMAXBUF]   = 255u;
    csr[CS_W_RXMAXTIME]  = 0u;
    csr[74 / 2] = 0u;
    csr[76 / 2] = 0u;
    csr[78 / 2] = 0u;
#ifdef SOFTBR_C3_PROBE
    probe_setup(sl, csr, &aa);
#endif

    const uint32_t eff_dur_us = rx_win_us < 313u ? 313u : rx_win_us;
    br_bb_add_us(rx_hs, rx_hus, eff_dur_us + 3000u, &sl->deadline_hs, &sl->deadline_hus);
    sl->gen        = next_slot_gen_locked();
    sl->slot_tag   = rx->slot_tag;
    sl->rx_chan    = rx->chan_1mhz;
    sl->rx_got_pkt   = false;
    sl->rx_reported  = false;
    sl->rx_anchor_us = rx->anchor_us;
    sl->active       = true;
    return c3_make_dummy(false, sl->slot_id, sl->gen);
}

/* Abort offset of a TX item from its start: the BLE-wrapped packet's last Classic bit plus C3_TX_END_MARGIN_US. Its
 * 24 us BLE CRC trailer carries nothing, except when the CRC is steered (crc_preset_set: an ID whose sync word tail
 * is that CRC). IDs are short, so they never crowd the next RX's pre-fetch. */
static uint32_t c3_tx_end_off_us(const br_radio_tx_req_t *tx)
{
    const uint32_t d = tx->duration_us ? tx->duration_us : 200u;
    if (tx->crc_preset_set) {
        return d + C3_TX_END_MARGIN_US;
    }
    return (d > 24u + 20u ? d - 24u : 20u) + C3_TX_END_MARGIN_US;
}

/* When the last packet came in (its interrupt), until the next pair is queued: br_c3_stats_t turn_*. */
static uint32_t s_turn_from;

/* engine-us time the last scheduled TX item is aborted (for rx_prefetch_shift) */
static uint32_t s_last_tx_end_us;
static bool     s_last_tx_end_valid;

/* How much later an RX item planned to start at rx_air_us must start so the TX before it has ended
 * C3_PREFETCH_GAP_US earlier, capped so it still opens C3_RX_EARLY_MIN_US before its anchor. */
static uint32_t rx_prefetch_shift(uint32_t rx_air_us)
{
    if (!s_last_tx_end_valid) {
        return 0u;
    }
    const int32_t gap = (int32_t)(rx_air_us - s_last_tx_end_us);
    if (gap < 0 || gap >= (int32_t)C3_PREFETCH_GAP_US) {
        return 0u;
    }
    const uint32_t shift = C3_PREFETCH_GAP_US - (uint32_t)gap;
    const uint32_t cap = C3_RX_EARLY_US - C3_RX_EARLY_MIN_US;
    return shift > cap ? cap : shift;
}

#if SOFTBR_WITH_SECURE_CONNECTIONS
static bool s_abort_long; /* C3_ABORT_LONG is set */

/* Secure Connections: with a MIC a full DM1 lasts to 426 us after its slot's start, and 595 is where the window for its
 * answer opens: the baseband cut it off at 400, and the peripheral never got one whole (C3 to C6, 2026-12-25). True: this
 * packet needs the later instant, which then stays until an ID goes out again (pairs are queued ahead), and the later
 * window. The baseband ends such an item, not the end timer, whose abort takes 95 us. */
static bool c3_long_tx(const br_radio_tx_req_t *tx, uint32_t rx_anchor_us)
{
    const uint32_t end  = tx->anchor_us - (uint32_t)tx->lead_us + tx->duration_us - 24u;
    const bool     over = tx->duration_us >= 24u &&
                      (int32_t)(end - (rx_anchor_us - C3_RX_EARLY_MIN_US - C3_ABORT_INIT)) > 0;
    if (over != s_abort_long && (over || tx->tx_len <= 9u)) {
        s_abort_long = over;
        REG32(C3_TIMGENCNTL) = (REG32(C3_TIMGENCNTL) & ~0x03FF0000u) | ((over ? C3_ABORT_LONG : C3_ABORT_INIT) * 2u << 16);
    }
    return over;
}
#endif

/* Something of ours is queued or on the air; `answer` counts the peripheral's answer too. Caller holds s_mux. */
static bool others_locked(bool answer)
{
    for (uint8_t i = 0u; i < C3_POOL_MAX_SLOTS; i++) {
        if ((answer || i != C3_REPLY_SLOT) && (s_pool[i].active || s_item_running[i] != 0u)) {
            return true;
        }
    }
    return false;
}

static int c3_sched_tx_rx(void *ctx, const br_radio_tx_req_t *tx, const br_radio_rx_req_t *rx)
{
    (void)ctx;
    if (!s_radio_inited || !tx || !rx) {
        return -1;
    }

    uint32_t now_hs;
    uint16_t now_hus;
    bb_time_get(&now_hs, &now_hus);

    if (s_turn_from != 0u) {
        const uint32_t turn = bb_now_us() - s_turn_from;
        s_turn_from = 0u;
        s_stats.turn_n++;
        s_stats.turn_sum += turn;
        if (turn > s_stats.turn_max) {
            s_stats.turn_max = turn;
        }
    }
    const uint32_t tx_air_us = tx->anchor_us - (uint32_t)tx->lead_us;
    uint32_t tx_end = c3_tx_end_off_us(tx);
    s_last_tx_end_us    = tx_air_us + tx_end;
    s_last_tx_end_valid = true;
    uint32_t rx_shift = rx_prefetch_shift(rx->anchor_us - C3_RX_EARLY_US);
#if SOFTBR_WITH_SECURE_CONNECTIONS
    if (c3_long_tx(tx, rx->anchor_us)) {
        rx_shift = C3_RX_EARLY_US - C3_RX_EARLY_LONG_US;
        tx_end   = 0u;
    }
#endif
    const uint32_t rx_air_us = rx->anchor_us - C3_RX_EARLY_US + rx_shift;
    uint32_t tx_hs, tx_hus, rx_hs, rx_hus;
    int32_t  tx_delta = 0, rx_delta = 0;

    if (!us_to_bb_time_from(now_hs, now_hus, tx_air_us, &tx_hs, &tx_hus, &tx_delta) ||
        tx_delta < (int32_t)(s_use_arb ? C3_PUSH_LEAD_US : s_min_delta_us)) {
        s_stats.push_late++;
        return -1;
    }
    if (!us_to_bb_time_from(now_hs, now_hus, rx_air_us, &rx_hs, &rx_hus, &rx_delta) ||
        rx_delta <= tx_delta + 120) {
        s_stats.push_late++;
        return -1;
    }

    const uint16_t rx_win_us = (uint16_t)(clamp_rx_win_us(rx->max_duration_us) - rx_shift);
    const uint32_t tx_bw_hus = (uint32_t)(tx->duration_us ? tx->duration_us : 200u) * 2u;
    const uint32_t rx_bw_hus = (uint32_t)rx_win_us * 2u;
    const uint32_t tx_end_us = tx_end;
    if (s_hus_zero) {
        /* diagnosis only: start on the half-slot boundary like the self-test (Classic timing is then off) */
        tx_hus = 0u;
        rx_hus = 0u;
    }

    portENTER_CRITICAL(&s_mux);
    reap_expired_slots_locked(now_hs, now_hus);

    /* too late for the arbiter, or perhaps by the time the pair is set up: straight into the ROM ring, as the arbiter's
     * start callback would do later. The arbiter does not know about such items, so only with nothing else of ours
     * there. */
    const bool direct = s_use_arb && tx_delta < (int32_t)(s_arb_min_lead_us + C3_PAIR_ARB_US) && !others_locked(true);
    if (s_use_arb && !direct && tx_delta < (int32_t)(s_arb_min_lead_us + C3_PAIR_SETUP_US)) {
        s_stats.pairs_crowded++;
        portEXIT_CRITICAL(&s_mux);
        return -1;
    }
    uint8_t tx_p = 0u, rx_p = 0u;
    c3_slot_t *tx_sl = find_free_slot_locked(true, &tx_p);
    c3_slot_t *rx_sl = find_free_slot_locked(false, &rx_p);
    if (!tx_sl || !rx_sl) {
        s_stats.pool_full++;
        portEXIT_CRITICAL(&s_mux);
        return -1;
    }

    prep_baseband_mode_locked();
    const uint32_t tx_dummy = setup_tx_slot_locked(tx_sl, tx, tx_hs, tx_hus, tx_bw_hus);
    const uint32_t rx_dummy = setup_rx_slot_locked(rx_sl, rx, rx_hs, rx_hus, rx_win_us);

    if (direct) {
        if ((int32_t)(tx_air_us - bb_now_us()) < (int32_t)C3_PUSH_LEAD_US) {
            tx_sl->active = false;
            rx_sl->active = false;
            s_stats.push_late++;
            portEXIT_CRITICAL(&s_mux);
            return -1;
        }
        arb_fill(&tx_sl->elt, tx_sl->cs_idx, tx_sl->slot_id, true, tx_dummy, tx_hs, tx_hus, tx_bw_hus, tx_end_us);
        arb_fill(&rx_sl->elt, rx_sl->cs_idx, rx_sl->slot_id, false, rx_dummy, rx_hs, rx_hus, rx_bw_hus, 0u);
        arb_start(&tx_sl->elt);
        arb_start(&rx_sl->elt);
        s_stats.pairs_direct++;
    } else if (s_use_arb) {
        if (!arb_insert(&tx_sl->elt, tx_sl->cs_idx, tx_sl->slot_id, true, tx_dummy, tx_hs, tx_hus, tx_bw_hus,
                        tx_end_us)) {
            tx_sl->active = false;
            rx_sl->active = false;
            portEXIT_CRITICAL(&s_mux);
            return -1;
        }
        if (!arb_insert(&rx_sl->elt, rx_sl->cs_idx, rx_sl->slot_id, false, rx_dummy, rx_hs, rx_hus, rx_bw_hus,
                        0u)) {
            end_tmr_clear(tx_sl->slot_id);
            tx_sl->elt.inserted = false;
            ((sch_arb_remove_fn)r_ip_funcs_p[IP_SLOT_SCH_ARB_REMOVE])(&tx_sl->elt, false);
            tx_sl->active = false;
            rx_sl->active = false;
            portEXIT_CRITICAL(&s_mux);
            return -1;
        }
    } else {
        push_et(tx_sl->cs_idx, tx_dummy, tx_hs, tx_hus, tx_bw_hus, s_tx_prio);
        push_et(rx_sl->cs_idx, rx_dummy, rx_hs, rx_hus, rx_bw_hus, s_rx_prio);
    }

    const uint8_t pairs = s_pool_pairs < s_alloc_pairs ? s_pool_pairs : s_alloc_pairs;
    s_next_tx = (uint8_t)((tx_p + 1u) % pairs);
    s_next_rx = (uint8_t)((rx_p + 1u) % pairs);
    s_stats.tx_pushed++;
    s_stats.rx_pushed++;
    update_max_in_flight_locked();
    portEXIT_CRITICAL(&s_mux);

    return 0;
}

static int c3_sched_tx(void *ctx, const br_radio_tx_req_t *tx)
{
    (void)ctx;
    if (!s_radio_inited || !tx) {
        return -1;
    }

    uint32_t now_hs;
    uint16_t now_hus;
    bb_time_get(&now_hs, &now_hus);

    const uint32_t tx_air_us = tx->anchor_us - (uint32_t)tx->lead_us;
    uint32_t tx_hs, tx_hus;
    int32_t  tx_delta = 0;
    if (!us_to_bb_time_from(now_hs, now_hus, tx_air_us, &tx_hs, &tx_hus, &tx_delta) ||
        tx_delta < (int32_t)s_min_delta_us) {
        s_stats.push_late++;
        return -1;
    }

    const uint32_t tx_bw_hus = (uint32_t)(tx->duration_us ? tx->duration_us : 200u) * 2u;
    const uint32_t tx_end_us = c3_tx_end_off_us(tx);
    s_last_tx_end_us    = tx_air_us + tx_end_us;
    s_last_tx_end_valid = true;
    if (s_hus_zero) {
        tx_hus = 0u;
    }

    portENTER_CRITICAL(&s_mux);
    reap_expired_slots_locked(now_hs, now_hus);

    uint8_t tx_p = 0u;
    c3_slot_t *tx_sl = find_free_slot_locked(true, &tx_p);
    if (!tx_sl) {
        s_stats.pool_full++;
        portEXIT_CRITICAL(&s_mux);
        return -1;
    }

    prep_baseband_mode_locked();
    const uint32_t tx_dummy = setup_tx_slot_locked(tx_sl, tx, tx_hs, tx_hus, tx_bw_hus);

    if (s_use_arb) {
        if (!arb_insert(&tx_sl->elt, tx_sl->cs_idx, tx_sl->slot_id, true, tx_dummy, tx_hs, tx_hus, tx_bw_hus,
                        tx_end_us)) {
            tx_sl->active = false;
            portEXIT_CRITICAL(&s_mux);
            return -1;
        }
    } else {
        push_et(tx_sl->cs_idx, tx_dummy, tx_hs, tx_hus, tx_bw_hus, s_tx_prio);
    }

    const uint8_t pairs = s_pool_pairs < s_alloc_pairs ? s_pool_pairs : s_alloc_pairs;
    s_next_tx = (uint8_t)((tx_p + 1u) % pairs);
    s_stats.tx_pushed++;
    update_max_in_flight_locked();
    portEXIT_CRITICAL(&s_mux);

    return 0;
}

static int c3_sched_rx(void *ctx, const br_radio_rx_req_t *rx)
{
    (void)ctx;
    if (!s_radio_inited || !rx) {
        return -1;
    }

    uint32_t now_hs;
    uint16_t now_hus;
    bb_time_get(&now_hs, &now_hus);

    const uint32_t rx_shift  = rx_prefetch_shift(rx->anchor_us - C3_RX_EARLY_US);
    const uint32_t rx_air_us = rx->anchor_us - C3_RX_EARLY_US + rx_shift;
    uint32_t rx_hs, rx_hus;
    int32_t  rx_delta = 0;
    if (!us_to_bb_time_from(now_hs, now_hus, rx_air_us, &rx_hs, &rx_hus, &rx_delta) ||
        rx_delta < (int32_t)s_min_delta_us) {
        s_stats.push_late++;
        return -1;
    }

    const uint16_t rx_win_us = (uint16_t)(clamp_rx_win_us(rx->max_duration_us) - rx_shift);
    const uint32_t rx_bw_hus = (uint32_t)rx_win_us * 2u;
    if (s_hus_zero) {
        rx_hus = 0u;
    }

    portENTER_CRITICAL(&s_mux);
    reap_expired_slots_locked(now_hs, now_hus);

    uint8_t rx_p = 0u;
    c3_slot_t *rx_sl = find_free_slot_locked(false, &rx_p);
    if (!rx_sl) {
        s_stats.pool_full++;
        portEXIT_CRITICAL(&s_mux);
        return -1;
    }

    prep_baseband_mode_locked();
    const uint32_t rx_dummy = setup_rx_slot_locked(rx_sl, rx, rx_hs, rx_hus, rx_win_us);

    if (s_use_arb) {
        if (!arb_insert(&rx_sl->elt, rx_sl->cs_idx, rx_sl->slot_id, false, rx_dummy, rx_hs, rx_hus, rx_bw_hus,
                        0u)) {
            rx_sl->active = false;
            portEXIT_CRITICAL(&s_mux);
            return -1;
        }
    } else {
        push_et(rx_sl->cs_idx, rx_dummy, rx_hs, rx_hus, rx_bw_hus, s_rx_prio);
    }

    const uint8_t pairs = s_pool_pairs < s_alloc_pairs ? s_pool_pairs : s_alloc_pairs;
    s_next_rx = (uint8_t)((rx_p + 1u) % pairs);
    s_stats.rx_pushed++;
    update_max_in_flight_locked();
    portEXIT_CRITICAL(&s_mux);

    return 0;
}

#if SOFTBR_WITH_INCOMING
/* ---- Peripheral role: schedule_rx_reply (docs/peripheral-role.md "The ESP32-C3 as peripheral",
 * docs/re/c3-slave-timing.md 11) ----
 * The window is an RX item through the arbiter, as for the central, or straight into the ROM ring when the arbiter wants
 * it further ahead than it is (872 us): it is then what the arbiter's start callback would have pushed, only sooner. The
 * controller has nothing else to do that it could fall on: an application cannot use BLE at the same time. Its answer cannot wait for the window's end: a
 * reception runs to the length byte's end (P + 125 + k + 8 L), an answer queued straight into the ROM ring needs about
 * 220 us before its start, and its length and control structure are read at the pre-fetch, 150 us before it. So a timer
 * looks into the receive buffer while the packet lands (8 us a byte): once the header is in, the engine says whether and
 * when it will answer (br_engine_reply_guess), and the answer item is pushed at once, at a priority above the window's,
 * with a stand-in packet of the right channel; when the packet is in, br_engine_pick_reply picks the real one and its
 * bytes and length are written over the stand-in before the pre-fetch. An answer the engine does not want after all
 * goes out with a broken access address, which no receiver takes. ID windows (scanning) end at the length byte
 * (RXMAXBUF 0, LEN_ERR, 117 us after the ID): their answer is pushed from the RX interrupt. */
#define C3_REPLY_PRIO    31u   /* above the arbiter's 5: starts on time while a lower item is still on air (probe stage 1) */
#define C3_WIN_SETUP_US  150u  /* c3_sched_rx_reply takes less than that until the window is queued */
#define C3_FETCH_US      150u  /* TIMGENCNTL pre-fetch: the item's control structure and TXDESC are read then */
#define C3_ABORT_ANSWER  165u  /* TIMGENCNTL [25:16] (us) while an answer is queued: the instant the item before it is
                                * told to stop. 200 after init cut the central's FHS 10 us before its end under an ID
                                * answer (an ID starts 60 us before its slot): 27 of 27 FHS failed their CRC (run rd3).
                                * Not less: at 150, the pre-fetch itself, the ring stops at once (2026-12-26) */
#define C3_FINAL_MIN_US  165u  /* a new length, channel or access address at least this long before the answer's start
                                * (probe stage 3: all of them are read at the pre-fetch) */
#define C3_BYTES_MIN_US  30    /* new payload bytes at least this long before it (they are read while it is sent: 25 us
                                * before the start still took effect) */
#define C3_SYNC_BYTES    9u    /* with the sync word in the payload its first bytes are that, the same in every answer */
#define C3_LAND_US       64    /* a byte after the modem's length byte lands this long after its first bit's slot time,
                                * less 8 us a byte (P + 64 + k + 8 i); docs/re/c3-slave-timing.md 10 */
#define C3_STAMP_US      40    /* RX descriptor time stamp less the packet's start (offset 0) */
#define C3_TX_PATH_US    9     /* an item goes on the air this long after its start (0x60031090 [6:0] = 8): the S3 sniffer
                                * saw the answers 8.4 us late without it (24 POLL/NULL pairs, sd 0.6 us), 1.15 us late
                                * with 8 (218 pairs, sd 0.31 us) */
#define C3_LOOK_FIRST_US 140u  /* the first look: this long after the earliest start the window allows */
#define C3_LOOK_STEP_US  30u
#define C3_FILL          0xA5u
#define C3_LAND_MAX      240u
#define C3_ANSWER_OVER_US 14u  /* an answer item is over at most this long after its packet, or after one slot (its
                                * maximum event time) if that is later: 3-slot answers 1 717 us after their start with
                                * 1 712 us on the air, 1-slot ones 655 */
#define C3_FETCH_GAP_US  165u  /* a window starts at least this long after an answer item is over: its entry is read
                                * C3_FETCH_US before it, and one that is read while the answer is still on the air never
                                * starts and stops the ring (2026-12-25: 145 us after a 3-slot answer) */

enum { REP_IDLE = 0, REP_WAIT, REP_NONE, REP_PUSHED, REP_PICKED };

typedef struct {
    volatile uint8_t st;
    uint8_t  rx_slot;
    uint8_t  k;              /* access address on sync word bits k..k+31 */
    uint8_t  slots;          /* of the central's packet (header) */
    bool     mic;            /* the central's packets, and ours, have a MIC (Secure Connections) */
    bool     id_only;
    bool     direct;         /* answers with the access address on sync word bits 0..31 (c3_tx_direct) */
    bool     final_done;
    bool     header_seen;
    uint64_t sw;
    uint32_t rx_tag;
    uint32_t win_from, win_to;  /* earliest and latest packet start */
    uint32_t p_us;           /* the packet's start */
    uint32_t final_at;
    uint16_t buf;            /* EM offset of the buffer the packet lands in */
    uint8_t  desc;
    bool     pushed;         /* this window's answer item went into the ROM ring */
    bool     irq_done;       /* rep_rx_irq ran for this reception (the RX and the end interrupt both call it) */
    radio_evt_t ev;          /* the reception, for the engine */
    bool     ev_ready;
} c3_reply_t;

/* the answer item last pushed (it may still be in the ROM ring when the next window is queued) */
typedef struct {
    uint32_t gen, tag, et, aa;
    uint8_t  chan;
    uint8_t  len;
    uint8_t  hdr;
    bool     direct;         /* the access address on sync word bits 0..31 */
    bool     pending;        /* in the ROM ring, not reported yet */
    bool     unsent;         /* it goes out unheard, or not as the engine picked it: reported skipped */
} c3_reply_tx_t;

static c3_reply_t       s_rep;
static c3_reply_tx_t    s_rtx;
static uint32_t         s_rtx_over;       /* when the answer item last pushed is over at the latest */
static bool             s_rtx_over_valid;
static gptimer_handle_t s_look_tmr;
/* work space of the interrupts below (they run on the interrupted task's small stack; s_mux keeps them apart) */
static uint8_t           s_rep_q[2u + BR_RAW_BUF_MAX];
static uint8_t           s_rep_e[BR_RAW_BUF_MAX + 2u];
static br_radio_tx_req_t s_rep_tx;

typedef struct {
    uint32_t windows, id_windows, heard, guessed, pushed, push_late, finals, final_late, cancelled, moved;
    uint32_t tx_done, tx_skip, rx_preempted, irq_first, reaped, stuck, look_unsure, out_of_window;
    int32_t  stamp_land_min, stamp_land_max, stamp_land_sum;
    uint32_t stamp_land_n, stamp_early;
    uint32_t look_max_us, final_max_us;
    uint32_t tx_over_max, tx_over_sum, tx_over_n; /* when the answer item was over, after its start */
    uint32_t broken;         /* of cancelled: too late for the access address, the first payload bytes broken */
    uint32_t unsent;         /* answers picked that were not queued (the push came too late): reported skipped */
    uint32_t remarked;       /* windows whose buffer moved on after the answer item's receive phase */
    uint32_t tx_reaped;      /* answer items that never reported */
    uint32_t shifted;        /* windows opened later because of the answer before them */
    uint32_t win_pushed;     /* windows straight into the ROM ring */
    uint32_t too_close;      /* windows not queued because of it */
} c3_rep_stats_t;
static c3_rep_stats_t s_rst;

/* An IN_PAYLOAD request (access address 0x55555555, the whole sync word in the payload, 60 us early) as one with the
 * access address on sync word bits 0..31: the length byte is then sync word bits 40..47, so the packet is padded to
 * it. false: the packet is longer than that. The modem sets the header byte's SN and NESN bits (sync word bits 34 and
 * 35) itself: two bit errors in the sync word on the air. */
IRAM_ATTR static bool c3_tx_direct(const br_radio_tx_req_t *in, br_radio_tx_req_t *out)
{
    if (in->access_addr != 0x55555555u || in->tx_hdr != 0x55u || in->tx_len < 7u) {
        return false;
    }
    const uint8_t *p = in->tx_payload;
    const uint8_t  len = p[6];
    const uint16_t rem = (uint16_t)(in->tx_len - 7u);
    if (rem > len) {
        return false;
    }
    const uint32_t aa  = (uint32_t)p[1] | ((uint32_t)p[2] << 8) | ((uint32_t)p[3] << 16) | ((uint32_t)p[4] << 24);
    const uint8_t  hdr = p[5];
    out->anchor_us      = in->anchor_us;
    out->chan_1mhz      = in->chan_1mhz;
    out->slot_tag       = in->slot_tag;
    out->access_addr    = aa;
    out->tx_hdr         = hdr;
    out->tx_len         = len;
    memmove(out->tx_payload, &p[7], rem); /* in and out may be one request */
    memset(&out->tx_payload[rem], 0x55, (size_t)(len - rem));
    out->lead_us        = 4u;
    out->duration_us    = (uint16_t)(56u + 8u * len + 24u);
    out->crc_preset_set = false;
    out->crc_preset     = 0u;
    return true;
}

/* bytes landed in the window's buffer so far: the last one that is not the fill, plus one. No more than the time since the
 * earliest start is good for, and 4: this memory is slow, and most looks find it empty. */
IRAM_ATTR static uint32_t rep_landed(void)
{
    const uint8_t *b = em_ptr(s_rep.buf);
    const int32_t t = (int32_t)(bb_now_us() - s_rep.win_from) + 25 - C3_LAND_US;
    uint32_t n = t <= 0 ? 4u : (uint32_t)t / 8u + 4u;
    n = n < C3_LAND_MAX ? n : C3_LAND_MAX;
    while (n > 0u && b[n - 1u] == C3_FILL) {
        n--;
    }
    return n;
}

/* the reception so far as the engine frames it (access address on bits 0..31), into s_rep.ev */
IRAM_ATTR static void rep_frame(uint32_t n, uint32_t ts)
{
    radio_evt_t *ev = &s_rep.ev;
    uint8_t *q = s_rep_q;
    q[0] = (uint8_t)(s_rep.sw >> (32u + s_rep.k));
    q[1] = (uint8_t)(s_rep.sw >> (40u + s_rep.k));
    memcpy(&q[2], em_ptr(s_rep.buf), n);
    uint8_t *e = s_rep_e;
    uint16_t m = (uint16_t)(2u + n);
    if (s_rep.k == 0u) {
        memcpy(e, q, m);
    } else {
        m = br_frame_from_offset(s_rep.sw, s_rep.k, q, m, e, (uint16_t)sizeof s_rep_e);
    }
    ev->is_tx           = false;
    ev->skipped         = false;
    ev->sync_matched    = true;
    ev->rx_hdr          = e[0];
    ev->rx_len          = e[1];
    ev->raw_len         = m > 2u ? (uint16_t)(m - 2u) : 0u;
    memcpy(ev->raw, &e[2], ev->raw_len);
    ev->rx_timestamp_us = ts;
    ev->slot_tag        = s_rep.rx_tag;
    s_rep.ev_ready      = true;
}

IRAM_ATTR static void rep_ind(br_radio_rx_ind_t *ind)
{
    const radio_evt_t *ev = &s_rep.ev;
    memset(ind, 0, sizeof(*ind));
    ind->sync_matched    = ev->sync_matched;
    ind->skipped         = ev->skipped;
    ind->rssi_dbm        = ev->rssi_dbm;
    ind->rx_timestamp_us = ev->rx_timestamp_us;
    ind->rx_hdr          = ev->rx_hdr;
    ind->rx_len          = ev->rx_len;
    ind->raw_len         = ev->raw_len;
    ind->raw_payload     = ev->raw;
}

IRAM_ATTR static void look_arm(uint32_t at_us)
{
    uint64_t cnt = 0u;
    gptimer_get_raw_count(s_look_tmr, &cnt);
    const int32_t in = (int32_t)(at_us - bb_now_us());
    gptimer_alarm_config_t a = {.alarm_count = cnt + (uint64_t)(in > 3 ? in : 3), .reload_count = 0u,
                                .flags.auto_reload_on_alarm = false};
    gptimer_set_alarm_action(s_look_tmr, &a);
}

/* the packet (tx, direct already applied) into the answer slot's buffer, TXDESC, channel and control structure */
IRAM_ATTR static void rep_load(const br_radio_tx_req_t *tx)
{
    c3_slot_t *sl = &s_pool[C3_REPLY_SLOT];
    memcpy(em_ptr(sl->tx_buf_em), tx->tx_payload, tx->tx_len);
    volatile uint16_t *txd = (volatile uint16_t *)em_ptr(sl->txdesc_em);
    txd[0] = 0x0000u;
    txd[1] = (uint16_t)(((uint16_t)tx->tx_len << 8) | tx->tx_hdr);
    txd[2] = sl->tx_buf_em;
    set_chan_1mhz(sl->ch_idx, tx->chan_1mhz);
    prep_cs_common(sl->cs_idx, C3_TX_FMT, sl->ch_idx, tx->access_addr,
                   tx->crc_preset_set ? (tx->crc_preset & 0x00FFFFFFu) : 0x555555u);
    volatile uint16_t *cst = cs_ptr(sl->cs_idx);
    cst[CS_W_TXDESCPTR]  = sl->txdesc_em;
    cst[CS_W_RXWINSZDEF] = 1u;
    cst[CS_W_RXMAXBUF]   = 0u; /* its receive phase after the packet takes nothing (LEN_ERR at the length byte) */
    cst[CS_W_MAXEVT]     = 1u; /* and the event is one slot long at most (`docs/hardware-hacks.md` 96) */
    cst[68 / 2] = 0u;
    cst[70 / 2] = 0u;
    cst[72 / 2] = 0u;
    s_rtx.chan = tx->chan_1mhz;
    s_rtx.len  = tx->tx_len;
    s_rtx.hdr  = tx->tx_hdr;
    s_rtx.aa   = tx->access_addr;
}

/* in as the queued one goes: with the access address on sync word bits 0..31 when that one has it, else with the sync
 * word in the payload, padded to the queued length (its length is read at the pre-fetch, the bytes later) */
IRAM_ATTR static bool rep_as_queued(const br_radio_tx_req_t *in, br_radio_tx_req_t *out)
{
    if (s_rtx.direct) {
        return c3_tx_direct(in, out);
    }
    if (in->tx_len > s_rtx.len) {
        return false;
    }
    *out = *in;
    memset(&out->tx_payload[in->tx_len], 0x55, (size_t)(s_rtx.len - in->tx_len));
    out->tx_len = s_rtx.len;
    return true;
}

/* the answer item into the ROM ring for tx's own time; false: too late for that */
IRAM_ATTR static bool rep_push(const br_radio_tx_req_t *in)
{
    br_radio_tx_req_t *d = &s_rep_tx;
    const br_radio_tx_req_t *tx = in;
    /* IDs keep the sync word in the payload: the two header byte bits the modem sets would be two of the 40 bits a
     * receiver that ends an ID at its length byte checks exactly (sl_sync_ok); the FHS acknowledgements of the first
     * runs were lost that way, and with them most pages (2026-12-22) */
    const bool id = in->crc_preset_set || in->tx_len <= 9u;
    s_rtx.direct = s_rep.direct && !id && c3_tx_direct(in, d);
    if (s_rtx.direct) {
        tx = d;
    } else if (in->access_addr == 0x55555555u && !id && in->tx_len < 204u) {
        /* the sync word in the payload: the frame as long as the longest packet of its slots (a DH1, DM1 or FHS: 47
         * bytes, with a MIC 55; a DH3 or DM3: 204), so that the packet picked later fits. A full DH3 with a MIC has 208
         * and goes as it is: nothing picked in its place is longer. */
        const uint8_t one = s_rep.mic ? 55u : 47u;
        const uint8_t max = in->tx_len <= one ? one : 204u;
        if (in != d) {
            *d = *in;
        }
        memset(&d->tx_payload[in->tx_len], 0x55, (size_t)(max - in->tx_len));
        d->tx_len      = max;
        d->duration_us = (uint16_t)(56u + 8u * max + 24u);
        tx = d;
    }
    uint32_t now_hs;
    uint16_t now_hus;
    bb_time_get(&now_hs, &now_hus);
    const uint32_t et = tx->anchor_us - tx->lead_us - (uint32_t)C3_TX_PATH_US;
    uint32_t hs, hus;
    int32_t lead = 0;
    if (s_pool[C3_REPLY_SLOT].active || !us_to_bb_time_from(now_hs, now_hus, et, &hs, &hus, &lead) ||
        lead < (int32_t)C3_PUSH_LEAD_US) {
        s_rst.push_late++;
        return false;
    }
    c3_slot_t *sl = &s_pool[C3_REPLY_SLOT];
    rep_load(tx);
    sl->gen      = next_slot_gen_locked();
    sl->slot_tag = tx->slot_tag;
    sl->active   = true;
    br_bb_add_us(hs, hus, (uint32_t)tx->duration_us + 3000u, &sl->deadline_hs, &sl->deadline_hus);
    s_rtx.gen     = sl->gen;
    s_rtx.tag     = tx->slot_tag;
    s_rtx.et      = et;
    s_rtx.pending = true;
    s_rtx.unsent  = false;
    s_rep.pushed  = true;
    s_rtx_over    = et + (uint32_t)C3_ANSWER_OVER_US + (tx->duration_us > 660u ? tx->duration_us : 660u);
    s_rtx_over_valid = true;
    static DRAM_ATTR const uint8_t prio[4] = {C3_REPLY_PRIO, 0u, 0u, 15u}; /* read while the flash is written */
    REG32(C3_TIMGENCNTL) = (REG32(C3_TIMGENCNTL) & ~0x03FF0000u) | ((C3_ABORT_ANSWER * 2u) << 16);
    push_et(sl->cs_idx, c3_make_dummy(true, sl->slot_id, sl->gen), hs, hus, 2u * (uint32_t)tx->duration_us, prio);
    s_rst.pushed++;
    return true;
}

/* an answer the engine picked that is not on its way (its push came too late): reported skipped, so the engine does not
 * take it for sent (review, 2026-12-22). Caller holds s_mux. */
IRAM_ATTR static void rep_unsent(const br_radio_tx_req_t *tx)
{
    radio_evt_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.is_tx    = true;
    ev.skipped  = true;
    ev.irq_type = 4u;
    ev.slot_tag = tx->slot_tag;
    s_rst.unsent++;
    evt_push_isr(&ev);
}

/* what is queued goes out unheard: its first payload bytes changed. With the sync word in the payload they are the sync
 * word; with the access address on sync word bits 0..31 they are its bits 48..63, the trailer and the header (16 sync
 * word bits wrong, no HEC). The bytes are read while the packet goes out, so this works up to C3_BYTES_MIN_US before
 * it, where the access address has to be broken before the pre-fetch. Half the bits: no inverted sync word. */
IRAM_ATTR static void rep_break(void)
{
    volatile uint8_t *b = (volatile uint8_t *)em_ptr(s_pool[C3_REPLY_SLOT].tx_buf_em);
    const uint8_t n = s_rtx.len < C3_SYNC_BYTES ? s_rtx.len : C3_SYNC_BYTES;
    for (uint8_t i = 0u; i < n; i++) {
        b[i] = (uint8_t)(b[i] ^ 0x5Au);
    }
}

/* How long before the item's start the bytes in which one answer differs from another have to be there: with the sync word
 * in the payload they go out 8 us a byte after it, which is after the start. */
IRAM_ATTR static int32_t rep_bytes_min(void)
{
    return s_rtx.direct || s_rtx.len <= C3_SYNC_BYTES ? C3_BYTES_MIN_US : C3_BYTES_MIN_US - (int32_t)(8u * C3_SYNC_BYTES);
}

/* the answer the engine picked over the stand-in, or the stand-in broken when it wants none or it cannot be had in time */
IRAM_ATTR static void rep_final(const br_radio_tx_req_t *in)
{
    s_rep.final_done = true;
    s_rst.finals++;
    if (!s_rep.pushed || !s_rtx.pending) {
        if (in != NULL) {
            rep_unsent(in);
        }
        return;
    }
    if (in != NULL) {
        s_rtx.tag = in->slot_tag; /* the item's report is about the packet picked */
    }
    const int32_t left = (int32_t)(s_rtx.et - bb_now_us());
    br_radio_tx_req_t *d = &s_rep_tx;
    const br_radio_tx_req_t *tx = (in != NULL && rep_as_queued(in, d)) ? d : NULL;
    const int32_t dt = (int32_t)(tx != NULL ? tx->anchor_us - tx->lead_us - (uint32_t)C3_TX_PATH_US - s_rtx.et : 0);
    const bool same = tx != NULL && tx->chan_1mhz == s_rtx.chan && dt >= -1 && dt <= 1;
    if (same && tx->tx_len == s_rtx.len && tx->tx_hdr == s_rtx.hdr && tx->access_addr == s_rtx.aa) {
        /* only the bytes differ (the header with its ARQN, the payload): they are read while the packet goes out */
        if (left >= rep_bytes_min()) {
            memcpy(em_ptr(s_pool[C3_REPLY_SLOT].tx_buf_em), tx->tx_payload, tx->tx_len);
        } else {
            s_rst.final_late++; /* the stand-in goes out as it is (its ARQN a NAK): not what was picked */
            s_rtx.unsent = true;
        }
        return;
    }
    if (same && left >= (int32_t)C3_FINAL_MIN_US) {
        rep_load(tx);
        return;
    }
    if (in != NULL) {
        s_rst.moved++; /* at another time or channel, or another length after the pre-fetch */
    }
    /* no answer, or one that cannot be had in time: what is queued goes out unheard */
    s_rtx.unsent = true;
    s_rst.cancelled++;
    if (left >= (int32_t)C3_FINAL_MIN_US) {
        volatile uint16_t *cs = cs_ptr(s_pool[C3_REPLY_SLOT].cs_idx);
        cs[CS_W_SYNCWL] ^= 0x5A5Au;
        cs[CS_W_SYNCWH] ^= 0xA5A5u;
    } else if (left >= (int32_t)C3_BYTES_MIN_US) {
        /* after the pre-fetch: an ID that acknowledges an FHS whose CRC failed (final at P + 388 + k, the ID 556 us
         * after P), or a stand-in of another length (review, 2026-12-22) */
        rep_break();
        s_rst.broken++;
    } else {
        s_rst.final_late++;
    }
}

/* The header is in (or the whole packet): the answer queued with a stand-in packet. Caller holds s_mux. */
IRAM_ATTR static void rep_header(uint32_t ts)
{
    br_radio_rx_ind_t ind;
    rep_ind(&ind);
    uint8_t slots = 0u;
    const br_radio_tx_req_t *g = br_engine_reply_guess(s_eng, s_rep.rx_tag, &ind, &slots);
    s_rep.p_us = ts;
    s_rep.st   = REP_NONE;
    if (g == NULL) {
        return;
    }
    s_rst.guessed++;
    s_rep.slots = slots;
    s_rep_tx = *g;
    s_rep_tx.anchor_us = ts + (uint32_t)slots * 625u;
    if (rep_push(&s_rep_tx)) {
        s_rep.st = REP_PUSHED;
        /* the whole packet: at most a DH1/FHS (366 us) or a DH3 (1626 us) after its start; with a MIC a DM1 (426) or a
         * DM3 (1686) */
        s_rep.final_at = ts + (uint32_t)(slots == 1u ? 366u : 1626u) + (s_rep.mic ? 60u : 0u) + (uint32_t)C3_LAND_US - 52u +
                         s_rep.k + 10u;
    }
}

/* The packet is in: the engine picks the answer. Caller holds s_mux. */
IRAM_ATTR static void rep_pick(void)
{
    if (s_rep.st != REP_PUSHED && s_rep.st != REP_NONE) {
        return;
    }
    br_radio_rx_ind_t ind;
    rep_ind(&ind);
    const br_radio_tx_req_t *tx = br_engine_pick_reply(s_eng, s_rep.rx_tag, &ind);
    if (s_rep.st == REP_PUSHED) {
        rep_final(tx);
    } else if (tx != NULL) {
        rep_unsent(tx); /* no answer item queued for this window (the push was late) */
    }
    s_rep.st = REP_PICKED;
}

IRAM_ATTR static bool look_cb(gptimer_handle_t t, const gptimer_alarm_event_data_t *ev, void *ctx)
{
    (void)t;
    (void)ev;
    (void)ctx;
    const uint32_t t0 = bb_now_us();
    BaseType_t woken = pdFALSE;
    portENTER_CRITICAL_ISR(&s_mux);
    if (s_rep.st == REP_WAIT && !s_rep.id_only) {
        /* the header: sync word bits 48.. up to classic bit 125, after the modem's length byte */
        const uint32_t need = (73u - s_rep.k) / 8u + 1u;
        const uint32_t n = rep_landed();
        if (n >= need && n + 3u < C3_LAND_MAX) {
            /* the packet's start from the bytes landed: wait for the next one to land (8 us a byte; a byte that
             * happens to be the fill shows only with the one after it) */
            const volatile uint8_t *b = em_ptr(s_rep.buf);
            const uint32_t from = bb_now_us();
            uint32_t now  = from;
            uint32_t last = 0u;
            do {
                now = bb_now_us();
                last = (b[n + 2u] != C3_FILL) ? n + 3u : (b[n + 1u] != C3_FILL) ? n + 2u : (b[n] != C3_FILL) ? n + 1u : 0u;
            } while (last == 0u && (int32_t)(now - from) < 30);
            const uint32_t ts = now - (uint32_t)C3_LAND_US - s_rep.k - 8u * (last - 1u);
            if (last == 0u || (int32_t)(ts - (s_rep.win_from - 20u)) < 0 || (int32_t)(ts - (s_rep.win_to + 20u)) > 0) {
                /* nothing more came (the reception is over: when it started is not known from here), or a start
                 * outside the window: the RX interrupt and its time stamp decide */
                s_rst.look_unsure++;
            } else {
                s_rst.heard++;
                s_rep.header_seen = true;
                rep_frame(last, ts);
                rep_header(ts);
                if (s_rep.st == REP_PUSHED) {
                    look_arm(s_rep.final_at);
                    if (s_rep.slots == 3u && s_poll_task) {
                        vTaskNotifyGiveFromISR(s_poll_task, &woken); /* br_engine_rx_more */
                    }
                }
            }
        } else if ((int32_t)(t0 - (s_rep.win_to + C3_LOOK_FIRST_US + 2u * C3_LOOK_STEP_US)) < 0) {
            look_arm(t0 + C3_LOOK_STEP_US);
        } else {
            s_rep.st = REP_NONE;
        }
    } else if (s_rep.st == REP_PUSHED && !s_rep.final_done) {
        const uint32_t n = rep_landed();
        rep_frame(n, s_rep.p_us);
        rep_pick();
        end_tmr_now(s_rep.rx_slot); /* the window is over once the reception is (the answer may cut it before) */
        const uint32_t took = bb_now_us() - t0;
        s_rst.final_max_us = took > s_rst.final_max_us ? took : s_rst.final_max_us;
    }
    portEXIT_CRITICAL_ISR(&s_mux);
    const uint32_t took = bb_now_us() - t0;
    s_rst.look_max_us = took > s_rst.look_max_us ? took : s_rst.look_max_us;
    return woken == pdTRUE;
}

/* RX interrupt of the window (frame callback, irq 2): the descriptor holds the reception and its exact stamp */
IRAM_ATTR static void rep_rx_irq(c3_slot_t *sl)
{
    if (!sl->rx_got_pkt || s_rep.irq_done) {
        return; /* the end interrupt after the RX interrupt: done (it counted every reception twice before) */
    }
    s_rep.irq_done = true;
    const radio_evt_t *d = &sl->rx_staged;
    const uint32_t ts = d->rx_timestamp_us - (uint32_t)C3_STAMP_US - s_rep.k;
    if (!s_rep.id_only && ((int32_t)(ts - (s_rep.win_from - 25u)) < 0 || (int32_t)(ts - (s_rep.win_to + 25u)) > 0)) {
        /* A packet that started outside the window: an empty item searches again and again until its abort takes
         * effect, and can catch the central's packet of a later slot. Taken as this slot's, it moved the engine's clock
         * by a slot pair and the link went deaf (2026-12-22): not ours. */
        sl->rx_got_pkt = false;
        s_rst.out_of_window++;
        return;
    }
    if (s_rep.header_seen) {
        const int32_t diff = (int32_t)(s_rep.p_us - ts); /* the landing estimate against the stamp */
        if (s_rst.stamp_land_n == 0u || diff < s_rst.stamp_land_min) {
            s_rst.stamp_land_min = diff;
        }
        if (s_rst.stamp_land_n == 0u || diff > s_rst.stamp_land_max) {
            s_rst.stamp_land_max = diff;
        }
        s_rst.stamp_land_sum += diff;
        s_rst.stamp_land_n++;
    }
    radio_evt_t *ev = &s_rep.ev;
    if (s_rep.id_only) {
        /* the ID ended at the length byte (LEN_ERR): 40 of its 64 bits checked */
        *ev = *d;
        ev->rx_len          = 0u;
        ev->raw_len         = 0u;
        ev->rx_timestamp_us = ts;
        ev->slot_tag        = s_rep.rx_tag;
        s_rep.ev_ready      = true;
        s_rst.heard++;
        if (s_rep.st == REP_WAIT) {
            br_radio_rx_ind_t ind;
            rep_ind(&ind);
            const br_radio_tx_req_t *tx = br_engine_pick_reply(s_eng, s_rep.rx_tag, &ind);
            if (tx != NULL && rep_push(tx)) {
                s_rep.final_done = true;
            } else if (tx != NULL) {
                rep_unsent(tx); /* the engine lays the next windows on the central's grid (sl_answer_late) */
            }
            s_rep.st = REP_PICKED;
        }
        return;
    }
    if (s_rep.st == REP_PICKED || s_rep.final_done) {
        if (s_rep.ev_ready) {
            s_rep.ev.rx_timestamp_us = ts; /* the engine follows the central's clock with the exact stamp */
            s_rep.ev.rssi_dbm        = d->rssi_dbm;
        }
        return;
    }
    /* the descriptor's reception in the engine's framing (access address on bits 0..31) */
    uint8_t *q = s_rep_q;
    q[0] = d->rx_hdr;
    q[1] = d->rx_len;
    const uint16_t nq = (uint16_t)(2u + (d->raw_len < BR_RAW_BUF_MAX - 2u ? d->raw_len : BR_RAW_BUF_MAX - 2u));
    memcpy(&q[2], d->raw, nq - 2u);
    uint8_t *e = s_rep_e;
    const uint16_t m = s_rep.k == 0u ? nq : br_frame_from_offset(s_rep.sw, s_rep.k, q, nq, e, (uint16_t)sizeof s_rep_e);
    const uint8_t *f = s_rep.k == 0u ? q : e;
    ev->is_tx           = false;
    ev->skipped         = false;
    ev->sync_matched    = true;
    ev->rssi_dbm        = d->rssi_dbm;
    ev->rx_hdr          = f[0];
    ev->rx_len          = f[1];
    ev->raw_len         = m > 2u ? (uint16_t)(m - 2u) : 0u;
    memcpy(ev->raw, &f[2], ev->raw_len);
    ev->rx_timestamp_us = s_rep.header_seen ? s_rep.p_us : ts; /* the stamp once picked (above) */
    ev->slot_tag        = s_rep.rx_tag;
    s_rep.ev_ready      = true;
    if (!s_rep.header_seen) {
        /* in before a look saw it (a short length byte): header and packet at once */
        s_rst.irq_first++;
        s_rst.heard++;
        s_rep.header_seen = true;
        rep_header(ts);
    }
    rep_pick();
    ev->rx_timestamp_us = ts;
}

/* the window is over (frame callback, irq 0, 1 or 4): its report for the engine */
IRAM_ATTR static void rep_rx_end(c3_slot_t *sl, uint8_t irq_type)
{
    radio_evt_t ev;
    if (s_rep.ev_ready) {
        if (!sl->rx_got_pkt) {
            s_rst.rx_preempted++; /* no RX interrupt: the reception was cut (by the answer) */
            if (!s_rep.final_done) {
                rep_frame(rep_landed(), s_rep.p_us);
            }
        }
        if (s_rep.st == REP_PUSHED && !s_rep.final_done) {
            rep_pick(); /* cut off before the last look: what landed */
        }
        ev = s_rep.ev;
    } else {
        memset(&ev, 0, sizeof(ev));
        ev.skipped   = (irq_type != 0u);
        ev.chan_1mhz = sl->rx_chan;
        ev.slot_tag  = sl->slot_tag;
    }
    ev.irq_type     = irq_type;
    sl->rx_got_pkt  = false;
    sl->rx_reported = false;
    sl->active      = false;
    sl->reply       = false;
    s_rep.st        = REP_IDLE;
    s_rep.ev_ready  = false;
    if (s_look_tmr) {
        gptimer_set_alarm_action(s_look_tmr, NULL);
    }
    evt_push_isr(&ev);
}

/* the answer item is over */
IRAM_ATTR static void rep_tx_end(uint8_t irq_type)
{
    c3_slot_t *sl = &s_pool[C3_REPLY_SLOT];
    radio_evt_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.is_tx    = true;
    ev.skipped  = (irq_type == 4u) || s_rtx.unsent; /* broken or stale: not what the engine picked */
    ev.irq_type = irq_type;
    ev.slot_tag = s_rtx.tag;
    sl->active  = false;
    s_rtx.pending = false;
    REG32(C3_TIMGENCNTL) = (REG32(C3_TIMGENCNTL) & ~0x03FF0000u) | (400u << 16); /* 200 us, as after init */
    if (irq_type == 4u) {
        s_rst.tx_skip++;
    } else {
        s_rst.tx_done++;
        const uint32_t t = bb_now_us() - s_rtx.et;
        s_rst.tx_over_n++;
        s_rst.tx_over_sum += t;
        s_rst.tx_over_max = t > s_rst.tx_over_max ? t : s_rst.tx_over_max;
    }
    evt_push_isr(&ev);
}

/* the window's item starts (arbiter start callback, some 300 us before it): the buffer the packet lands in, marked */
IRAM_ATTR static void rep_start(uint8_t slot_id)
{
    if (!s_pool[slot_id].reply || s_rep.st != REP_WAIT || s_rep.rx_slot != slot_id) {
        return;
    }
    const uint8_t idx = ((volatile uint8_t *)p_lld_env)[216];
    volatile uint16_t *rxd = (volatile uint16_t *)(em_ptr(EM_RXDESC_OFF) + (uint32_t)idx * EM_RXDESC_STRIDE);
    if (rxd[9] != 0u) {
        const bool armed = s_rep.buf != 0u; /* c3_sched_rx_reply armed the look only with a buffer */
        s_rep.desc = idx;
        s_rep.buf  = rxd[9];
        memset(em_ptr(s_rep.buf), C3_FILL, C3_LAND_MAX + 1u);
        if (!armed && !s_rep.id_only) {
            look_arm(s_rep.win_from + C3_LOOK_FIRST_US + s_rep.k);
        }
    }
}

/* The answer item's receive phase took an RX descriptor (LEN_ERR, nothing stored) and it was freed: the controller fills
 * the next one now. A window queued before that marked the old one, and its look would see nothing land (in today's
 * timing the window's start callback comes after the answer is over and marks the right one; review, 2026-12-22).
 * Caller holds s_mux. */
IRAM_ATTR static void rep_remark(void)
{
    if (s_rep.st != REP_WAIT || s_rep.id_only || s_rep.header_seen || s_rep.buf == 0u) {
        return;
    }
    const uint8_t idx = ((volatile uint8_t *)p_lld_env)[216];
    if (idx == s_rep.desc) {
        return;
    }
    volatile uint16_t *rxd = (volatile uint16_t *)(em_ptr(EM_RXDESC_OFF) + (uint32_t)idx * EM_RXDESC_STRIDE);
    if (rxd[9] == 0u || rep_landed() != 0u) {
        return;
    }
    s_rep.desc = idx;
    s_rep.buf  = rxd[9];
    memset(em_ptr(s_rep.buf), C3_FILL, C3_LAND_MAX + 1u);
    s_rst.remarked++;
}

/* the answer item never reported (reap_expired_slots_locked, task, s_mux held): the pre-fetch abort instant back to
 * 200 us, and its report as skipped from br_c3_radio_poll (the event queue's only writers are the interrupts) */
static volatile bool     s_reap_report;
static volatile uint32_t s_reap_tag;
static void rep_tx_reaped(void)
{
    if (!s_rtx.pending) {
        return;
    }
    s_rtx.pending = false;
    REG32(C3_TIMGENCNTL) = (REG32(C3_TIMGENCNTL) & ~0x03FF0000u) | (400u << 16);
    s_reap_tag    = s_rtx.tag;
    s_reap_report = true;
    s_rst.tx_reaped++;
}

/* a window that never reported (reap_expired_slots_locked, s_mux held): the next one may be queued */
static void rep_reaped(c3_slot_t *sl)
{
    sl->reply = false;
    if (s_rep.st != REP_IDLE && s_rep.rx_slot == sl->slot_id) {
        s_rep.st       = REP_IDLE;
        s_rep.ev_ready = false;
        s_rst.reaped++;
        if (s_look_tmr) {
            gptimer_set_alarm_action(s_look_tmr, NULL);
        }
    }
}

static void rep_init(void)
{
#if !defined(SOFTBR_C3_PROBE) && !defined(SOFTBR_C3_SPROBE)
    /* A TX item (format 2, an LE central's connection event) listens after its packet: IFS 150 us, then a search of
     * RWBLECNTL [3:0] (15 after init; the item was over 240 us after its packet whatever its CS +0x1a, probe stage 5).
     * An answer padded to the length byte ends 448 us after its start, so that search lay on the central's next
     * slot: it took the central's packet, the event went on (TX again, RX again ...) at priority 31, every window
     * behind it was skipped, and the link went deaf until its supervision timeout (2026-12-22). The search is cut to
     * its shortest; the central role never used it either. */
    REG32(BLE_RWBLECNTL) = (REG32(BLE_RWBLECNTL) & ~(BLE_RWBLECNTL_ABORT | 0xFu)) | 1u;
    /* the C3 has two general-purpose timers: the end aborts take one, the looks the other (the bench probes use it) */
    gptimer_config_t c = {.clk_src = GPTIMER_CLK_SRC_DEFAULT, .direction = GPTIMER_COUNT_UP, .resolution_hz = 1000000u};
    gptimer_event_callbacks_t cbs = {.on_alarm = look_cb};
    if (gptimer_new_timer(&c, &s_look_tmr) != ESP_OK) {
        s_look_tmr = NULL;
    } else if (gptimer_register_event_callbacks(s_look_tmr, &cbs, NULL) != ESP_OK || gptimer_enable(s_look_tmr) != ESP_OK ||
               gptimer_start(s_look_tmr) != ESP_OK) {
        gptimer_del_timer(s_look_tmr);
        s_look_tmr = NULL;
    }
    if (s_look_tmr == NULL) {
        printf("c3_radio: no timer for the peripheral role\n");
    }
#endif
}

size_t br_c3_radio_reply_text(char *out, size_t size)
{
    const c3_rep_stats_t r = s_rst;
    const int n = snprintf(out, size,
        "periph: windows %lu (ID %lu), heard %lu (in before a look %lu), answers guessed %lu pushed %lu (late %lu), picked %lu "
        "(late %lu, moved %lu, cancelled %lu), sent %lu skipped %lu, cut %lu, reaped %lu stuck %lu, look unsure %lu, outside the "
        "window %lu | landing - stamp %ld..%ld avg %ld (%lu) | look max %lu us, final %lu us | answer item over after %lu us "
        "(max %lu), its receive phase took %lu | broken late %lu, unqueued %lu, buffer moved %lu, answers reaped %lu, windows "
        "opened later %lu, too close %lu, past the scheduler %lu\n",
        (unsigned long)r.windows, (unsigned long)r.id_windows, (unsigned long)r.heard, (unsigned long)r.irq_first,
        (unsigned long)r.guessed, (unsigned long)r.pushed, (unsigned long)r.push_late, (unsigned long)r.finals,
        (unsigned long)r.final_late, (unsigned long)r.moved, (unsigned long)r.cancelled, (unsigned long)r.tx_done,
        (unsigned long)r.tx_skip, (unsigned long)r.rx_preempted, (unsigned long)r.reaped, (unsigned long)r.stuck,
        (unsigned long)r.look_unsure, (unsigned long)r.out_of_window,
        (long)r.stamp_land_min, (long)r.stamp_land_max,
        (long)(r.stamp_land_n ? r.stamp_land_sum / (int32_t)r.stamp_land_n : 0), (unsigned long)r.stamp_land_n,
        (unsigned long)r.look_max_us, (unsigned long)r.final_max_us,
        (unsigned long)(r.tx_over_n ? r.tx_over_sum / r.tx_over_n : 0u), (unsigned long)r.tx_over_max,
        (unsigned long)s_stats.tx_rx_discarded, (unsigned long)r.broken, (unsigned long)r.unsent,
        (unsigned long)r.remarked, (unsigned long)r.tx_reaped, (unsigned long)r.shifted, (unsigned long)r.too_close,
        (unsigned long)r.win_pushed);
    return n > 0 ? ((size_t)n < size ? (size_t)n : size - 1u) : 0u;
}

/* how much later than start a window has to open so that the answer item before it is over in time for its fetch */
static uint32_t rep_window_shift(uint32_t start)
{
    if (!s_rtx_over_valid) {
        return 0u;
    }
    const int32_t gap = (int32_t)(start - s_rtx_over);
    if (gap >= (int32_t)C3_FETCH_GAP_US) {
        s_rtx_over_valid = s_rtx.pending; /* long over: not looked at again once the clock has wrapped */
        return 0u;
    }
    return (uint32_t)((int32_t)C3_FETCH_GAP_US - gap);
}

static int c3_sched_rx_reply(void *ctx, const br_radio_rx_req_t *rx, const br_radio_tx_req_t *hint)
{
    (void)ctx;
    (void)hint;
    if (!s_radio_inited || !rx || !s_look_tmr || !s_eng || s_pool[C3_REPLY_SLOT].tx_buf_em == 0u) {
        return -1;
    }
    uint32_t now_hs;
    uint16_t now_hus;
    bb_time_get(&now_hs, &now_hus);
    /* after an answer of ours: up to 50 us later than usual, and not at all when that is not enough. An answer of 3
     * slots is over some 225 us before the central's next slot. */
    const uint32_t shift = rep_window_shift(rx->anchor_us - C3_RX_EARLY_US);
    if (shift > C3_RX_EARLY_US - C3_RX_EARLY_MIN_US) {
        s_rst.too_close++;
        return -1;
    }
    const uint32_t rx_air_us = rx->anchor_us - C3_RX_EARLY_US + shift;
    uint32_t rx_hs, rx_hus;
    int32_t  rx_delta = 0;
    if (!us_to_bb_time_from(now_hs, now_hus, rx_air_us, &rx_hs, &rx_hus, &rx_delta) ||
        rx_delta < (int32_t)C3_PUSH_LEAD_US) {
        s_stats.push_late++;
        return -1;
    }
    s_rst.shifted += shift != 0u ? 1u : 0u;
    /* the offset of the access address in the central's sync word: a length byte of 40 or more for a window for 1-slot
     * packets (the answer's priority cuts a longer one), one of a 3-slot packet for long windows (br_pick_offsets); an ID
     * window takes bits 0..31 and stops at the length byte */
    uint8_t k = 0u;
    if (!rx->id_only && rx->sync_word != 0u) {
        static uint64_t last_sw;
        static bool last_mic;
        static br_offsets_t of;
        if (rx->sync_word != last_sw || br_rx_len_mic(rx->max_len) != last_mic) {
            br_pick_offsets_for(rx->sync_word, rx->max_len, &of);
            last_sw  = rx->sync_word;
            last_mic = br_rx_len_mic(rx->max_len);
        }
        k = (br_rx_len_long(rx->max_len) && of.has_long) ? of.k_long : of.k_short;
    }
    const uint32_t aa = rx->sync_word != 0u ? (uint32_t)(rx->sync_word >> k) : rx->access_addr;
    uint16_t win_us = (uint16_t)(clamp_rx_win_us(rx->max_duration_us) - shift);

    portENTER_CRITICAL(&s_mux);
    reap_expired_slots_locked(now_hs, now_hus);
    if (s_rep.st != REP_IDLE) {
        if (s_pool[s_rep.rx_slot].active && s_pool[s_rep.rx_slot].reply) {
            portEXIT_CRITICAL(&s_mux);
            return -1;
        }
        s_rst.stuck++; /* its window is gone without a report: never wait for it */
        s_rep.st = REP_IDLE;
    }
    /* too late for the arbiter, or too late by the time the window is set up (2026-12-25: refused with up to 950 us left
     * at this point) */
    const bool now_push = rx_delta < (int32_t)(s_arb_min_lead_us + C3_WIN_SETUP_US) && !others_locked(false);
    uint8_t p = 0u;
    c3_slot_t *sl = find_free_slot_locked(false, &p);
    if (!sl) {
        s_stats.pool_full++;
        portEXIT_CRITICAL(&s_mux);
        return -1;
    }
    prep_baseband_mode_locked();
    set_chan_1mhz(sl->ch_idx, rx->chan_1mhz);
    prep_cs_common(sl->cs_idx, CS_FMT_RX_TEST, sl->ch_idx, aa, 0x555555u);
    volatile uint16_t *csr = cs_ptr(sl->cs_idx);
    /* a packet window searches only as long as the packet may start late; an ID window over its whole length */
    csr[CS_W_RXWINSZDEF] = rx->id_only ? win_us
                                       : (uint16_t)((C3_RX_EARLY_US - shift + rx->rx_sync_win_us + C3_RX_SYNC_TAIL_US + k + 1u) / 2u);
    csr[CS_W_RXMAXBUF]   = rx->id_only ? 0u : 255u;
    csr[CS_W_RXMAXTIME]  = 0u;
    csr[74 / 2] = 0u;
    csr[76 / 2] = 0u;
    csr[78 / 2] = 0u;
    sl->rx_shift = 0u; /* the reply path frames the bytes itself */
    const uint32_t eff = win_us < 313u ? 313u : win_us;
    br_bb_add_us(rx_hs, rx_hus, eff + 3000u, &sl->deadline_hs, &sl->deadline_hus);
    sl->gen          = next_slot_gen_locked();
    sl->slot_tag     = rx->slot_tag;
    sl->rx_chan      = rx->chan_1mhz;
    sl->rx_got_pkt   = false;
    sl->rx_reported  = false;
    sl->rx_anchor_us = rx->anchor_us;
    sl->active       = true;
    sl->reply        = true;
    /* the buffer the packet will land in: the RX descriptor the controller fills next, marked so the landing shows */
    const uint8_t idx = ((volatile uint8_t *)p_lld_env)[216];
    volatile uint16_t *rxd = (volatile uint16_t *)(em_ptr(EM_RXDESC_OFF) + (uint32_t)idx * EM_RXDESC_STRIDE);
    memset(&s_rep, 0, sizeof(s_rep));
    s_rep.rx_slot  = sl->slot_id;
    s_rep.k        = k;
    s_rep.id_only  = rx->id_only;
    s_rep.mic      = !rx->id_only && br_rx_len_mic(rx->max_len);
    s_rep.direct   = !rx->id_only && br_answers_direct(rx->sync_word);
    s_rep.sw       = rx->sync_word;
    s_rep.rx_tag   = rx->slot_tag;
    s_rep.win_from = rx->anchor_us;
    s_rep.win_to   = rx->anchor_us + rx->rx_sync_win_us;
    s_rep.desc     = idx;
    s_rep.buf      = rxd[9];
    if (s_rep.buf != 0u) {
        memset(em_ptr(s_rep.buf), C3_FILL, C3_LAND_MAX + 1u);
    }
    s_rep.st = REP_WAIT;
    const uint32_t dummy = c3_make_dummy(false, sl->slot_id, sl->gen);
    /* a packet window is aborted by the look once the packet is in; else after it may have started */
    const uint32_t end_off = (uint32_t)(rx->anchor_us + rx->rx_sync_win_us - rx_air_us) + 120u + k;
    bool queued;
    if (now_push) {
        queued = (int32_t)(rx_air_us - bb_now_us()) >= (int32_t)C3_PUSH_LEAD_US;
        if (queued) {
            arb_fill(&sl->elt, sl->cs_idx, sl->slot_id, false, dummy, rx_hs, rx_hus, 2u * (uint32_t)win_us,
                     rx->id_only ? 0u : end_off);
            arb_start(&sl->elt);
            s_rst.win_pushed++;
        } else {
            s_stats.push_late++;
        }
    } else {
        queued = arb_insert(&sl->elt, sl->cs_idx, sl->slot_id, false, dummy, rx_hs, rx_hus, 2u * (uint32_t)win_us,
                            rx->id_only ? 0u : end_off);
    }
    if (!queued) {
        sl->active = false;
        s_rep.st   = REP_IDLE;
        portEXIT_CRITICAL(&s_mux);
        return -1;
    }
    if (!rx->id_only && s_rep.buf != 0u) {
        look_arm(s_rep.win_from + C3_LOOK_FIRST_US + k);
    }
    const uint8_t pairs = s_pool_pairs < s_alloc_pairs ? s_pool_pairs : s_alloc_pairs;
    s_next_rx = (uint8_t)((p + 1u) % pairs);
    s_stats.rx_pushed++;
    s_rst.windows++;
    s_rst.id_windows += rx->id_only ? 1u : 0u;
    portEXIT_CRITICAL(&s_mux);
    return 0;
}

/* c3_cancel_all: true for a slot whose answer is in the ROM ring: it reports, and the slot stays taken until then */
static bool rep_cancel(uint8_t slot_id)
{
    return slot_id == C3_REPLY_SLOT && s_rtx.pending;
}

/* The rest of c3_cancel_all */
static void rep_cancel_all(void)
{
    s_rep.st       = REP_IDLE;
    s_rep.ev_ready = false;
    if (s_look_tmr) {
        gptimer_set_alarm_action(s_look_tmr, NULL);
    }
}

static bool rep_answers(void)
{
    return s_look_tmr != NULL;
}
#else
static void rep_rx_irq(c3_slot_t *sl) { (void)sl; }
static void rep_rx_end(c3_slot_t *sl, uint8_t irq_type) { (void)sl; (void)irq_type; }
static void rep_tx_end(uint8_t irq_type) { (void)irq_type; }
static void rep_start(uint8_t slot_id) { (void)slot_id; }
static void rep_reaped(c3_slot_t *sl) { (void)sl; }
static void rep_tx_reaped(void) {}
static void rep_remark(void) {}
static bool rep_cancel(uint8_t slot_id) { (void)slot_id; return false; }
static void rep_cancel_all(void) {}
static bool rep_answers(void) { return false; }
static void rep_init(void)
{
    /* as with the peripheral role: the search after a TX item cut to its shortest */
    REG32(BLE_RWBLECNTL) = (REG32(BLE_RWBLECNTL) & ~(BLE_RWBLECNTL_ABORT | 0xFu)) | 1u;
}
#endif /* SOFTBR_WITH_INCOMING */

static void c3_cancel_all(void *ctx)
{
    (void)ctx;
    portENTER_CRITICAL(&s_mux);
    bool any_running = false;
    for (uint8_t i = 0u; i < C3_POOL_MAX_SLOTS; i++) {
        c3_slot_t *sl = &s_pool[i];
        if (s_item_running[i] != 0u) {
            any_running = true;
        }
        if (rep_cancel(i)) {
            continue;
        }
        TR('K', i, s_item_running[i]);
        drop_slot_keep_abort(i);
        if (s_use_arb) {
            sl->elt.inserted = false;
            ((sch_arb_remove_fn)r_ip_funcs_p[IP_SLOT_SCH_ARB_REMOVE])(&sl->elt, false);
        }
        sl->active     = false;
        sl->rx_got_pkt = false;
    }
    if (any_running || rep_cancel(C3_REPLY_SLOT)) {
        s_left    = ring_waits();
        s_left_us = bb_now_us();
        force_abort_if_stuck();
    }
    s_evt_head = s_evt_tail = 0u;
    rep_cancel_all();
    portEXIT_CRITICAL(&s_mux);
}

static void c3_radio_caps(void *ctx, br_radio_caps_t *out)
{
    (void)ctx;
    const uint8_t pairs = s_radio_inited && s_alloc_pairs < s_pool_pairs ? s_alloc_pairs : s_pool_pairs;
    out->sched_lead_us        = s_lead_us;
    out->reply_lead_us        = rep_answers() ? C3_WIN_LEAD_US : 0u;
    out->pair_lead_us         = s_use_arb ? C3_PUSH_LEAD_US + C3_PAIR_SETUP_US : 0u;
    out->max_pipelined_slots  = (uint8_t)(pairs * 2u);
    out->supports_gauss_scale = false;
    /* A reception that took a packet runs to the length byte's end and some 80 us more (docs/re/c3-slave-timing.md
     * 10), and an entry the baseband pre-fetches meanwhile never starts: the ROM ring then stalls until sch_prog.c
     * 563/560 (voice, 2026-12-19: an ACL TX queued in the slot after the voice reception) */
    out->rx_holds_next_slot   = true;
    /* a 1-slot packet in a window for 3-slot ones is answered from its header (look_cb) */
    out->answers_early        = rep_answers();
}

static void c3_set_gauss_bt05(void *ctx, bool en) { (void)ctx; (void)en; }
static uint32_t c3_now_us(void *ctx) { (void)ctx; return bb_now_us(); }
static void c3_random(void *ctx, uint8_t *buf, uint16_t len) { (void)ctx; esp_fill_random(buf, len); }

static void c3_timer_start(void *ctx, uint32_t delay_us)
{
    (void)ctx;
    if (delay_us < 50u) {
        delay_us = 50u;
    }
    esp_timer_stop(s_eng_timer);
    esp_timer_start_once(s_eng_timer, delay_us);
}

static void c3_timer_stop(void *ctx)
{
    (void)ctx;
    esp_timer_stop(s_eng_timer);
    s_timer_fired = false;
}

static void c3_hci_to_host(void *ctx, const uint8_t *h4, uint16_t len)
{
    (void)ctx;
    if (s_hci_cb) {
        s_hci_cb(s_hci_ctx, h4, len);
    }
}

static void c3_log(void *ctx, int level, const char *msg)
{
    (void)ctx;
    if (level <= 2) {
        printf("br_ll[%d]: %s\n", level, msg);
    }
}

static void c3_trace(void *ctx, const br_trace_t *tr) { (void)ctx; (void)tr; }

void br_c3_radio_attach(br_engine_t *eng, void (*hci_to_host)(void *ctx, const uint8_t *h4, uint16_t len), void *hci_ctx)
{
    s_eng       = eng;
    s_hci_cb    = hci_to_host;
    s_hci_ctx   = hci_ctx;
    s_poll_task = xTaskGetCurrentTaskHandle();
}

void br_c3_radio_fill_ops(br_platform_ops_t *ops)
{
    memset(ops, 0, sizeof(*ops));
    ops->schedule_tx    = c3_sched_tx;
    ops->schedule_rx    = c3_sched_rx;
    ops->schedule_tx_rx = c3_sched_tx_rx;
#if SOFTBR_WITH_INCOMING
    ops->schedule_rx_reply = (s_look_tmr && s_pool && s_pool[C3_REPLY_SLOT].tx_buf_em != 0u) ? c3_sched_rx_reply : NULL;
#endif
    ops->cancel_all     = c3_cancel_all;
    ops->radio_caps     = c3_radio_caps;
    ops->set_gauss_bt05 = c3_set_gauss_bt05;
    ops->hci_to_host    = c3_hci_to_host;
    ops->now_us         = c3_now_us;
    ops->random         = c3_random;
    ops->timer_start    = c3_timer_start;
    ops->timer_stop     = c3_timer_stop;
    ops->log            = c3_log;
    ops->trace          = c3_trace;
}

void br_c3_radio_poll(uint32_t wait_ms)
{
    s_poll_task = xTaskGetCurrentTaskHandle();
    if (s_evt_head == s_evt_tail && !s_timer_fired) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }

#if SOFTBR_WITH_INCOMING
    if (s_eng) {
        br_engine_rx_more(s_eng);
    }
    if (s_reap_report) {
        s_reap_report = false;
        if (s_eng) {
            br_engine_on_tx_done(s_eng, s_reap_tag, true); /* an answer item reaped (rep_tx_reaped) */
        }
    }
#endif
    while (s_evt_head != s_evt_tail) {
        radio_evt_t ev = s_evt_q[s_evt_tail];
        s_evt_tail = (uint8_t)((s_evt_tail + 1u) % EVT_Q_LEN);
        if (!s_eng) {
            continue;
        }
        if (ev.is_tx) {
            br_engine_on_tx_done(s_eng, ev.slot_tag, ev.skipped);
        } else {
            if (ev.sync_matched) {
                static uint32_t log_n;
                if (log_n < 20u) {
                    log_n++;
                    printf("rx sync! ch=%u (%s) rssi=%d stat=0x%04x hdr=0x%02x len=%u raw:",
                           (unsigned)ev.chan_1mhz, (ev.chan_1mhz & 1u) ? "odd" : "even",
                           (int)ev.rssi_dbm, ev.rxstat, (unsigned)ev.rx_hdr, (unsigned)ev.rx_len);
                    uint16_t n = ev.raw_len > 12u ? 12u : ev.raw_len;
                    for (uint16_t i = 0; i < n; i++) {
                        printf(" %02x", ev.raw[i]);
                    }
                    printf("\n");
                }
            }
            br_radio_rx_ind_t ind;
            memset(&ind, 0, sizeof(ind));
            ind.skipped         = ev.skipped;
            ind.sync_matched    = ev.sync_matched;
            ind.rssi_dbm        = ev.rssi_dbm;
            ind.rx_timestamp_us = ev.rx_timestamp_us;
            ind.rx_hdr          = ev.rx_hdr;
            ind.rx_len          = ev.rx_len;
            ind.raw_len         = ev.raw_len;
            ind.raw_payload     = ev.sync_matched ? ev.raw : NULL;
            s_turn_from = ev.irq_us;
#ifdef SOFTBR_C3_PROBE
            br_diag_stats_t d0, d1;
            if (ev.probe != 0u) {
                br_engine_get_stats(s_eng, &d0);
            }
#endif
            br_engine_on_rx_done(s_eng, ev.slot_tag, &ind);
#ifdef SOFTBR_C3_PROBE
            if (ev.probe != 0u) {
                br_engine_get_stats(s_eng, &d1);
                c3_probe_acc_t *a = &s_pacc[ev.probe - 1u];
                a->fed++;
                a->hec += d1.rx_hec_ok - d0.rx_hec_ok;
                a->crc_ok += d1.rx_crc_ok - d0.rx_crc_ok;
                a->crc_bearing += (d1.rx_crc_ok - d0.rx_crc_ok) + (d1.rx_crc_err - d0.rx_crc_err);
            }
#endif
            s_turn_from = 0u;
        }
    }

    if (s_timer_fired) {
        s_timer_fired = false;
        if (s_eng) {
            br_engine_on_timer(s_eng);
        }
    }
}

void br_c3_radio_get_stats(br_c3_stats_t *out) { *out = s_stats; }
void br_c3_radio_reset_stats(void) { memset(&s_stats, 0, sizeof(s_stats)); }

size_t br_c3_radio_text(char *out, size_t size)
{
    const br_c3_stats_t st = s_stats;
#define AVG(sum, n) ((unsigned long)((n) ? (sum) / (n) : 0u))
    size_t len = 0;
    static const char *const kind[2] = {"1-slot", "long"};
    for (unsigned k = 0; k < 2u && len < size; k++) {
        const int n = snprintf(out + len, size - len,
                               "rx %s: %lu heard, in after %lu (max %lu) us, over after %lu (max %lu); %lu empty, over "
                               "after %lu (max %lu)\n",
                               kind[k], (unsigned long)st.rx_t_n[k], AVG(st.rx_t_irq_sum[k], st.rx_t_n[k]),
                               (unsigned long)st.rx_t_irq_max[k], AVG(st.rx_t_end_sum[k], st.rx_t_n[k]),
                               (unsigned long)st.rx_t_end_max[k], (unsigned long)st.rx_t_empty_n[k],
                               AVG(st.rx_t_empty_sum[k], st.rx_t_empty_n[k]), (unsigned long)st.rx_t_empty_max[k]);
        if (n < 0) {
            break;
        }
        len += (size_t)n;
    }
#ifdef SOFTBR_C3_PROBE
    if (len < size) {
        len += probe_text(out + len, size - len);
    }
#endif
    if (len < size) {
        const int n = snprintf(out + len, size - len, "packet in to next pair queued: %lu us (max %lu), %lu times; lead %lu us\n",
                               AVG(st.turn_sum, st.turn_n), (unsigned long)st.turn_max, (unsigned long)st.turn_n,
                               (unsigned long)s_lead_us);
        len += n > 0 ? (size_t)n : 0u;
    }
#undef AVG
    return len < size ? len : (size ? size - 1u : 0u);
}


#ifdef SOFTBR_C3_SPROBE
/* ==== Slave timing probes (docs/re/c3-slave-timing.md 8 and 11: P0 to P4), -DSOFTBR_C3_SPROBE=1 on a2dp_tone ====
 * The C3 alone, an SDR listening (tools/br_sniff.py --mhz 2441). Each case sends pairs: A, a POLL on 2441 MHz queued
 * through the arbiter at anchor T, padded so that its transmission ends where the case wants it; B, a DH1 on 2442 MHz
 * at T + 625 carrying the case number, pushed straight into the ROM ring from a timer (no arbiter) "lead" us before its
 * start, with the access address on sync word bits 0..31 (padded to the length byte, c3_tx_direct). The case's
 * registers are written just before B is pushed and put back when B is over.
 *   stage 1 (P1, P2): prefetch time (TIMGENCNTL [8:0], prefetch abort [25:16] 50 us more) against the gap between A's
 *                     end and B's start: does B start?
 *   stage 2 (P2):     B's push lead
 *   stage 3 (P3, P4): something about B changed d us before its start: 1 payload, 2 TXDESC data pointer, 3 length,
 *                     4 header byte, 5 access address, 6 channel, 7 its ET entry pointed at a dummy CS, 8 its ET
 *                     entry skipped (status 6 and the stack's skip handler)
 *   stage 4 (P1):     shorter prefetch and TX power-up (0x60031080 [7:0]) together (may stop the ring: a reset goes
 *                     on with the next case) */
#include "esp_system.h"
#include "esp_mac.h"

#define SP_TIMGENCNTL 0x600310E0u
#define SP_PWRUP_1M   0x60031080u
#define SP_CH_A       39u /* 2441 MHz */
#define SP_CH_B       40u
#define SP_CS_DUMMY   6u
#define IP_SLOT_SCH_PROG_SKIP (0x6d0 / 4)
typedef void (*sch_prog_skip_fn)(uint8_t);

typedef struct {
    uint8_t  stage;
    uint8_t  mode;
    uint16_t pf_us;  /* prefetch (0: as it is) */
    uint16_t pu_us;  /* TX power-up (0: as it is) */
    uint16_t gap;    /* from the end of A's transmission to B's start */
    uint16_t lead;   /* B pushed this long before its start */
    int16_t  d_us;   /* stage 3: the change this long before B's start */
    uint16_t n;
    uint8_t  bprio;  /* B's priority (prio_1 of its ET entry); A has the arbiter's (rwip_priority[12]) */
} sp_case_t;

static volatile uint8_t  s_sp_amask, s_sp_bmask;
static volatile uint32_t s_sp_agen, s_sp_bgen;
static volatile uint32_t s_sp_bend;     /* when B was over, after its start (0: not yet) */
static volatile int32_t  s_sp_blead;    /* the lead B was pushed with */
static uint32_t          s_sp_bet, s_sp_bhs, s_sp_bhus, s_sp_bdummy, s_sp_bend_off, s_sp_bbw;
static uint8_t           s_sp_bprio[4] = {31u, 0u, 0u, 15u};
static uint32_t          s_sp_tg, s_sp_pu, s_sp_tg_def, s_sp_pu_def;
static volatile bool     s_sp_applied;
static gptimer_handle_t  s_sp_tmr;      /* one timer (the C3 has two, the end aborts take the other) */
static volatile uint8_t  s_sp_tstate;   /* 1: B's push is next, 2: the change */
static uint64_t          s_sp_chg_cnt;  /* the timer's count for the change */
static volatile uint8_t  s_sp_mode;
static uint16_t          s_sp_buf2;
static uint8_t           s_sp_b_len, s_sp_b_hdr;
static RTC_NOINIT_ATTR uint32_t s_sp_magic, s_sp_resume;

IRAM_ATTR static void sp_regs(bool on)
{
    if (on && !s_sp_applied) {
        if (s_sp_tg) {
            REG32(SP_TIMGENCNTL) = s_sp_tg;
        }
        if (s_sp_pu) {
            REG32(SP_PWRUP_1M) = s_sp_pu;
        }
        s_sp_applied = true;
    } else if (!on && s_sp_applied) {
        REG32(SP_TIMGENCNTL) = s_sp_tg_def;
        REG32(SP_PWRUP_1M)   = s_sp_pu_def;
        s_sp_applied = false;
    }
}

IRAM_ATTR static void sp_frm(uint8_t slot_id, uint32_t gen, uint8_t irq_type)
{
    if (irq_type == 2u && slot_id < C3_POOL_MAX_SLOTS) {
        rxdesc_check_fn rx_chk  = (rxdesc_check_fn)r_ip_funcs_p[IP_SLOT_RXDESC_CHECK];
        rxdesc_free_fn  rx_free = (rxdesc_free_fn)r_ip_funcs_p[IP_SLOT_RXDESC_FREE];
        for (int g = 0; g < 10 && rx_chk(s_pool[slot_id].cs_idx); g++) {
            rx_free();
        }
    }
    const bool end = (irq_type == 0u || irq_type == 1u || irq_type == 4u);
    if (slot_id == 2u && gen == s_sp_agen) {
        s_sp_amask |= (uint8_t)(1u << irq_type);
        if (end) {
            end_tmr_clear(2u);
            arb_done(&s_pool[2].elt);
        }
    } else if (slot_id == 4u && gen == s_sp_bgen) {
        s_sp_bmask |= (uint8_t)(1u << irq_type);
        if (end) {
            s_sp_bend = bb_now_us() - s_sp_bet;
            end_tmr_clear(4u);
            sp_regs(false);
        }
    }
}

/* ring index of the entry holding dummy, 0xFF: none */
IRAM_ATTR static uint8_t sp_ring_idx(uint32_t dummy)
{
    const uint8_t next = sch_prog_env[257] & 15u;
    for (uint8_t i = sch_prog_env[256] & 15u, n = 0u; i != next && n < 16u; i = (uint8_t)((i + 1u) & 15u), n++) {
        const uint8_t *e = &sch_prog_env[(uint32_t)i * 16u];
        const uint32_t d = (uint32_t)e[8] | ((uint32_t)e[9] << 8) | ((uint32_t)e[10] << 16) | ((uint32_t)e[11] << 24);
        if (e[12] != 0u && d == dummy) {
            return i;
        }
    }
    return 0xFFu;
}

IRAM_ATTR static void sp_skip_entry(uint8_t i)
{
    volatile uint16_t *et = (volatile uint16_t *)em_ptr(EM_ET_OFF);
    et[(uint32_t)i * 8u] = (uint16_t)((et[(uint32_t)i * 8u] & ~0x38u) | 0x30u);
    ((sch_prog_skip_fn)r_ip_funcs_p[IP_SLOT_SCH_PROG_SKIP])(255u);
}

/* the late change of stage 3 */
IRAM_ATTR static void sp_change(void)
{
    const c3_slot_t *b = &s_pool[4];
    volatile uint16_t *txd = (volatile uint16_t *)em_ptr(b->txdesc_em);
    volatile uint16_t *cs  = cs_ptr(b->cs_idx);
    portENTER_CRITICAL_ISR(&s_mux);
    switch (s_sp_mode) {
    case 1:
        memcpy(em_ptr(b->tx_buf_em), em_ptr(s_sp_buf2), s_sp_b_len);
        break;
    case 2:
        txd[2] = s_sp_buf2;
        break;
    case 3:
        txd[1] = (uint16_t)((20u << 8) | s_sp_b_hdr);
        break;
    case 4:
        txd[1] = (uint16_t)(((uint16_t)s_sp_b_len << 8) | (uint8_t)(s_sp_b_hdr ^ 0xFFu));
        break;
    case 5:
        cs[CS_W_SYNCWL] ^= 0x00FFu;
        break;
    case 6:
        em_ptr(EM_FT_OFF)[b->ch_idx + 1u] = SP_CH_B + 2u;
        break;
    case 7: {
        const uint8_t i = sp_ring_idx(s_sp_bdummy);
        if (i != 0xFFu) {
            volatile uint16_t *et = (volatile uint16_t *)em_ptr(EM_ET_OFF);
            et[(uint32_t)i * 8u + 4u] = (uint16_t)((EM_CS_OFF + SP_CS_DUMMY * EM_CS_STRIDE) / 2u);
        }
        break;
    }
    case 8: {
        const uint8_t i = sp_ring_idx(s_sp_bdummy);
        if (i != 0xFFu) {
            sp_skip_entry(i);
        }
        break;
    }
    default:
        break;
    }
    portEXIT_CRITICAL_ISR(&s_mux);
}

/* B into the ROM ring from a timer, as the live reply would go; then the change of stage 3 */
IRAM_ATTR static bool sp_tmr_cb(gptimer_handle_t t, const gptimer_alarm_event_data_t *ev, void *ctx)
{
    (void)ev;
    (void)ctx;
    if (s_sp_tstate == 1u) {
        portENTER_CRITICAL_ISR(&s_mux);
        sp_regs(true);
        s_sp_blead = (int32_t)(s_sp_bet - bb_now_us());
        push_et(4u, s_sp_bdummy, s_sp_bhs, s_sp_bhus, s_sp_bbw, s_sp_bprio);
        end_tmr_arm(4u, s_sp_bdummy, s_sp_bhs, s_sp_bhus, s_sp_bend_off);
        portEXIT_CRITICAL_ISR(&s_mux);
        s_sp_tstate = 0u;
        if (s_sp_mode != 0u) {
            s_sp_tstate = 2u;
            gptimer_alarm_config_t al = {.alarm_count = s_sp_chg_cnt, .reload_count = 0u,
                                         .flags.auto_reload_on_alarm = false};
            gptimer_set_alarm_action(t, &al);
        }
    } else if (s_sp_tstate == 2u) {
        s_sp_tstate = 0u;
        sp_change();
    }
    return false;
}

static bool sp_case(uint32_t idx, sp_case_t *c)
{
    static const uint16_t pf[] = {150u, 140u, 130u, 120u, 150u};
    static const uint16_t gp[] = {300u, 220u, 180u, 170u, 160u, 150u, 140u, 130u, 120u, 110u, 100u, 80u, 60u};
    static const uint16_t ld[] = {400u, 300u, 250u, 230u, 220u};
    static const uint16_t rw[] = {20u, 10u, 5u, 1u, 0u};
    static const int16_t  dd[] = {250, 200, 175, 150, 125, 100, 75, 50, 25, 0};
    static const uint16_t pw[][2] = {{150u, 80u}, {150u, 60u}, {130u, 60u}, {120u, 60u}, {110u, 60u}, {110u, 80u},
                                     {100u, 60u}, {100u, 40u}, {90u, 40u}, {80u, 40u}, {70u, 30u}, {60u, 30u}};
    memset(c, 0, sizeof(*c));
    c->gap   = 300u;
    c->lead  = 300u;
    c->n     = 40u;
    c->bprio = 31u;
    const uint32_t ngp = sizeof(gp) / sizeof(gp[0]);
    const uint32_t n1  = sizeof(pf) / sizeof(pf[0]) * ngp;
    if (idx < n1) {
        c->stage = 1u;
        c->pf_us = pf[idx / ngp];
        c->gap   = gp[idx % ngp];
        c->bprio = (idx / ngp == sizeof(pf) / sizeof(pf[0]) - 1u) ? 0u : 31u; /* the last row at B's old priority 0 */
        return true;
    }
    idx -= n1;
    if (idx < sizeof(ld) / sizeof(ld[0])) {
        c->stage = 2u;
        c->lead  = ld[idx];
        return true;
    }
    idx -= sizeof(ld) / sizeof(ld[0]);
    if (idx < sizeof(rw) / sizeof(rw[0])) {
        c->stage = 5u;
        c->mode  = (uint8_t)rw[idx]; /* B's CS RXWINSZDEF: how long its receive phase after the TX searches */
        return true;
    }
    idx -= sizeof(rw) / sizeof(rw[0]);
    /* mode 8 (status 6 and the skip handler from outside the stack) asserts at sch_prog.c 205: left out */
    const uint32_t nd = sizeof(dd) / sizeof(dd[0]);
    if (idx < 7u * nd) {
        c->stage = 3u;
        c->mode  = (uint8_t)(1u + idx / nd);
        c->d_us  = dd[idx % nd];
        c->n     = 500u;
        return true;
    }
    idx -= 7u * nd;
    if (idx < sizeof(pw) / sizeof(pw[0])) {
        c->stage = 4u;
        c->pf_us = pw[idx][0];
        c->pu_us = pw[idx][1];
        c->n     = 500u;
        return true;
    }
    return false;
}

static void sp_tx_slot(c3_slot_t *sl, const br_radio_tx_req_t *tx)
{
    memcpy(em_ptr(sl->tx_buf_em), tx->tx_payload, tx->tx_len);
    volatile uint16_t *txd = (volatile uint16_t *)em_ptr(sl->txdesc_em);
    txd[0] = 0u;
    txd[1] = (uint16_t)(((uint16_t)tx->tx_len << 8) | tx->tx_hdr);
    txd[2] = sl->tx_buf_em;
    set_chan_1mhz(sl->ch_idx, tx->chan_1mhz);
    prep_cs_common(sl->cs_idx, C3_TX_FMT, sl->ch_idx, tx->access_addr, 0x555555u);
    volatile uint16_t *cs = cs_ptr(sl->cs_idx);
    cs[CS_W_TXDESCPTR]  = sl->txdesc_em;
    cs[CS_W_RXWINSZDEF] = 20u;
    cs[CS_W_RXMAXBUF]   = 255u;
    cs[68 / 2] = 0u;
    cs[70 / 2] = 0u;
    cs[72 / 2] = 0u;
}

/* the timer's count at engine time at_us */
static uint64_t sp_count_at(uint32_t at_us)
{
    uint64_t cnt = 0u;
    gptimer_get_raw_count(s_sp_tmr, &cnt);
    const int32_t in = (int32_t)(at_us - bb_now_us());
    return cnt + (uint64_t)(in > 5 ? in : 5);
}

static void sp_run_case(uint32_t idx, const sp_case_t *c, uint64_t sw, uint8_t uap)
{
    printf("SP case %lu stage %u mode %u pf %u pu %u gap %u lead %u d %d n %u bprio %u\n", (unsigned long)idx, c->stage,
           c->mode, c->pf_us, c->pu_us, c->gap, c->lead, c->d_us, c->n, c->bprio);
    s_sp_bprio[0] = c->bprio;
    vTaskDelay(pdMS_TO_TICKS(30));
    uint32_t n = 0, a_end = 0, a_skip = 0, b_end = 0, b_ab = 0, b_skip = 0, b_none = 0, b_rec = 0;
    int32_t  lmin = 100000, lmax = -100000;
    uint32_t bt_sum = 0, bt_max = 0, bt_n = 0, st_sum = 0, st_n = 0;
    s_sp_tg = c->pf_us ? ((s_sp_tg_def & ~0x03FF01FFu) | ((uint32_t)(c->pf_us + 50u) * 2u << 16) | (c->pf_us * 2u))
                       : 0u;
    s_sp_pu = c->pu_us ? ((s_sp_pu_def & ~0xFFu) | c->pu_us) : 0u;
    const uint32_t err0 = s_err_count;
    s_err_or = 0u;
    for (uint32_t k = 0; k < c->n; k++) {
        br_radio_tx_req_t a, b, b2, t;
        br_pkt_hdr_t ha = {.lt_addr = 1u, .type = BR_PKT_DH1, .flow = 1u, .arqn = 0u, .seqn = 0u};
        const uint8_t abody[3] = {(uint8_t)(0x02u | (1u << 2) | (2u << 3)), (uint8_t)idx, 0xAAu};
        br_pkt_hdr_t hb = {.lt_addr = 1u, .type = BR_PKT_DH1, .flow = 1u, .arqn = 1u, .seqn = (uint8_t)(k & 1u)};
        /* payload header (L2CAP start, flow, 4 bytes), then the case, the variant, the pair */
        uint8_t body[5] = {(uint8_t)(0x02u | (1u << 2) | (4u << 3)), (uint8_t)idx, 0xA1u, (uint8_t)k, (uint8_t)(k >> 8)};
        uint32_t now_hs;
        uint16_t now_hus;
        bb_time_get(&now_hs, &now_hus);
        const uint32_t now = bb_now_us();
        const uint32_t anc_b = now + s_arb_min_lead_us + 1000u;
        const uint32_t anc_a = anc_b - 625u;
        (void)br_air_build_packet_tx(sw, uap, br_whiten_seed_clk(k * 4u), &ha, abody, sizeof abody, NULL, NULL, SP_CH_A,
                                     anc_a, BR_TX_MODE_IN_PAYLOAD, &a);
        (void)br_air_build_packet_tx(sw, uap, br_whiten_seed_clk(k * 4u + 2u), &hb, body, sizeof body, NULL, NULL,
                                     SP_CH_B, anc_b, BR_TX_MODE_IN_PAYLOAD, &t);
        if (!c3_tx_direct(&t, &b)) {
            printf("SP: B does not fit\n");
            return;
        }
        body[2] = 0xB2u;
        (void)br_air_build_packet_tx(sw, uap, br_whiten_seed_clk(k * 4u + 2u), &hb, body, sizeof body, NULL, NULL,
                                     SP_CH_B, anc_b, BR_TX_MODE_IN_PAYLOAD, &t);
        (void)c3_tx_direct(&t, &b2);
        const uint32_t et_a = anc_a - a.lead_us;
        const uint32_t et_b = anc_b - b.lead_us;
        /* A ends c->gap before B's start: its BLE frame is 80 us + 8 us a byte */
        const int32_t alen = ((int32_t)(et_b - et_a) - (int32_t)c->gap - 80) / 8;
        if (alen < (int32_t)a.tx_len || alen > 250) {
            printf("SP: gap %u not possible\n", c->gap);
            return;
        }
        memset(&a.tx_payload[a.tx_len], 0x55, (size_t)alen - a.tx_len);
        a.tx_len      = (uint8_t)alen;
        a.duration_us = (uint16_t)(80u + 8u * (uint32_t)alen);
        uint32_t ahs, ahus;
        if (!us_to_bb_time_from(now_hs, now_hus, et_a, &ahs, &ahus, NULL) ||
            !us_to_bb_time_from(now_hs, now_hus, et_b, &s_sp_bhs, &s_sp_bhus, NULL)) {
            continue;
        }
        portENTER_CRITICAL(&s_mux);
        sp_tx_slot(&s_pool[2], &a);
        sp_tx_slot(&s_pool[4], &b);
        if (c->stage == 5u) {
            cs_ptr(4u)[CS_W_RXWINSZDEF] = c->mode;
        }
        s_sp_b_len = b.tx_len;
        s_sp_b_hdr = b.tx_hdr;
        memcpy(em_ptr(s_sp_buf2), b2.tx_payload, b2.tx_len);
        if (c->mode == 7u) {
            /* the dummy: a slave connection event (format 3) that listens 10 us for an access address no one sends */
            prep_cs_common(SP_CS_DUMMY, 3u, s_pool[SP_CS_DUMMY].ch_idx, 0x5A3C96E1u, 0x555555u);
            volatile uint16_t *dc = cs_ptr(SP_CS_DUMMY);
            dc[CS_W_RXWINSZDEF] = 10u;
            dc[CS_W_TXDESCPTR]  = s_pool[4].txdesc_em;
            dc[CS_W_RXMAXBUF]   = 255u;
        }
        s_pool[2].gen = next_slot_gen_locked();
        s_pool[4].gen = next_slot_gen_locked();
        s_sp_agen     = s_pool[2].gen;
        s_sp_bgen     = s_pool[4].gen;
        s_sp_amask    = 0u;
        s_sp_bmask    = 0u;
        s_sp_bend     = 0u;
        s_sp_blead    = 0;
        s_sp_bet      = et_b;
        s_sp_bdummy   = c3_make_dummy(true, 4u, s_pool[4].gen);
        s_sp_bbw      = 2u * b.duration_us;
        s_sp_bend_off = b.duration_us - 24u + C3_TX_END_MARGIN_US;
        s_sp_mode     = c->stage == 3u ? c->mode : 0u;
        s_sp_applied  = false;
        /* A's ET entry reserves its own length (bandwidth), as the live TX items do */
        bool ok = arb_insert(&s_pool[2].elt, 2u, 2u, true, c3_make_dummy(true, 2u, s_pool[2].gen), ahs, ahus,
                             2u * (uint32_t)a.duration_us, (uint32_t)a.duration_us - 24u + C3_TX_END_MARGIN_US);
        if (ok) {
            s_sp_chg_cnt = sp_count_at(et_b - (uint32_t)c->d_us);
            s_sp_tstate  = 1u;
            gptimer_alarm_config_t al = {.alarm_count = sp_count_at(et_b - c->lead), .reload_count = 0u,
                                         .flags.auto_reload_on_alarm = false};
            gptimer_set_alarm_action(s_sp_tmr, &al);
        }
        portEXIT_CRITICAL(&s_mux);
        if (!ok) {
            vTaskDelay(pdMS_TO_TICKS(3));
            continue;
        }
        while (s_sp_bend == 0u && (int32_t)(bb_now_us() - et_b) < 1500) {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
        portENTER_CRITICAL(&s_mux);
        if (s_sp_bend == 0u) {
            /* never reported: skip its entry the stack's way, so that the ring goes on */
            const uint8_t i = sp_ring_idx(s_sp_bdummy);
            end_tmr_clear(4u);
            if (i != 0xFFu) {
                sp_skip_entry(i);
                b_rec++;
            }
            sp_regs(false);
        }
        s_sp_mode = 0u;
        portEXIT_CRITICAL(&s_mux);
        if (c->mode == 6u) {
            set_chan_1mhz(s_pool[4].ch_idx, SP_CH_B);
        }
        n++;
        a_end  += (s_sp_amask & 3u) ? 1u : 0u;
        a_skip += (s_sp_amask & 16u) ? 1u : 0u;
        b_end  += (s_sp_bmask & 1u) ? 1u : 0u;
        b_ab   += (s_sp_bmask & 2u) ? 1u : 0u;
        b_skip += (s_sp_bmask & 16u) ? 1u : 0u;
        b_none += (s_sp_bmask == 0u) ? 1u : 0u;
        if (s_sp_blead < lmin) {
            lmin = s_sp_blead;
        }
        if (s_sp_blead > lmax) {
            lmax = s_sp_blead;
        }
        if ((s_sp_bmask & 3u) && s_sp_bend != 0u) {
            bt_n++;
            bt_sum += s_sp_bend;
            bt_max = s_sp_bend > bt_max ? s_sp_bend : bt_max;
        } else if ((s_sp_bmask & 16u) && s_sp_bend != 0u) {
            st_n++;
            st_sum += s_sp_bend;
        }
    }
    printf("SP result %lu: n %lu | A over %lu, cancelled %lu | B pushed %ld..%ld us ahead, over %lu (aborted %lu) at avg "
           "%lu max %lu, skipped %lu (at avg %ld), nothing %lu, skipped by us %lu | err %lu bits %08lx | ring c%u n%u nb%u\n",
           (unsigned long)idx, (unsigned long)n, (unsigned long)a_end, (unsigned long)a_skip, (long)lmin, (long)lmax,
           (unsigned long)b_end, (unsigned long)b_ab, (unsigned long)(bt_n ? bt_sum / bt_n : 0u), (unsigned long)bt_max,
           (unsigned long)b_skip, (long)(st_n ? (int32_t)st_sum / (int32_t)st_n : 0), (unsigned long)b_none,
           (unsigned long)b_rec, (unsigned long)(s_err_count - err0),
           (unsigned long)s_err_or, sch_prog_env[256], sch_prog_env[257], sch_prog_env[258]);
}

static bool sp_timer(gptimer_handle_t *t, gptimer_alarm_cb_t cb)
{
    gptimer_config_t tc = {.clk_src = GPTIMER_CLK_SRC_DEFAULT, .direction = GPTIMER_COUNT_UP, .resolution_hz = 1000000u};
    gptimer_event_callbacks_t cbs = {.on_alarm = cb};
    return gptimer_new_timer(&tc, t) == ESP_OK && gptimer_register_event_callbacks(*t, &cbs, NULL) == ESP_OK &&
           gptimer_enable(*t) == ESP_OK && gptimer_start(*t) == ESP_OK;
}

void br_c3_sprobe_main(void)
{
    vTaskDelay(pdMS_TO_TICKS(1500));
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_BT);
    uint8_t bd[6];
    br_derive_c6_bdaddr(mac, 46u, bd);
    const uint32_t lap = (uint32_t)bd[0] | ((uint32_t)bd[1] << 8) | ((uint32_t)bd[2] << 16);
    const uint8_t  uap = bd[3];
    const uint64_t sw  = br_syncword_from_lap(lap);
    printf("SP P0: TIMGENCNTL %08lx | 080 %08lx 084 %08lx 088 %08lx 08c %08lx | 090 %08lx 094 %08lx 098 %08lx 09c %08lx | "
           "RWBLECNTL %08lx\n",
           (unsigned long)REG32(SP_TIMGENCNTL), (unsigned long)REG32(0x60031080u), (unsigned long)REG32(0x60031084u),
           (unsigned long)REG32(0x60031088u), (unsigned long)REG32(0x6003108cu), (unsigned long)REG32(0x60031090u),
           (unsigned long)REG32(0x60031094u), (unsigned long)REG32(0x60031098u), (unsigned long)REG32(0x6003109cu),
           (unsigned long)REG32(BLE_RWBLECNTL));
    printf("SP: address %02X:%02X:%02X:%02X:%02X:%02X (LAP %06lX UAP %02X), arbiter lead %lu us, rwip_priority", bd[5],
           bd[4], bd[3], bd[2], bd[1], bd[0], (unsigned long)lap, uap, (unsigned long)s_arb_min_lead_us);
    for (int i = 0; i < 16; i++) {
        printf(" %u", rwip_priority[i]);
    }
    printf("\n");
    s_sp_tg_def = REG32(SP_TIMGENCNTL);
    s_sp_pu_def = REG32(SP_PWRUP_1M);
    s_sp_buf2   = ((acl_tx_alloc_fn)r_ip_funcs_p[IP_SLOT_ACL_TX_ALLOC])(255u);
    if (!sp_timer(&s_sp_tmr, sp_tmr_cb) || s_sp_buf2 == 0u) {
        printf("SP: no timers or buffer\n");
        return;
    }
    uint32_t idx = 0u;
    const esp_reset_reason_t why = esp_reset_reason();
    if (s_sp_magic == 0x53503035u && why != ESP_RST_POWERON && why != ESP_RST_USB && why != ESP_RST_SW) {
        idx = s_sp_resume + 1u;
        printf("SP: reset (reason %d) in case %lu, going on with %lu\n", (int)why, (unsigned long)s_sp_resume,
               (unsigned long)idx);
    }
    s_sp_magic = 0x53503035u;
    s_in_selftest = true;
    s_use_arb     = true;
    s_sp_on       = true;
    REG32(BLE_RWBLECNTL) |= BLE_RWBLECNTL_WHIT_DSB;
    REG32(BLE_RFTESTCNTL) = 0u;
    for (uint32_t round = 0;; round++) {
        sp_case_t c;
        for (; sp_case(idx, &c); idx++) {
            s_sp_resume = idx;
            if (round == 0u || c.stage == 3u) {
                sp_run_case(idx, &c, sw, uap);
            }
        }
        printf("SP round %lu done\n", (unsigned long)round);
        idx = 0u;
    }
}
#endif
