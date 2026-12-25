/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Bluetooth Classic 79-Hop Selection Kernel (Core Spec v5.4 Vol 2 Part B §2.6).
 *
 * Covers Inquiry, Inquiry Scan, Inquiry Response, Page, Page Scan, Slave Page Response,
 * Master Page Response, Connection Basic (79-hop), and Adaptive Frequency Hopping (AFH).
 */
#pragma once

#include "softbr_features.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	BR_TRAIN_A = 0, /* k_offset = 24 */
	BR_TRAIN_B = 1, /* k_offset = 8 */
} br_train_t;

typedef struct {
	bool    enabled;
	uint8_t map[10];            /* 79 bits LSB-first: bit k = 1 if RF channel k (2402+k MHz) is used */
	uint8_t num_used;           /* N (20..79) */
	uint8_t bank[79];           /* Partitioned AFH register bank: [even used asc, odd used asc] */
	uint8_t last_master_ch;     /* For AFH same-channel Slave->Master response when remapped */
	bool    last_was_remapped;
} br_afh_state_t;

/* Extract 28-bit ULAP (UAP[3:0] << 24 | LAP[23:0]) used by the hop selection kernel. */
static inline uint32_t br_ulap(uint32_t lap, uint8_t uap)
{
	return (((uint32_t)uap & 0x0Fu) << 24) | (lap & 0x00FFFFFFu);
}

/* 5-bit Butterfly Permutation PERM5(z, p13_0) per Core Spec Vol 2 Part B §2.6.2.2 Table 2.3. */
uint8_t br_hop_perm5(uint8_t z5, uint16_t p14);

/* Core kernel evaluation given precomputed X(5b), Y1(1b), Y2(6b), A(5b), B(4b), C(5b), D(9b), E(7b), F(7b). */
uint8_t br_hop_kernel_79(uint8_t x, uint8_t y1, uint8_t y2,
		uint8_t a, uint8_t b, uint8_t c, uint16_t d, uint8_t e, uint8_t f);

/* Scan states (used by simulated speaker in br_ll/sim and test vectors). */
uint8_t br_hop_page_scan(uint32_t ulap, uint32_t clkn);
uint8_t br_hop_inquiry_scan(uint32_t giac_ulap, uint32_t clkn, uint8_t n_inq);

/* Master Inquiry / Page TX (clk_1 == 0) and RX frequency f'(k) (clk_1 == 1) + 5-bit X parameter. */
uint8_t br_hop_page_master_tx(uint32_t paged_ulap, uint32_t clke, br_train_t train, uint8_t *out_xp);
uint8_t br_hop_page_master_rx_from_xp(uint32_t paged_ulap, uint8_t xp_tx);

/* Direct indexed frequency f(m) and return frequency f'(m) for m = 0..15 within Train A or B around clke. */
uint8_t br_hop_train_chan_tx(uint32_t ulap, uint32_t clk_est, br_train_t train, uint8_t idx16, uint8_t *out_x);
uint8_t br_hop_train_chan_rx(uint32_t ulap, uint8_t x_tx);

/* Master Page Response (FHS TX at frozen clke_f + n_prm, and ID ACK RX). Also outputs 5-bit X_prm for FHS whitening. */
uint8_t br_hop_master_page_rsp_tx(uint32_t paged_ulap, uint32_t clke_frozen, uint8_t n_prm, uint8_t *out_xprm);
uint8_t br_hop_master_page_rsp_rx(uint32_t paged_ulap, uint32_t clke_frozen, uint8_t n_prm);

/* Slave Page Response / Inquiry Response (for unit tests and air simulator peripheral). */
uint8_t br_hop_slave_page_rsp(uint32_t slave_ulap, uint32_t clkn_frozen, uint8_t n_prs);
uint8_t br_hop_inquiry_rsp(uint32_t giac_ulap, uint32_t clkn_frozen, uint8_t n_ir, uint8_t *out_xir);

/* Active Connection 79-hop Basic channel for 28-bit Master clock `clk`. */
uint8_t br_hop_connection_79(uint32_t master_ulap, uint32_t clk);

/* Active Connection AFH state setup and channel calculation (Core Spec Vol 2 Part B §2.6.4). */
bool br_afh_init(br_afh_state_t *afh, const uint8_t chan_map[10]);
uint8_t br_hop_connection(uint32_t master_ulap, uint32_t clk, br_afh_state_t *afh);

/* Derive a board-unique Classic BD_ADDR from a 6-byte seed MAC. These modems take the byte that follows the first
 * byte after the 32 correlated bits as the packet's length, and LAP bit n is sync word bit 34 + n, so the LAP decides
 * how long a reception with this access code lasts:
 *  - correlating sync word bits 0..31 the length is LAP[13:6] == rxd_len_target (default 46: a full 1-slot packet);
 *  - correlating bits 8..39 (one byte on) it is LAP[21:14], BR_LONG_LEN_MIN..BR_LONG_LEN_MAX: a full 3-slot packet
 *    (202 and more with SOFTBR_WITH_SECURE_CONNECTIONS, for the 4 bytes of the MIC);
 *  - both 32-bit halves satisfy the BLE access address rules (br_access_addr_quality_ok).
 * The other 11 bits of the LAP, the UAP and the NAP tell devices apart; the LAP bits are a hash of the whole seed.
 * Local change 2026-12-16: the second length and the hash (the LAP came from the vendor half of the MAC before). */
void br_derive_c6_bdaddr(const uint8_t seed_mac[6], uint8_t rxd_len_target, uint8_t out_bdaddr[6]);

/* Length byte with the correlator on sync word bits 8..39. A DH3 has 196 bytes (rounded up) after it, a DM3 as well.
 * The reception ends 89 + 8 * length us after the packet's start, and the answer's TX item has to be released at
 * 1774 us (ESP32-C6), so a longer one leaves no time to look at the header. */
#define BR_LONG_LEN_MIN 196u
#define BR_LONG_LEN_MAX 203u
/* True when packets with this LAP's access code can be received up to 3 slots long that way. */
bool br_lap_takes_3slot(uint32_t lap);

/* Local change 2026-12-19: the access address can sit at any of the first 21 bit offsets k of a central's sync word
 * (sync word bits k..k+31; the ESP32-C3 locked on every one, docs/re/c3-slave-timing.md 10), and the length the modem
 * then takes is the byte at bits k+40..k+47. br_pick_offsets picks, for any central:
 *  - k_long, for windows for 3-slot packets: a length of at least BR_LONG_LEN_MIN. Bits 8..39 first when its length is
 *    up to BR_LONG_LEN_MAX (our own addresses, as before), then another offset in that range, then the shortest longer
 *    one (cut: the radio has to end the reception at the packet's real end);
 *  - k_short, for windows for 1-slot packets: a length of BR_SHORT_LEN_MIN to BR_SHORT_LEN_MAX, bits 0..31 first (our
 *    own addresses, as before), then another offset, then the shortest longer one (cut: the early look ends it), and
 *    with none of at least BR_SHORT_LEN_MIN the longest there is (short: a full DH1 does not fit).
 * Offsets whose 32 bits break the BLE access address rules are taken only when no other one fits. */
#define BR_OFFSET_MAX     20u
#define BR_SHORT_LEN_MIN  40u /* a DH1 or DM1 whole (BR_RX_LEN_1SLOT) */
#define BR_SHORT_LEN_MAX  50u /* ESP32-C6: the reception ends early enough for the answer's TX-ready bit */
#define BR_EV3_LEN_MIN    42u /* local change, voice: an EV3 whole (BR_RX_LEN_EV3); k_ev3 is k_short's pick for it */
typedef struct {
	bool    has_long;   /* 3-slot packets can be taken */
	uint8_t k_long, len_long;
	bool    cut_long;   /* len_long > BR_LONG_LEN_MAX */
	uint8_t k_short, len_short;
	bool    cut_short;  /* len_short > BR_SHORT_LEN_MAX */
	bool    short_ok;   /* len_short >= BR_SHORT_LEN_MIN */
	uint8_t k_ev3, len_ev3; /* local change, voice: as k_short, at least BR_EV3_LEN_MIN (else k_short) */
	bool    cut_ev3;    /* len_ev3 > BR_SHORT_LEN_MAX */
	bool    ev3_ok;     /* len_ev3 >= BR_EV3_LEN_MIN */
} br_offsets_t;
void br_pick_offsets(uint64_t sync_word, br_offsets_t *out);
/* ESP32-C3/S3 as the peripheral: whether its answers can have the access address on sync word bits 0..31, padded to the
 * length byte (bits 40..47): there is room for a 1-slot packet, and it ends inside the slot. Otherwise they start 60 us
 * earlier, with the sync word in the payload, and the central's packet has to be over so much sooner: a full one still is,
 * one with a MIC is not. */
static inline bool br_answers_direct(uint64_t sync_word)
{
#ifdef SOFTBR_C3_IN_PAYLOAD
	(void)sync_word;
	return false; /* bench: as with any other central, on a link with our own */
#else
	const uint8_t len0 = (uint8_t)(sync_word >> 40);
	return len0 >= BR_SHORT_LEN_MIN && len0 <= 66u;
#endif
}
/* Local change, Secure Connections: the same for packets with a MIC, 4 bytes longer */
void br_pick_offsets_mic(uint64_t sync_word, br_offsets_t *out);
/* Local change: what a reception's max_len says to a port (br_engine_int.h: 40 for a 1-slot packet, 42 for an EV3, 197 for a
 * 3-slot one, and with a MIC 46 and 203): whether the packets have a MIC, and whether 3-slot ones may come. */
static inline bool br_rx_len_mic(uint16_t max_len)
{
#if SOFTBR_WITH_SECURE_CONNECTIONS
	return max_len == 46u || max_len > 197u;
#else
	(void)max_len;
	return false;
#endif
}
static inline bool br_rx_len_long(uint16_t max_len)
{
	return max_len > 46u;
}
/* br_pick_offsets for such a reception */
static inline void br_pick_offsets_for(uint64_t sync_word, uint16_t max_len, br_offsets_t *out)
{
#if SOFTBR_WITH_SECURE_CONNECTIONS
	if (br_rx_len_mic(max_len)) {
		br_pick_offsets_mic(sync_word, out);
		return;
	}
#endif
	(void)max_len;
	br_pick_offsets(sync_word, out);
}
/* The length byte with the access address at offset k: sync word bits k+40..k+47, and for k > 16 the 4-bit trailer
 * that follows the sync word on the air (br_trailer4: 0101 after a 1 in bit 63, 1010 after a 0, first bit first). */
static inline uint8_t br_offset_len(uint64_t sync_word, uint8_t k)
{
	const uint32_t trailer = ((sync_word >> 63) != 0u) ? 0xAu : 0x5u; /* bits 64..67, the first in bit 0 */
	const uint32_t hi = (uint32_t)(sync_word >> 32);
	const uint64_t air = ((uint64_t)trailer << 32) | hi;              /* air bits 32..67 */
	return (uint8_t)(air >> (k + 8u));
}
/* Bytes received with the access address at offset k (q: from sync word bit k + 32 on, the modem's header byte first)
 * in the framing of bits 0..31: out[0] = sync word bits 32..39 and so on, byte by byte (two shifts a byte). Returns how
 * many bytes out has. k = 0 and 8 need no shifting (br_long_window_frame). */
uint16_t br_frame_from_offset(uint64_t sync_word, uint8_t k, const uint8_t *q, uint16_t qlen, uint8_t *out,
		uint16_t outmax);

/* Reception with the correlator on sync word bits 8..39, in the framing of bits 0..31 that the engine reads: the first
 * byte after those 32 bits is the engine's rx_len, its raw_payload starts with the length byte of this window, and its
 * rx_hdr is sw_32, sync word bits 32..39, which the correlator took. after: the bytes as received; raw_len: how many
 * of them from after[1] on. */
#define br_long_window_frame(ind, sw_32, after, len) do { \
	(ind)->rx_hdr      = (sw_32);                        \
	(ind)->rx_len      = (after)[0];                     \
	(ind)->raw_payload = &(after)[1];                    \
	(ind)->raw_len     = (len);                          \
} while (0)

#ifdef __cplusplus
}
#endif
