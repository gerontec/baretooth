/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Interrupt-time decoding and answering for the peripheral role. See br_fast.h.
 */
#include "br_fast.h"
#include "br_bits.h"
#include <string.h>

uint32_t br_fast_header_white(uint8_t whiten_seed7)
{
	br_white_t white;
	br_white_begin(&white, whiten_seed7);
	return br_white_header(&white);
}

void br_fast_rx_prepare(br_fast_rx_t *ctx, uint64_t sw_air, uint8_t uap, uint8_t whiten_seed7, const uint8_t *ks,
		uint16_t payload_bytes)
{
	br_white_t white;
	br_white_begin(&white, whiten_seed7);
	if (payload_bytes > BR_FAST_BODY_MAX) {
		payload_bytes = BR_FAST_BODY_MAX;
	}
	ctx->sw_hi     = (uint32_t)(sw_air >> 32);
	ctx->hdr_white = br_white_header(&white);
	ctx->uap       = uap;
	ctx->crc_init  = (uint16_t)(br_rev8(uap) << 8);
	ctx->mask_len  = (uint8_t)payload_bytes;
	ctx->sync_len  = 0u;
	ctx->sync_crc  = false;
	ctx->mic       = false;
	const uint32_t words = (payload_bytes + 3u) / 4u;
	memset(ctx->mask, 0, 4u * words);
	if (ks != NULL) {
		memcpy(ctx->mask, ks, payload_bytes);
	}
	for (uint32_t i = 0; i < words; i++) {
		ctx->mask[i] ^= br_white_32(&white);
	}
}

void BR_ISR_CODE br_fast_rx_extend(br_fast_rx_t *ctx, uint8_t whiten_seed7, const uint8_t *ks, uint16_t payload_bytes)
{
	br_white_t white;
	br_white_begin(&white, whiten_seed7);
	(void)br_white_header(&white);
	const uint32_t from = ctx->mask_len / 4u;
	for (uint32_t i = 0; i < from; i++) {
		(void)br_white_32(&white);
	}
	for (uint32_t i = from; 4u * i < payload_bytes; i++, ks += 4) {
		ctx->mask[i] = br_white_32(&white) ^ ((uint32_t)ks[0] | ((uint32_t)ks[1] << 8) | ((uint32_t)ks[2] << 16) |
		                                      ((uint32_t)ks[3] << 24));
	}
	__atomic_store_n(&ctx->mask_len, (uint8_t)payload_bytes, __ATOMIC_RELEASE);
}

void br_fast_rx_set_sync(br_fast_rx_t *ctx, uint8_t len, bool with_crc)
{
	ctx->sync_len = len;
	ctx->sync_crc = with_crc;
}

/* Up to four bytes, the first lowest; those from end on are 0 and not read. */
BR_ALWAYS_INLINE uint32_t bytes_until(const uint8_t *p, const uint8_t *end)
{
	if (end - p >= 4) {
		return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
	}
	uint32_t v = 0u;
	for (uint8_t shift = 0; p < end; shift = (uint8_t)(shift + 8u)) {
		v |= (uint32_t)*p++ << shift;
	}
	return v;
}

/* Payload bits start at bit 90 after the correlated half of the sync word: bit 2 of raw_payload[9]. */
#define PAY_BYTE  9u
#define PAY_SHIFT 2u

/* The first n bytes of the payload as sent (without the 2/3 code, if any), whitening and cipher removed. Returns the CRC
 * register after them: 0 if the last two are the right CRC. */
static uint32_t BR_ISR_CODE fast_payload(const br_fast_rx_t *ctx, const uint8_t *p, uint16_t raw_len, bool fec,
		uint32_t n, uint8_t *body)
{
	const uint8_t *const end  = p + raw_len;
	const uint32_t      *mask = ctx->mask;
	uint32_t crc = ctx->crc_init;
	uint32_t at = PAY_BYTE * 8u + PAY_SHIFT; /* of the next block: with the code */
	uint32_t acc = 0u, have = 0u;            /* information bits of blocks, fewer than 32 */
	p += PAY_BYTE;                           /* the next byte: without it */
	uint32_t carry = (p < end) ? (uint32_t)*p++ >> PAY_SHIFT : 0u;
	for (;;) {
		uint32_t w;
		if (!fec) {
			const uint32_t v = bytes_until(p, end);
			w     = carry | (v << (8u - PAY_SHIFT));
			carry = v >> (24u + PAY_SHIFT);
			p     = (end - p >= 4) ? p + 4 : end;
		} else {
			w = acc;
			for (;;) {
				uint32_t v = 0u;
				if (8u * n > have) { /* a block that is part of the packet */
					const uint8_t *const from = end - raw_len + (at >> 3);
					v = (from < end) ? bytes_until(from, end) >> (at & 7u) : 0u;
					bool fixed;
					/* with a MIC the packet may have come without the end of its last block (below): nothing to
					 * correct that with */
					v = (ctx->mic && at + 15u > 8u * raw_len) ? (v & 0x3FFu) : br_fec23_decode(v, &fixed);
					at += 15u;
				}
				w |= v << have;
				have += 10u;
				if (have >= 32u) {
					have -= 32u;
					acc   = v >> (10u - have);
					break;
				}
			}
		}
		w ^= *mask++;
		if (n < 4u) {
			for (; n > 0u; n--, w >>= 8) {
				crc     = br_crc16_8(crc, w & 0xFFu);
				*body++ = (uint8_t)w;
			}
			return crc;
		}
		crc     = br_crc16_32(crc, w);
		body[0] = (uint8_t)w;
		body[1] = (uint8_t)(w >> 8);
		body[2] = (uint8_t)(w >> 16);
		body[3] = (uint8_t)(w >> 24);
		body   += 4;
		n      -= 4u;
		if (n == 0u) {
			return crc;
		}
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
	const uint32_t a = bytes_until(&p[2], &p[10]), b = bytes_until(&p[6], &p[10]);
	uint32_t differ;
	const uint32_t h18 = (br_fec13_decode18(a >> 4, &differ) | (br_fec13_decode18((a >> 22) | (b << 10), &differ) << 6) |
	                      (br_fec13_decode18(b >> 8, &differ) << 12)) ^ ctx->hdr_white;
	const uint32_t h10 = h18 & 0x3FFu;
	if (br_hec10(h10, (uint32_t)ctx->crc_init >> 8) != h18 >> 10) {
		return false;
	}
	out->hec_ok = true;
	br_pkt_hdr_unpack10((uint16_t)h10, &out->hdr);
	return true;
}

void BR_ISR_CODE br_fast_rx_decode(const br_fast_rx_t *ctx, const br_radio_rx_ind_t *ind, br_fast_res_t *out,
		uint8_t *body)
{
	if (!br_fast_rx_header(ctx, ind, out)) {
		return;
	}
	const uint8_t *p    = ind->raw_payload;
	const uint8_t  type = out->hdr.type;
	const bool     fec  = br_pkt_uses_fec23(type);
	bool           crc  = true;
	uint32_t       total; /* payload header + payload + CRC */
	/* bits received after the header */
	const int32_t have = (int32_t)ind->raw_len * 8 - (int32_t)(PAY_BYTE * 8u + PAY_SHIFT);
	if (type == BR_PKT_NULL || type == BR_PKT_POLL) {
		out->crc_ok = true;
		return;
	} else if (type == BR_PKT_FHS) {
		total = 20u;
	} else if (type == BR_PKT_HV3 && ctx->sync_len != 0u) { /* voice: no payload header */
		crc   = ctx->sync_crc;
		total = (uint32_t)ctx->sync_len + (crc ? 2u : 0u);
	} else if (br_pkt_has_crc(type)) {
		const bool multi = br_pkt_is_multislot(type);
		if (ctx->mask_len == 0u) { /* no key stream yet: br_fast_rx_extend first */
			out->cut_off = true;
			return;
		}
		if (have < (multi ? 30 : 15)) {
			out->cut_off = true;
			return;
		}
		(void)fast_payload(ctx, p, ind->raw_len, fec, multi ? 2u : 1u, body);
		if (multi) {
			const uint32_t w = (uint32_t)body[0] | ((uint32_t)body[1] << 8);
			if ((w & 0xF000u) != 0u) {
				return;
			}
			total = 2u + ((w >> 3) & 0x1FFu) + 2u;
		} else {
			total = 1u + ((uint32_t)body[0] >> 3) + 2u;
		}
		if (ctx->mic) {
			total += BR_MIC_BYTES;
		}
	} else {
		return; /* a type this receiver does not take: the header counts, the payload does not */
	}
	const int32_t bits = (int32_t)total * 8;
	int32_t need = fec ? ((bits + 9) / 10) * 15 : bits;
	if (fec && ctx->mic) {
		/* Of the last block only what is payload: the end of a full DM1 with a MIC is 6 bits past what our own addresses
		 * let the modems receive. */
		need = (bits / 10) * 15 + bits % 10;
	}
	if (total > ctx->mask_len || need > have) {
		out->cut_off = true;
		return;
	}
	const uint32_t rest = fast_payload(ctx, p, ind->raw_len, fec, total, body);
	if (!crc) {
		out->crc_ok   = true; /* an HV3 has no CRC */
		out->body_len = (uint16_t)total;
	} else if (rest == 0u) {
		out->crc_ok   = true;
		out->body_len = (uint16_t)(total - 2u);
	}
}

uint8_t BR_ISR_CODE br_fast_tx_set_header(br_radio_tx_req_t *tx, uint32_t hdr_white, uint8_t uap, const br_pkt_hdr_t *hdr)
{
	const uint32_t h10 = br_pkt_hdr_pack10(hdr);
	const uint32_t h18 = (h10 | (br_hec10(h10, br_rev8(uap)) << 10)) ^ hdr_white;
	const uint32_t a = br_fec13_encode6(h18), b = br_fec13_encode6(h18 >> 6), c = br_fec13_encode6(h18 >> 12);
	/* the trailer's 4 bits come first and start a byte in both transmit modes */
	const uint8_t at = (tx->access_addr == 0x55555555u) ? 9u : 2u;
	uint8_t *q = &tx->tx_payload[at];
	const uint32_t w0 = (q[0] & 0x0Fu) | (a << 4) | (b << 22);
	const uint32_t w1 = (b >> 10) | (c << 8) | ((uint32_t)(q[7] & 0xFCu) << 24);
	for (uint8_t i = 0; i < 4u; i++) {
		q[i]      = (uint8_t)(w0 >> (8u * i));
		q[4u + i] = (uint8_t)(w1 >> (8u * i));
	}
	return at;
}
