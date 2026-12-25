/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AES-CCM as BR/EDR uses it on a link with Secure Connections (Core Spec Vol 2 Part H section 9): a 4-byte MIC, a 2-byte
 * length, and a first block of associated data without the length that RFC 3610 puts in front of it. Self-contained, so
 * that the engine does not wait for the chip's AES unit, which the application's TLS may hold.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BR_CCM_MIC   4u
#define BR_CCM_NONCE 13u

typedef struct {
	uint32_t rk[44];
} br_aes_t;

/* Keys, blocks and MICs with the most significant octet first; the iv (Table 9.2) with the least significant first. */
void br_aes_key(br_aes_t *a, const uint8_t key[16]);
void br_aes_block(const br_aes_t *a, const uint8_t in[16], uint8_t out[16]);

/* Table 9.1, payload counter format: count is of the encrypted payloads this side sent and the other acknowledged. */
void br_ccm_nonce_acl(uint8_t nonce[BR_CCM_NONCE], uint64_t count, bool empty_continuation, bool from_peripheral,
		const uint8_t iv[8]);
/* Table 9.1, clock format: clk is the central's in the packet's first slot, days how often it has come round. */
void br_ccm_nonce_esco(uint8_t nonce[BR_CCM_NONCE], uint32_t clk, uint16_t days, const uint8_t iv[8]);

/* The n bytes of a payload body in place, and its MIC, which stands behind them. hdr: LT_ADDR | TYPE << 3. open: false when
 * the MIC is not right; the body is not to be used then. */
void br_ccm_seal(const br_aes_t *a, const uint8_t nonce[BR_CCM_NONCE], uint8_t hdr, uint8_t llid, uint8_t *body, uint16_t n);
bool br_ccm_open(const br_aes_t *a, const uint8_t nonce[BR_CCM_NONCE], uint8_t hdr, uint8_t llid, uint8_t *body, uint16_t n);
/* An eSCO payload has no MIC: n bytes of keystream for it. */
void br_ccm_stream(const br_aes_t *a, const uint8_t nonce[BR_CCM_NONCE], uint8_t *ks, uint16_t n);

#ifdef __cplusplus
}
#endif
