/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The peripheral's answer is due 625 us after the start of the central's slot, about 250 us after the end of a full
 * packet. These two functions are what has to happen in between, short enough for the radio interrupt: decode the
 * packet (header, HEC, payload, CRC) and put the header of the answer, whose ARQN bit depends on it, into a packet
 * built beforehand. Everything that depends on the slot only (whitening, E0 keystream) is worked out before the slot
 * by br_fast_rx_prepare. They give the same result as br_air_extract_rx at bit slip 0 and br_air_build_packet_tx
 * (test_fast_paths.c).
 */
#pragma once

#include "br_platform.h"
#include "br_proto.h"
#include "softbr_memory.h" /* BR_HOT_IN_IRAM */

#ifdef __cplusplus
extern "C" {
#endif

/* Code and tables used from the radio interrupt, which runs while the flash cache is off. */
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define BR_ISR_CODE  IRAM_ATTR
#define BR_ISR_TABLE DRAM_ATTR
#else
#define BR_ISR_CODE
#define BR_ISR_TABLE
#endif

/* The central's code between the end of an answer and the next packet, some 5 KB. The baseband takes that packet 230 us
 * before its slot, and an ESP32-C3 in a program that uses its 16 KB flash cache for other things finds none of this there:
 * one line of 32 bytes takes 1 to 2 us from flash. With it in RAM most packets go out two slots earlier
 * (docs/optimisations.md 70). It runs in a task only: BR_ISR_CODE is what the interrupts need. */
#if BR_HOT_IN_IRAM && defined(ESP_PLATFORM)
#define BR_HOT IRAM_ATTR
#else
#define BR_HOT
#endif

/* br_pkt_has_crc and br_pkt_slot_count for the interrupt: the originals are ordinary code in flash, and the first
 * bond written to flash during a connection ended in a cache error (C6, 2026-12-16). */
static inline __attribute__((always_inline)) bool br_fast_has_crc(uint8_t type)
{
	const uint32_t with = (1u << BR_PKT_FHS) | (1u << BR_PKT_DM1) | (1u << BR_PKT_DH1) | (1u << BR_PKT_DM3) |
	                      (1u << BR_PKT_DH3) | (1u << BR_PKT_DM5) | (1u << BR_PKT_DH5);
	return ((with >> (type & 0xFu)) & 1u) != 0u;
}

static inline __attribute__((always_inline)) uint8_t br_fast_slot_count(uint8_t type)
{
	return (type == BR_PKT_DM3 || type == BR_PKT_DH3) ? 3u : ((type == BR_PKT_DM5 || type == BR_PKT_DH5) ? 5u : 1u);
}

/* Payload header (2) + longest DH3 payload (183) + CRC (2), rounded up. */
#define BR_FAST_BODY_MAX 192u

typedef struct {
	uint32_t sw_hi;                   /* bits 32..63 of the sync word */
	uint32_t hdr_white;               /* the 18 whitening bits over header and HEC */
	uint16_t crc_init;
	uint8_t  uap;
	uint8_t  mask_len;                /* payload bytes mask[] covers: a longer packet counts as cut off */
	uint8_t  sync_len;                /* local change, voice: a type 7 packet is a voice packet of this many bytes */
	bool     sync_crc;                /* (EV3: with a CRC), 0: such a packet's payload is not taken */
	bool     mic;                     /* local change, Secure Connections: ACL payloads have a MIC before the CRC */
	uint8_t  mask[BR_FAST_BODY_MAX];  /* whitening xor keystream over payload and CRC */
} br_fast_rx_t;

typedef struct {
	bool         sync_ok;   /* upper half of the sync word seen (at most 3 wrong bits): an ID packet at least */
	bool         hec_ok;
	bool         crc_ok;    /* true for packets without a CRC */
	bool         cut_off;   /* the header asks for more bytes than were received */
	br_pkt_hdr_t hdr;
	uint16_t     body_len;  /* payload header + payload (+ MIC), without the CRC */
} br_fast_res_t;

/* ks: the E0 keystream of the slot from the first payload bit on, or NULL for a packet that is not encrypted. */
void br_fast_rx_prepare(br_fast_rx_t *ctx, uint64_t sw_air, uint8_t uap, uint8_t whiten_seed7, const uint8_t *ks,
		uint16_t payload_bytes);
/* Local change, voice: after br_fast_rx_prepare, take type 7 as an HV3 (with_crc false) or EV3 of len bytes. */
void br_fast_rx_set_sync(br_fast_rx_t *ctx, uint8_t len, bool with_crc);
/* body: BR_FAST_BODY_MAX bytes (or at least the payload_bytes given to br_fast_rx_prepare). */
/* Sync word, header and HEC only; false: not a packet of ours or not enough bytes yet. */
bool br_fast_rx_header(const br_fast_rx_t *ctx, const br_radio_rx_ind_t *ind, br_fast_res_t *out);
void br_fast_rx_decode(const br_fast_rx_t *ctx, const br_radio_rx_ind_t *ind, br_fast_res_t *out, uint8_t *body);

/* The 18 whitening bits of a header in a slot with this seed. */
uint32_t br_fast_header_white(uint8_t whiten_seed7);
/* Overwrites the header of a packet made by br_air_build_packet_tx; returns the first changed payload byte, BR_FAST_HDR_BYTES
 * bytes from there may have changed. */
#define BR_FAST_HDR_BYTES 8u
uint8_t br_fast_tx_set_header(br_radio_tx_req_t *tx, uint32_t hdr_white, uint8_t uap, const br_pkt_hdr_t *hdr);

#ifdef __cplusplus
}
#endif
