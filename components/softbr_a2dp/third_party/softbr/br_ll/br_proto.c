/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The small formats of br_proto.h: packet header, FHS payload, payload header, device address.
 */
#include "br_proto.h"

/* ---- Bytes and words ---- */

static void put_le32(uint8_t *p, uint32_t v)
{
	for (uint8_t i = 0; i < 4u; i++) {
		p[i] = (uint8_t)(v >> (8u * i));
	}
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---- Device address ---- */

void br_bdaddr_to_parts(const uint8_t bd_addr[6], uint32_t *lap, uint8_t *uap, uint16_t *nap)
{
	const uint32_t low = get_le32(bd_addr);
	*lap = low & 0xFFFFFFu;
	*uap = (uint8_t)(low >> 24);
	*nap = (uint16_t)(bd_addr[4] | ((uint32_t)bd_addr[5] << 8));
}

void br_parts_to_bdaddr(uint32_t lap, uint8_t uap, uint16_t nap, uint8_t bd_addr[6])
{
	put_le32(bd_addr, (lap & 0xFFFFFFu) | ((uint32_t)uap << 24));
	bd_addr[4] = (uint8_t)nap;
	bd_addr[5] = (uint8_t)(nap >> 8);
}

/* ---- FHS payload ----
 *
 * As words of 32 bits, the first bit on the air in bit 0 of the first word:
 *   word 0: parity 0..31
 *   word 1: parity 32..33, LAP (from bit 2), EIR (26), unused (27), SR (28), SP (30)
 *   word 2: UAP, NAP (8), class of device 0..7 (24)
 *   word 3: class of device 8..23, LT_ADDR (16), clock 2..14 (19)
 *   the last two bytes: clock 15..27, page scan mode (13) */

void br_fhs_pack(const br_fhs_t *fhs, uint8_t out18[18])
{
	const uint32_t clk = fhs->clk27_2 & 0x3FFFFFFu, cod = fhs->class_of_device & 0xFFFFFFu;
	put_le32(&out18[0], (uint32_t)fhs->parity34);
	put_le32(&out18[4], ((uint32_t)(fhs->parity34 >> 32) & 3u) | ((fhs->lap & 0xFFFFFFu) << 2) |
			((fhs->eir ? 1u : 0u) << 26) | ((fhs->sr & 3u) << 28) | ((uint32_t)(fhs->sp & 3u) << 30));
	put_le32(&out18[8], fhs->uap | ((uint32_t)fhs->nap << 8) | (cod << 24));
	put_le32(&out18[12], (cod >> 8) | ((fhs->lt_addr & 7u) << 16) | (clk << 19));
	const uint32_t last = (clk >> 13) | ((fhs->page_scan_mode & 7u) << 13);
	out18[16] = (uint8_t)last;
	out18[17] = (uint8_t)(last >> 8);
}

void br_fhs_unpack(const uint8_t in18[18], br_fhs_t *out)
{
	const uint32_t w1 = get_le32(&in18[4]), w2 = get_le32(&in18[8]), w3 = get_le32(&in18[12]);
	const uint32_t last = in18[16] | ((uint32_t)in18[17] << 8);
	out->parity34        = get_le32(&in18[0]) | ((uint64_t)(w1 & 3u) << 32);
	out->lap             = (w1 >> 2) & 0xFFFFFFu;
	out->eir             = ((w1 >> 26) & 1u) != 0u;
	out->sr              = (uint8_t)((w1 >> 28) & 3u);
	out->sp              = (uint8_t)(w1 >> 30);
	out->uap             = (uint8_t)w2;
	out->nap             = (uint16_t)(w2 >> 8);
	out->class_of_device = (w2 >> 24) | ((w3 & 0xFFFFu) << 8);
	out->lt_addr         = (uint8_t)((w3 >> 16) & 7u);
	out->clk27_2         = (w3 >> 19) | ((last & 0x1FFFu) << 13);
	out->page_scan_mode  = (uint8_t)(last >> 13);
}

/* ---- Payload header (Core Spec Vol 2 Part B 6.6.2) ----
 *
 * LLID in bits 0..1, FLOW in bit 2, the length from bit 3: 5 bits in one byte, or 9 of two. What is above that in the two
 * bytes is reserved. */

uint16_t br_acl_hdr_pack(bool multislot, uint8_t llid, uint8_t flow, uint16_t payload_len, uint8_t out_hdr[2])
{
	const uint32_t max = multislot ? 0x1FFu : 0x1Fu;
	const uint32_t h   = (llid & 3u) | ((flow & 1u) << 2) | ((payload_len & max) << 3);
	out_hdr[0] = (uint8_t)h;
	out_hdr[1] = (uint8_t)(h >> 8);
	return multislot ? 2u : 1u;
}

bool br_acl_hdr_unpack(bool multislot, const uint8_t *buf, uint16_t buf_len,
		uint8_t *llid, uint8_t *flow, uint16_t *payload_len, uint8_t *hdr_bytes)
{
	const uint8_t size = multislot ? 2u : 1u;
	if (buf_len < size) {
		return false;
	}
	const uint32_t h = buf[0] | (multislot ? (uint32_t)buf[1] << 8 : 0u);
	if ((h >> 12) != 0u) {
		return false;
	}
	*llid        = (uint8_t)(h & 3u);
	*flow        = (uint8_t)((h >> 2) & 1u);
	*payload_len = (uint16_t)(h >> 3);
	*hdr_bytes   = size;
	return (uint32_t)size + *payload_len <= buf_len;
}
