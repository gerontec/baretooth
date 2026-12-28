/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Which of the 79 RF channels a packet goes on (Core Spec Vol 2 Part B 2.6), and what of a sync word the radios of these
 * chips can lock on to: the device addresses made for them, and the bits to correlate for a packet of a foreign central.
 *
 * Channel k is 2402 + k MHz. An address goes in as `ulap`, the 28 bits of it that the selection uses (br_ulap): the
 * paged device's in a page, GIAC's in a search, the central's on a link. Clocks count half slots.
 */
#pragma once

#include "softbr_features.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The LAP and the lower half of the UAP */
static inline uint32_t br_ulap(uint32_t lap, uint8_t uap)
{
	return (lap & 0xFFFFFFu) | ((uint32_t)(uap & 0xFu) << 24);
}

/* ---- Search and page: the side that calls ----
 *
 * The other side listens on one of 32 channels, which moves on every 1.28 s. A train has 16 of them: A those around where
 * its clock should be, B the others. X, 0 to 31, is a channel's place in that sequence; it also whitens the FHS that is
 * sent there (br_whiten_seed_x). */
typedef enum {
	BR_TRAIN_A = 0,
	BR_TRAIN_B = 1,
} br_train_t;

/* The channel of an ID packet: number idx16 (0 to 15) of a train, clk_est being the other side's clock as far as we know it.
 * And the channel on which the answer to an ID with that X comes. */
uint8_t br_hop_train_chan_tx(uint32_t ulap, uint32_t clk_est, br_train_t train, uint8_t idx16, uint8_t *out_x);
uint8_t br_hop_train_chan_rx(uint32_t ulap, uint8_t x);

/* After the paged device's answer to the ID with X = x_frozen: the channel of our n-th FHS (from 1) with its X, and
 * of the answer to that. */
uint8_t br_hop_master_page_rsp_tx(uint32_t ulap, uint32_t x_frozen, uint8_t n, uint8_t *out_x);
uint8_t br_hop_master_page_rsp_rx(uint32_t ulap, uint32_t x_frozen, uint8_t n);

/* ---- Search and page: the side that listens ---- */

/* The channel to listen on; n moves an inquiry scan on after each answer. */
uint8_t br_hop_page_scan(uint32_t ulap, uint32_t clkn);
uint8_t br_hop_inquiry_scan(uint32_t giac_ulap, uint32_t clkn, uint8_t n);
/* The page response: clkn_frozen is our clock when the ID came, its bit 1 whether this slot is one of ours to send in (1)
 * or to listen in (0); n counts the slot pairs since. */
uint8_t br_hop_slave_page_rsp(uint32_t ulap, uint32_t clkn_frozen, uint8_t n);
/* The FHS that answers an ID of a search, with its X */
uint8_t br_hop_inquiry_rsp(uint32_t giac_ulap, uint32_t clkn_frozen, uint8_t n, uint8_t *out_x);

/* ---- On a link ---- */

/* All 79 channels, clk the central's clock */
uint8_t br_hop_connection_79(uint32_t ulap, uint32_t clk);

/* The channels of a hop map (AFH): LMP_set_AFH's 79 bits, bit k for channel k. */
typedef struct {
	bool    enabled;
	uint8_t map[10];
	uint8_t num_used;
	uint8_t bank[79]; /* the used ones, even channels first */
} br_afh_state_t;
/* false, and no map: fewer than the 20 channels the specification asks for */
bool br_afh_init(br_afh_state_t *afh, const uint8_t chan_map[10]);
/* With a map the peripheral answers on the channel of the central's packet. Without one (NULL or not enabled) as
 * br_hop_connection_79. */
uint8_t br_hop_connection(uint32_t ulap, uint32_t clk, const br_afh_state_t *afh);

/* ---- Addresses and access codes the radios can receive ---- */

/* A device address for this board, made from its MAC. These modems take the byte that follows the first
 * byte after the 32 correlated bits as the packet's length, and LAP bit n is sync word bit 34 + n, so the LAP decides
 * how long a reception with this access code lasts:
 *  - correlating sync word bits 0..31 the length is LAP[13:6] == rxd_len_target (default 46: a full 1-slot packet);
 *  - correlating bits 8..39 (one byte on) it is LAP[21:14], BR_LONG_LEN_MIN..BR_LONG_LEN_MAX: a full 3-slot packet
 *    (202 and more with SOFTBR_WITH_SECURE_CONNECTIONS, for the 4 bytes of the MIC);
 *  - both 32-bit halves satisfy the BLE access address rules (br_access_addr_quality_ok).
 * The other 11 bits of the LAP, the UAP and the NAP tell devices apart; the LAP bits are a hash of the whole MAC. */
void br_derive_c6_bdaddr(const uint8_t seed_mac[6], uint8_t rxd_len_target, uint8_t out_bdaddr[6]);

/* Length byte with the correlator on sync word bits 8..39. A DH3 has 196 bytes (rounded up) after it, a DM3 as well.
 * The reception ends 89 + 8 * length us after the packet's start, and the answer's TX item has to be released at
 * 1774 us (ESP32-C6), so a longer one leaves no time to look at the header. */
#define BR_LONG_LEN_MIN 196u
#define BR_LONG_LEN_MAX 203u
/* True when packets with this LAP's access code can be received up to 3 slots long that way. */
bool br_lap_takes_3slot(uint32_t lap);

/* The access address can sit at any of the first 21 bit offsets k of a central's sync word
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
#define BR_EV3_LEN_MIN    42u /* an EV3 whole (BR_RX_LEN_EV3); k_ev3 is k_short's pick for it */
typedef struct {
	bool    has_long;   /* 3-slot packets can be taken */
	uint8_t k_long, len_long;
	bool    cut_long;   /* len_long > BR_LONG_LEN_MAX */
	uint8_t k_short, len_short;
	bool    cut_short;  /* len_short > BR_SHORT_LEN_MAX */
	bool    short_ok;   /* len_short >= BR_SHORT_LEN_MIN */
	uint8_t k_ev3, len_ev3; /* as k_short, at least BR_EV3_LEN_MIN (else k_short) */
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
/* The same for packets with a MIC (Secure Connections), 4 bytes longer */
void br_pick_offsets_mic(uint64_t sync_word, br_offsets_t *out);
/* What a reception's max_len says to a port (br_engine_int.h: 40 for a 1-slot packet, 42 for an EV3, 197 for a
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
