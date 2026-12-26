/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "br_engine.h"

typedef struct {
    uint32_t tx_pushed;
    uint32_t rx_pushed;
    uint32_t tx_eof;
    uint32_t tx_irq;
    uint32_t tx_skip;
    uint32_t rx_eof;
    uint32_t rx_irq;
    uint32_t rx_skip;
    uint32_t rx_descs_seen;
    uint32_t rx_sync_hits;
    uint32_t rx_sync_even;
    uint32_t rx_sync_odd;
    uint32_t rx_crc_err;
    uint32_t push_late;
    uint32_t aborts_forced;
    uint32_t pairs_reaped;  /* pairs given up because an item never reported back */
    uint32_t tx_rx_discarded; /* packets the format-2 TX item's own receive phase caught (thrown away) */
    uint32_t arb_started;   /* arbiter mode: start callbacks (ET entry pushed) */
    uint32_t arb_cancelled; /* arbiter mode: items the arbiter cancelled */
    uint32_t arb_refused;   /* arbiter mode: inserts refused */
    uint32_t pairs_direct;  /* pairs straight into the ROM ring: too close for the arbiter */
    uint32_t pairs_crowded; /* such pairs refused: something else of ours was queued or on the air */
    uint32_t arb_stale_removed; /* arbiter mode: elements still in the list when their item was queued again */
    uint32_t pool_full;     /* schedule refused because no free pool slot was available */
    uint32_t ring_unstuck;  /* entries taken out of the ROM ring that never started (interrupts were off too long) */
    uint32_t ring_left;     /* schedule refused because an entry of before a cancel still waited in the ROM ring */
    uint32_t pool_max_in_flight; /* high-water mark of concurrent active slots in the pool */
    uint32_t rx_long;       /* RX windows for 3-slot packets (access address on sync word bits 8..39) */
    uint32_t rx_long_sync;  /* of them, with a packet */
    uint32_t rx_long_len_err; /* of those, with the modem's length error bit (RXSTAT bit 2) */
    /* after the slot boundary asked for, us; [0] ordinary windows, [1] those for 3-slot packets */
    uint32_t rx_t_n[2], rx_t_irq_sum[2], rx_t_irq_max[2]; /* packets, and when they were in */
    uint32_t rx_t_end_sum[2], rx_t_end_max[2];            /* when their item was over */
    uint32_t turn_n, turn_sum, turn_max; /* from a packet's interrupt to the next pair handed to the radio */
    uint32_t rx_t_empty_n[2], rx_t_empty_sum[2], rx_t_empty_max[2]; /* windows without a packet: when they were over */
} br_c3_stats_t;

int  br_c3_radio_init(void);
void br_c3_radio_dump_hw(void);
void br_c3_radio_self_test(void);
/* The ROM's DTM transmitter as the reference (CS, RFTESTCNTL it programs), then our TX with one change at a time. */
void br_c3_radio_tx_diag(void);
/* the ROM's LE Transmitter Test (HCI) on BLE channel ble_chan (2402 + 2 * ble_chan MHz), for ms, printing what it set */
void br_c3_radio_dtm_tx(uint8_t ble_chan, uint8_t len, uint8_t pattern, uint32_t ms);
/* RX items at priority 0 instead of 20 (TX items are always format 2 at priority 0). */
void br_c3_radio_set_rx_prio0(bool prio0);
/* How far ahead items are queued (the engine's sched_lead_us), and hus forced to 0 (diagnosis only). */
void br_c3_radio_set_lead(uint32_t lead_us, bool hus_zero);
/* Queue items through the controller's arbiter (sch_arb_insert, start callback pushes the ET entry), as DTM does. */
void br_c3_radio_set_arbiter(bool on);
/* Set/get the number of concurrent TX/RX pairs in the pool (1..4; 1 falls back to single-pair mode). */
void    br_c3_radio_set_pool_pairs(uint8_t pairs);
uint8_t br_c3_radio_get_pool_pairs(void);
/* Arbiter items in stages (RX only, TX only, TX + RX), 20 each, to find what makes the baseband fail. */
void br_c3_radio_arb_selftest(void);
/* over-the-air check: TX-only items (16 x 0xAA) on 2402 + chan_1mhz MHz, about one every 3 ms, for ms milliseconds */
void br_c3_radio_beacon(uint8_t chan_1mhz, uint32_t ms);
/* the same with RFTESTCNTL set to rftest (payload checks: header 0x00, length 16, a fixed 16-byte pattern) */
void br_c3_radio_beacon_rftest(uint8_t chan_1mhz, uint32_t ms, uint32_t rftest);
/* the same with the PDU header byte set (the test formats take their payload type from its low bits) */
void br_c3_radio_beacon_hdr(uint8_t chan_1mhz, uint32_t ms, uint8_t hdr);
/* the same with the TX item's CS format set (28 test TX, 2 master connection, 3 slave connection) */
void br_c3_radio_beacon_fmt(uint8_t chan_1mhz, uint32_t ms, uint8_t fmt, uint8_t hdr);
/* CPU address of an EM byte offset (the controller's em_addr), and the beacon's TX buffer offset (diagnosis) */
void    *br_c3_radio_em_addr(uint16_t off);
uint16_t br_c3_radio_tx_buf_em(void);
/* over-the-air RX check: listen on 2402 + chan_1mhz MHz for access address aa; returns packets received */
uint32_t br_c3_radio_listen(uint8_t chan_1mhz, uint32_t aa, uint32_t ms, int8_t *rssi);
/* Lead the arbiter needs (rwip_prog_delay half-slots + 500 us + our margin), and the baseband errors counted. */
uint32_t br_c3_radio_min_lead_us(void);
void br_c3_radio_errors(uint32_t *count, uint32_t *or_bits, bool reset);
/* items ended by the end timer (test formats run until aborted) */
uint32_t br_c3_radio_end_aborts(void);
/* aborts repeated because the item was still on air after the first (an item that started late) */
uint32_t br_c3_radio_end_reaborts(void);
/* SOFTBR_RW_PROG_TRACE: prints the last schedule events, the ROM ring and every ET status (no-op otherwise) */
void br_c3_radio_dump_prog(void);

/* Attach/detach br_engine for live Soft-BR operation and poll completions from task context. */
void br_c3_radio_attach(br_engine_t *eng, void (*hci_to_host)(void *ctx, const uint8_t *h4, uint16_t len), void *hci_ctx);
void br_c3_radio_fill_ops(br_platform_ops_t *ops);
void br_c3_radio_poll(uint32_t wait_ms);
void br_c3_radio_get_stats(br_c3_stats_t *out);
void br_c3_radio_reset_stats(void);
/* The peripheral role's answers as text (schedule_rx_reply), for a log. */
size_t br_c3_radio_reply_text(char *out, size_t size);
/* The times of the receive windows as text (br_c3_stats_t rx_t_*), for a log. */
size_t br_c3_radio_text(char *out, size_t size);
