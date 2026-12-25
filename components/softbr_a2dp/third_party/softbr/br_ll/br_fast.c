/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Interrupt-time decoding and answering for the peripheral role. See br_fast.h.
 */
#include "br_fast.h"
#include "br_air.h"
#include <string.h>

/* Four steps of the CRC register in transmission order (g(D) = D^16 + D^12 + D^5 + 1, LSB first: 0x8408). */
static const uint16_t BR_ISR_TABLE s_crc_nibble[16] = {
	0x0000u, 0x1081u, 0x2102u, 0x3183u, 0x4204u, 0x5285u, 0x6306u, 0x7387u,
	0x8408u, 0x9489u, 0xA50Au, 0xB58Bu, 0xC60Cu, 0xD68Du, 0xE70Eu, 0xF78Fu,
};

/* (15,10) code: the 5 parity bits of information bits 0..4 and 5..9, and for a syndrome which information bit to
 * turn (0 where the error is in the parity bits or cannot be corrected). Made by br_fec23_encode_block10; checked
 * against it in test_fast_paths.c. */
static const uint8_t BR_ISR_TABLE s_fec_lo[32] = {
	0x00u, 0x0Bu, 0x16u, 0x1Du, 0x07u, 0x0Cu, 0x11u, 0x1Au, 0x0Eu, 0x05u, 0x18u, 0x13u, 0x09u, 0x02u, 0x1Fu, 0x14u,
	0x1Cu, 0x17u, 0x0Au, 0x01u, 0x1Bu, 0x10u, 0x0Du, 0x06u, 0x12u, 0x19u, 0x04u, 0x0Fu, 0x15u, 0x1Eu, 0x03u, 0x08u,
};
static const uint8_t BR_ISR_TABLE s_fec_hi[32] = {
	0x00u, 0x13u, 0x0Du, 0x1Eu, 0x1Au, 0x09u, 0x17u, 0x04u, 0x1Fu, 0x0Cu, 0x12u, 0x01u, 0x05u, 0x16u, 0x08u, 0x1Bu,
	0x15u, 0x06u, 0x18u, 0x0Bu, 0x0Fu, 0x1Cu, 0x02u, 0x11u, 0x0Au, 0x19u, 0x07u, 0x14u, 0x10u, 0x03u, 0x1Du, 0x0Eu,
};
static const uint16_t BR_ISR_TABLE s_fec_fix[32] = {
	0x000u, 0x000u, 0x000u, 0x000u, 0x000u, 0x000u, 0x000u, 0x004u,
	0x000u, 0x000u, 0x000u, 0x001u, 0x000u, 0x040u, 0x008u, 0x000u,
	0x000u, 0x000u, 0x000u, 0x020u, 0x000u, 0x200u, 0x002u, 0x000u,
	0x000u, 0x000u, 0x080u, 0x000u, 0x010u, 0x000u, 0x000u, 0x100u,
};

/* br_hec_compute in transmission order: the register mirrored, so that the result needs no bit reversal. */
static inline uint8_t BR_ISR_CODE fast_hec(uint32_t hdr10, uint8_t uap_rev)
{
	uint32_t r = uap_rev;
	for (uint8_t i = 0; i < 10u; i++) {
		const uint32_t fb = (r ^ (hdr10 >> i)) & 1u;
		r >>= 1;
		if (fb) {
			r ^= 0xE5u; /* 0xA7 mirrored */
		}
	}
	return (uint8_t)r;
}

static inline uint8_t BR_ISR_CODE fast_rev8(uint8_t v)
{
	uint32_t x = v;
	x = ((x & 0xF0u) >> 4) | ((x & 0x0Fu) << 4);
	x = ((x & 0xCCu) >> 2) | ((x & 0x33u) << 2);
	x = ((x & 0xAAu) >> 1) | ((x & 0x55u) << 1);
	return (uint8_t)x;
}

static inline uint16_t BR_ISR_CODE fast_crc_byte(uint16_t crc, uint8_t b)
{
	uint32_t c = (uint32_t)crc ^ b;
	c = (c >> 4) ^ s_crc_nibble[c & 0xFu];
	c = (c >> 4) ^ s_crc_nibble[c & 0xFu];
	return (uint16_t)c;
}

/* Majority over 9 groups of 3 bits. */
static inline uint32_t BR_ISR_CODE fast_fec13_9(uint32_t v27)
{
	const uint32_t maj = (v27 & (v27 >> 1)) | (v27 & (v27 >> 2)) | ((v27 >> 1) & (v27 >> 2));
	uint32_t out = 0;
	for (uint8_t i = 0; i < 9u; i++) {
		out |= ((maj >> (3u * i)) & 1u) << i;
	}
	return out;
}

uint32_t br_fast_header_white(uint8_t whiten_seed7)
{
	uint8_t s = (uint8_t)(whiten_seed7 & 0x7Fu);
	uint32_t w = 0;
	for (uint8_t i = 0; i < 18u; i++) {
		w |= (uint32_t)br_whiten_step_bit(&s) << i;
	}
	return w;
}

void br_fast_rx_prepare(br_fast_rx_t *ctx, uint64_t sw_air, uint8_t uap, uint8_t whiten_seed7, const uint8_t *ks,
		uint16_t payload_bytes)
{
	uint8_t s = (uint8_t)(whiten_seed7 & 0x7Fu);
	uint32_t w = 0;
	for (uint8_t i = 0; i < 18u; i++) {
		w |= (uint32_t)br_whiten_step_bit(&s) << i;
	}
	if (payload_bytes > BR_FAST_BODY_MAX) {
		payload_bytes = BR_FAST_BODY_MAX;
	}
	ctx->sw_hi     = (uint32_t)(sw_air >> 32);
	ctx->hdr_white = w;
	ctx->uap       = uap;
	ctx->crc_init  = (uint16_t)((uint16_t)fast_rev8(uap) << 8);
	ctx->mask_len  = (uint8_t)payload_bytes;
	ctx->sync_len  = 0u;
	ctx->sync_crc  = false;
	ctx->mic       = false;
	memset(ctx->mask, 0, payload_bytes);
	if (ks != NULL) {
		memcpy(ctx->mask, ks, payload_bytes);
	}
	br_whiten_bytes(&s, ctx->mask, payload_bytes);
}

/* Payload bits start at bit 90 after the correlated half of the sync word: bit 2 of raw_payload[9]. */
#define PAY_BYTE  9u
#define PAY_SHIFT 2u

static inline uint32_t BR_ISR_CODE raw_bits(const uint8_t *p, uint16_t raw_len, uint32_t bit, uint8_t nbits)
{
	const uint32_t i = bit >> 3; /* bytes past raw_len read as 0: never past the end of the buffer */
	const uint32_t v = (uint32_t)p[i] | ((i + 1u < raw_len) ? (uint32_t)p[i + 1u] << 8 : 0u) |
	                   ((i + 2u < raw_len) ? (uint32_t)p[i + 2u] << 16 : 0u);
	return (v >> (bit & 7u)) & ((1u << nbits) - 1u);
}

/* Bytes first..first+n-1 of the payload as sent (2/3 FEC taken off, if any), whitening and cipher removed. */
static void BR_ISR_CODE fast_payload(const br_fast_rx_t *ctx, const uint8_t *p, uint16_t raw_len, bool fec,
		uint16_t first, uint16_t n, uint8_t *body)
{
	if (!fec) {
		for (uint16_t i = 0; i < n; i++) {
			const uint32_t at = PAY_BYTE + (uint32_t)first + i;
			const uint32_t hi = (at + 1u < raw_len) ? (uint32_t)p[at + 1u] : 0u;
			const uint32_t v  = ((uint32_t)p[at] >> PAY_SHIFT) | (hi << (8u - PAY_SHIFT));
			body[first + i]   = (uint8_t)(v ^ ctx->mask[first + i]);
		}
		return;
	}
	/* blocks of 10 information bits; 4 blocks make 5 bytes, so start at a multiple of 5 bytes */
	uint16_t byte  = (uint16_t)(first - first % 5u);
	uint32_t block = (uint32_t)byte * 8u / 10u;
	uint32_t acc   = 0;
	uint8_t  nacc  = 0;
	const uint16_t end = (uint16_t)(first + n);
	while (byte < end) {
		while (nacc < 8u) {
			const uint32_t at  = PAY_BYTE * 8u + PAY_SHIFT + block * 15u;
			const uint32_t c   = raw_bits(p, raw_len, at, 15u);
			uint32_t       syn = (c >> 10) ^ s_fec_lo[c & 0x1Fu] ^ s_fec_hi[(c >> 5) & 0x1Fu];
			if (ctx->mic && at + 15u > (uint32_t)raw_len * 8u) {
				syn = 0u; /* local change: the last block without its end (below): nothing to correct it with */
			}
			acc  |= ((c & 0x3FFu) ^ s_fec_fix[syn]) << nacc;
			nacc  = (uint8_t)(nacc + 10u);
			block++;
		}
		if (byte >= first) {
			body[byte] = (uint8_t)(acc ^ ctx->mask[byte]);
		}
		acc >>= 8;
		nacc  = (uint8_t)(nacc - 8u);
		byte++;
	}
}

bool BR_ISR_CODE br_fast_rx_header(const br_fast_rx_t *ctx, const br_radio_rx_ind_t *ind, br_fast_res_t *out)
{
	out->sync_ok  = false;
	out->hec_ok   = false;
	out->crc_ok   = false;
	out->cut_off  = false;
	out->body_len = 0u;
	const uint8_t *p = ind->raw_payload;
	if (ind->skipped || !ind->sync_matched || p == NULL || ind->raw_len < 2u) {
		return false;
	}
	uint32_t diff = ((uint32_t)ind->rx_hdr | ((uint32_t)ind->rx_len << 8) | ((uint32_t)p[0] << 16) |
	                 ((uint32_t)p[1] << 24)) ^ ctx->sw_hi;
	uint8_t errs = 0;
	while (diff != 0u) {
		diff &= diff - 1u;
		errs++;
	}
	if (errs > 3u) {
		return false;
	}
	out->sync_ok = true;
	if (ind->raw_len < 10u) {
		return false; /* an ID packet, or cut off before the end of the header */
	}

	/* header: 54 bits from bit 4 after the sync word */
	const uint32_t a = (uint32_t)p[2] | ((uint32_t)p[3] << 8) | ((uint32_t)p[4] << 16) | ((uint32_t)p[5] << 24);
	const uint32_t b = (uint32_t)p[6] | ((uint32_t)p[7] << 8) | ((uint32_t)p[8] << 16) | ((uint32_t)p[9] << 24);
	const uint32_t h18 = (fast_fec13_9(((a >> 4) | (b << 28)) & 0x07FFFFFFu) |
	                      (fast_fec13_9(((a >> 31) | (b << 1)) & 0x07FFFFFFu) << 9)) ^ ctx->hdr_white;
	const uint32_t h10 = h18 & 0x3FFu;
	if (fast_hec(h10, (uint8_t)(ctx->crc_init >> 8)) != (uint8_t)(h18 >> 10)) {
		return false;
	}
	out->hec_ok      = true;
	out->hdr.lt_addr = (uint8_t)(h10 & 7u);
	out->hdr.type    = (uint8_t)((h10 >> 3) & 0xFu);
	out->hdr.flow    = (uint8_t)((h10 >> 7) & 1u);
	out->hdr.arqn    = (uint8_t)((h10 >> 8) & 1u);
	out->hdr.seqn    = (uint8_t)((h10 >> 9) & 1u);
	return true;
}

void BR_ISR_CODE br_fast_rx_decode(const br_fast_rx_t *ctx, const br_radio_rx_ind_t *ind, br_fast_res_t *out,
		uint8_t *body)
{
	if (!br_fast_rx_header(ctx, ind, out)) {
		return;
	}
	const uint8_t *p = ind->raw_payload;

	bool fec   = false;
	bool multi = false;
	uint16_t total; /* payload header + payload + CRC */
	switch (out->hdr.type) {
	case BR_PKT_FHS:
		fec   = true;
		total = 20u;
		break;
	case BR_PKT_DM1:
		fec   = true;
		total = 0u;
		break;
	case BR_PKT_DH1:
		total = 0u;
		break;
	case BR_PKT_DM3:
		fec   = true;
		multi = true;
		total = 0u;
		break;
	case BR_PKT_DH3:
	case BR_PKT_DM5:
	case BR_PKT_DH5:
		fec   = (out->hdr.type == BR_PKT_DM5);
		multi = true;
		total = 0u;
		break;
	case BR_PKT_NULL:
	case BR_PKT_POLL:
		out->crc_ok = true;
		return;
	case BR_PKT_HV3:
		if (ctx->sync_len == 0u) {
			return;
		}
		total = (uint16_t)(ctx->sync_len + (ctx->sync_crc ? 2u : 0u)); /* local change, voice: no payload header */
		break;
	default:
		return; /* a type this receiver does not take: the header counts, the payload does not */
	}
	/* bits received after the header */
	const int32_t have = (int32_t)ind->raw_len * 8 - (int32_t)(PAY_BYTE * 8u + PAY_SHIFT);
	if (total == 0u) {
		const uint16_t hb = multi ? 2u : 1u;
		if (have < (multi ? 30 : 15)) {
			out->cut_off = true;
			return;
		}
		fast_payload(ctx, p, ind->raw_len, fec, 0u, hb, body);
		if (multi) {
			const uint32_t w = (uint32_t)body[0] | ((uint32_t)body[1] << 8);
			if ((w & 0xF000u) != 0u) {
				return;
			}
			total = (uint16_t)(2u + ((w >> 3) & 0x1FFu) + 2u);
		} else {
			total = (uint16_t)(1u + ((uint32_t)body[0] >> 3) + 2u);
		}
		if (ctx->mic) {
			total = (uint16_t)(total + BR_MIC_BYTES);
		}
	}
	const int32_t bits = (int32_t)total * 8;
	int32_t need = fec ? ((bits + 9) / 10) * 15 : bits;
	if (fec && ctx->mic) {
		/* local change: of the last block only what is payload: the end of a full DM1 with a MIC is 6 bits past what
		 * our own addresses let the modems receive */
		need = (bits / 10) * 15 + bits % 10;
	}
	if (total > ctx->mask_len || need > have) {
		out->cut_off = true;
		return;
	}
	fast_payload(ctx, p, ind->raw_len, fec, 0u, total, body);
	if (out->hdr.type == BR_PKT_HV3 && !ctx->sync_crc) {
		out->crc_ok   = true; /* an HV3 has no CRC */
		out->body_len = total;
		return;
	}
	uint16_t crc = ctx->crc_init;
	for (uint16_t i = 0; i < total - 2u; i++) {
		crc = fast_crc_byte(crc, body[i]);
	}
	if (crc == (uint16_t)((uint16_t)body[total - 2u] | ((uint16_t)body[total - 1u] << 8))) {
		out->crc_ok   = true;
		out->body_len = (uint16_t)(total - 2u);
	}
}

void br_fast_rx_set_sync(br_fast_rx_t *ctx, uint8_t len, bool with_crc)
{
	ctx->sync_len = len;
	ctx->sync_crc = with_crc;
}

uint8_t BR_ISR_CODE br_fast_tx_set_header(br_radio_tx_req_t *tx, uint32_t hdr_white, uint8_t uap, const br_pkt_hdr_t *hdr)
{
	const uint32_t h10 = (uint32_t)(hdr->lt_addr & 7u) | ((uint32_t)(hdr->type & 0xFu) << 3) |
	                     ((uint32_t)(hdr->flow & 1u) << 7) | ((uint32_t)(hdr->arqn & 1u) << 8) |
	                     ((uint32_t)(hdr->seqn & 1u) << 9);
	const uint32_t h18 = (h10 | ((uint32_t)fast_hec(h10, fast_rev8(uap)) << 10)) ^ hdr_white;
	uint32_t lo = 0, hi = 0; /* 27 bits each */
	for (uint8_t i = 0; i < 9u; i++) {
		if ((h18 >> i) & 1u) {
			lo |= 7u << (3u * i);
		}
		if ((h18 >> (9u + i)) & 1u) {
			hi |= 7u << (3u * i);
		}
	}
	/* the trailer's 4 bits come first and start a byte in both transmit modes */
	const uint8_t at = (tx->access_addr == 0x55555555u) ? 9u : 2u;
	uint8_t *q = &tx->tx_payload[at];
	const uint32_t w0 = (q[0] & 0x0Fu) | (lo << 4) | (hi << 31);
	const uint32_t w1 = (hi >> 1) | ((uint32_t)(q[7] & 0xFCu) << 24);
	for (uint8_t i = 0; i < 4u; i++) {
		q[i]      = (uint8_t)(w0 >> (8u * i));
		q[4u + i] = (uint8_t)(w1 >> (8u * i));
	}
	return at;
}
