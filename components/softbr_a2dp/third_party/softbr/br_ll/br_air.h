/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Packets of Bluetooth Classic as the radios of these chips send and receive them.
 *
 * On the air a packet is (Core Spec Vol 2 Part B 6): a preamble of 4 bits, the 64 bits of the sync word, a trailer of 4,
 * the packet header three times (54 bits), the payload. The radios know BLE packets: a preamble byte, an access address
 * of 32 bits, a header byte, a length byte, so many bytes, a CRC of 24 bits. A BLE packet with its own whitening switched
 * off can carry the other kind in two ways:
 *  - in the payload (BR_TX_MODE_IN_PAYLOAD): what comes before it is alternating bits, which receivers take as a longer
 *    preamble. The length byte is what it has to be; the packet starts 60 us earlier than its slot.
 *  - direct (BR_TX_MODE_DIRECT_AA): the access address is the first half of the sync word, header and length byte are the
 *    next 16 bits. The length byte then has to be right by chance, so it is used where it is.
 * A reception has its access address on bits 0 to 31 of the sync word and starts with bit 32: the header byte and the
 * length byte (br_radio_rx_ind_t rx_hdr and rx_len), then raw_payload.
 *
 * A sync word is a number with the bit that is sent first in bit 0.
 */
#pragma once

#include "br_bits.h" /* br_whiten_seed_clk, br_whiten_seed_x */
#include "br_platform.h"
#include "br_proto.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Access codes ---- */

/* The sync word of an address (Core Spec Vol 2 Part B 6.3.3), and the four bits before and after it */
uint64_t br_syncword_from_lap(uint32_t lap);
uint8_t br_preamble4(uint64_t sync_word);
uint8_t br_trailer4(uint64_t sync_word);
/* Whether a radio finds these 32 bits reliably as an access address: the rules of the BLE specification (Core Spec Vol 6
 * Part B 2.1.2) and a few bit changes to spare on both sides. */
bool br_access_addr_quality_ok(uint32_t aa);

/* ---- Checks and codes ----
 *
 * br_bits.h has them in line; these are for programs that are not in a hurry. */
uint8_t br_hec_compute(uint16_t hdr10, uint8_t uap);
uint16_t br_crc16_compute(const uint8_t *data, size_t len, uint8_t uap);
uint16_t br_fec23_encode_block10(uint16_t info10);

/* The CRC that the radio puts after each packet (BLE's: x^24 + x^10 + x^9 + x^6 + x^4 + x^3 + x + 1): the register after
 * header, length and payload, if it starts from preset. It is sent with bit 23 first. And the preset with which it ends
 * as wanted. */
uint32_t br_air_ble_crc24(uint32_t preset, const uint8_t *pdu, size_t len);
uint32_t br_air_ble_crc24_preset(uint32_t wanted, const uint8_t *pdu, size_t len);

/* ---- Making packets ----
 *
 * chan_1mhz, anchor_us: channel and slot for the radio. */

/* An ID packet: the access code alone. ends_with_sync: nothing comes after the sync word, as it has to be: the last 24
 * bits of it are the radio's CRC, whose start is chosen for that. Without it that CRC follows, 24 bits; a device in
 * inquiry scan does not mind, one in page scan does not answer (hardware runs 8 to 12, 2026-11-10). mode does not
 * matter: an ID packet always goes in the payload. */
void br_air_build_id_tx(uint64_t sync_word, uint8_t chan_1mhz, uint32_t anchor_us,
		br_tx_mode_t mode, bool ends_with_sync, br_radio_tx_req_t *out_tx);

/* The payload, CRC included, XORed with the key stream (both ways): called with its first len bytes */
typedef void (*br_payload_cipher_fn)(void *cipher_ctx, uint8_t *payload_and_crc, size_t len);

/* Any other packet. body: payload header, data and MIC of an ACL packet, or the 18 bytes of an FHS; types without a CRC
 * have none. cipher_fn may be NULL. False, and *out_tx as it was: more than the radio can send. */
bool br_air_build_packet_tx(uint64_t sync_word, uint8_t uap, uint8_t whiten_seed7,
		const br_pkt_hdr_t *hdr, const uint8_t *body, uint16_t body_len,
		br_payload_cipher_fn cipher_fn, void *cipher_ctx,
		uint8_t chan_1mhz, uint32_t anchor_us, br_tx_mode_t mode,
		br_radio_tx_req_t *out_tx);

/* In a voice slot: type 7 with len bytes and nothing around them, as an EV3 (with_crc) or HV3. A NULL or POLL goes out
 * without payload. */
bool br_air_build_sync_tx(uint64_t sync_word, uint8_t uap, uint8_t whiten_seed7,
		const br_pkt_hdr_t *hdr, const uint8_t *payload, uint8_t len, bool with_crc,
		br_payload_cipher_fn cipher_fn, void *cipher_ctx,
		uint8_t chan_1mhz, uint32_t anchor_us, br_tx_mode_t mode,
		br_radio_tx_req_t *out_tx);

/* ---- Taking packets apart ---- */

typedef struct {
	bool         sync_ok;          /* the rest of the sync word fits: at most 3 wrong bits */
	bool         is_id_pkt;        /* and no header came that is right: an ID packet, or one that is lost */
	bool         hec_ok;           /* hdr is right */
	bool         crc_ok;           /* body is right, or the type has none */
	int8_t       bit_slip;         /* the packet came this many bits late in the reception, -3 to 3 */
	uint8_t      fec13_flips;      /* corrected bits in the header: up to 12 of 54 */
	uint16_t     fec23_fixes;      /* and in the payload */
	uint8_t      whiten_seed_used;
	br_pkt_hdr_t hdr;
	uint16_t     body_len;         /* 0 unless crc_ok */
	uint8_t      body[256];        /* as in br_air_build_packet_tx, without the CRC */
} br_rx_decoded_t;

/* True: something for this sync word came (sync_ok). whiten_seed7: of the slot. search_fhs_seeds: if the header is not
 * right with that, look for an FHS packet with any other whitening (an answer to a search whose X is not known). */
bool br_air_extract_rx(uint64_t sync_word, uint8_t uap, uint8_t whiten_seed7,
		bool search_fhs_seeds, br_payload_cipher_fn decipher_fn, void *cipher_ctx,
		const br_radio_rx_ind_t *rx_ind, br_rx_decoded_t *out);

/* On a link encrypted with AES-CCM (Secure Connections): body is still encrypted and ends with the MIC (br_ccm_open). */
bool br_air_extract_rx_mic(uint64_t sync_word, uint8_t uap, uint8_t whiten_seed7,
		const br_radio_rx_ind_t *rx_ind, br_rx_decoded_t *out);

/* In a voice slot: type 7 is a voice packet of len bytes (1 to 30), an EV3 (with_crc) or an HV3, whose crc_ok says that
 * all of it came. Other types as in br_air_extract_rx. */
bool br_air_extract_sync(uint64_t sync_word, uint8_t uap, uint8_t whiten_seed7,
		br_payload_cipher_fn decipher_fn, void *cipher_ctx, const br_radio_rx_ind_t *rx_ind,
		uint8_t len, bool with_crc, br_rx_decoded_t *out);

/* ---- For simulators and tests ---- */

/* The bits that a request puts on the air, from the preamble byte on and without the CRC, eight to a byte, the first in
 * bit 0. Returns the bytes used; 0: max_bytes is too small. */
size_t br_air_tx_to_bitstream(const br_radio_tx_req_t *tx, uint8_t *out_air_bytes, size_t max_bytes, size_t *out_bits);
/* What the radio reports of those bits when it listens for a sync word. id_only: it ends after 4 bytes. bit_slip: it
 * starts to read this many bits early. raw_payload_out: 255 bytes. False: the first half of the sync word did not come. */
bool br_air_bitstream_to_c6_rx(const uint8_t *air_bytes, size_t air_bits, uint64_t sync_word,
		bool id_only, int8_t bit_slip,
		uint8_t *rx_hdr_out, uint8_t *rx_len_out, uint8_t *raw_payload_out, uint16_t *raw_len_out);

#ifdef __cplusplus
}
#endif
