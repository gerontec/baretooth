/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Making packets and taking them apart. See br_air.h for how they lie in the radio's own packets, br_bits.h for the
 * codes.
 */
#include "br_air.h"
#include "br_fast.h" /* BR_HOT, BR_ISR_TABLE */
#include "softbr_features.h"

#include <string.h>

/* ---- Tables of br_bits.h ---- */

const uint32_t BR_ISR_TABLE br_white_rows[7][2] = {
	{ 0xC3BCB240u, 0x5F4A371Fu }, { 0xE1DE5920u, 0xAFA51B8Fu }, { 0xF0EF2C90u, 0x57D28DC7u }, { 0xF8779648u, 0xABE946E3u },
	{ 0xFC3BCB24u, 0x55F4A371u }, { 0xFE1DE592u, 0x2AFA51B8u }, { 0x7F0EF2C9u, 0x157D28DCu },
};
const uint8_t BR_ISR_TABLE br_fec23_low[32] = {
	0x00u, 0x0Bu, 0x16u, 0x1Du, 0x07u, 0x0Cu, 0x11u, 0x1Au, 0x0Eu, 0x05u, 0x18u, 0x13u, 0x09u, 0x02u, 0x1Fu, 0x14u,
	0x1Cu, 0x17u, 0x0Au, 0x01u, 0x1Bu, 0x10u, 0x0Du, 0x06u, 0x12u, 0x19u, 0x04u, 0x0Fu, 0x15u, 0x1Eu, 0x03u, 0x08u,
};
const uint8_t BR_ISR_TABLE br_fec23_high[32] = {
	0x00u, 0x13u, 0x0Du, 0x1Eu, 0x1Au, 0x09u, 0x17u, 0x04u, 0x1Fu, 0x0Cu, 0x12u, 0x01u, 0x05u, 0x16u, 0x08u, 0x1Bu,
	0x15u, 0x06u, 0x18u, 0x0Bu, 0x0Fu, 0x1Cu, 0x02u, 0x11u, 0x0Au, 0x19u, 0x07u, 0x14u, 0x10u, 0x03u, 0x1Du, 0x0Eu,
};
const uint16_t BR_ISR_TABLE br_fec23_wrong[32] = {
	0x000u, 0x000u, 0x000u, 0x000u, 0x000u, 0x000u, 0x000u, 0x004u,
	0x000u, 0x000u, 0x000u, 0x001u, 0x000u, 0x040u, 0x008u, 0x000u,
	0x000u, 0x000u, 0x000u, 0x020u, 0x000u, 0x200u, 0x002u, 0x000u,
	0x000u, 0x000u, 0x080u, 0x000u, 0x010u, 0x000u, 0x000u, 0x100u,
};

/* ---- Access codes ---- */

uint64_t br_syncword_from_lap(uint32_t lap)
{
	/* The LAP and six bits of a Barker sequence, which one by the LAP's last bit, are the information of a (64,30) block
	 * code. It is taken with a pseudo random sequence on top: whitened, divided, and the sequence taken off again. */
	const uint64_t noise = 0x83848D96BBCC54FCull;
	const uint64_t g     = 0260534236651ull; /* degree 34 */
	const uint64_t info  = (uint64_t)((lap & 0xFFFFFFu) | (((lap >> 23) & 1u) ? 0x13000000u : 0x2C000000u)) << 34;
	const uint64_t top   = (info ^ noise) & ~0x3FFFFFFFFull;
	uint64_t rest = top;
	for (uint8_t bit = 63u; bit >= 34u; bit--) {
		if ((rest >> bit) & 1u) {
			rest ^= g << (bit - 34u);
		}
	}
	return (top | rest) ^ noise;
}

/* Both go on with the change of level at that end of the sync word. */
uint8_t br_preamble4(uint64_t sync_word)
{
	return (sync_word & 1u) != 0u ? 0x5u : 0xAu;
}

uint8_t br_trailer4(uint64_t sync_word)
{
	return (sync_word >> 63) != 0u ? 0xAu : 0x5u;
}

static inline uint8_t ones(uint32_t v)
{
	uint8_t n = 0;
	for (; v != 0u; v &= v - 1u) {
		n++;
	}
	return n;
}

bool br_access_addr_quality_ok(uint32_t aa)
{
	const uint32_t changes = (aa ^ (aa >> 1)) & 0x7FFFFFFFu; /* bit i: bits i and i + 1 differ */
	uint32_t same = ~changes & 0x7FFFFFFFu;
	same &= same >> 1;
	same &= same >> 2;
	same &= same >> 2; /* six in a row: seven equal bits */
	const uint8_t n = ones(changes);
	return same == 0u && n >= 10u && n <= 22u && ones(changes >> 25) >= 2u && aa != (aa << 8 | aa >> 24) &&
	       aa != 0x8E89BED6u /* the advertising channels' */;
}

/* ---- Checks and codes, not in line ---- */

static inline uint32_t crc_start(uint8_t uap)
{
	return br_rev8(uap) << 8;
}

uint32_t BR_ISR_CODE br_hec10(uint32_t hdr10, uint32_t init)
{
	return br_hec10_inline(hdr10, init);
}

uint8_t br_hec_compute(uint16_t hdr10, uint8_t uap)
{
	return (uint8_t)br_hec10(hdr10 & 0x3FFu, br_rev8(uap));
}

uint16_t br_crc16_compute(const uint8_t *data, size_t len, uint8_t uap)
{
	uint32_t crc = crc_start(uap);
	for (size_t i = 0; i < len; i++) {
		crc = br_crc16_8(crc, data[i]);
	}
	return (uint16_t)crc;
}

uint16_t br_fec23_encode_block10(uint16_t info10)
{
	return (uint16_t)br_fec23_encode(info10);
}

#define BLE_CRC_TAPS 0x65Bu

uint32_t br_air_ble_crc24(uint32_t preset, const uint8_t *pdu, size_t len)
{
	uint32_t r = preset & 0xFFFFFFu;
	for (size_t i = 0; i < 8u * len; i++) {
		const uint32_t in = (uint32_t)(pdu[i >> 3] >> (i & 7u)) ^ (r >> 23);
		r = ((r << 1) & 0xFFFFFFu) ^ ((in & 1u) ? BLE_CRC_TAPS : 0u);
	}
	return r;
}

uint32_t br_air_ble_crc24_preset(uint32_t wanted, const uint8_t *pdu, size_t len)
{
	uint32_t r = wanted & 0xFFFFFFu;
	for (size_t i = 8u * len; i-- > 0u;) { /* bit 0 of the register shows whether the taps were added */
		const uint32_t in = r & 1u;
		r = ((r ^ (in ? BLE_CRC_TAPS : 0u)) >> 1) | (((in ^ (uint32_t)(pdu[i >> 3] >> (i & 7u))) & 1u) << 23);
	}
	return r;
}

/* ================= Making packets ================= */

#define ALTERNATING_AA  0x55555555u
#define ALTERNATING_HDR 0x55u
/* What comes before the sync word: in the payload the radio's preamble, access address, header, length and one byte of
 * ours, 8 + 32 + 8 + 8 + 8 bits, of which the last 4 are the packet's preamble; direct only the radio's preamble. */
#define LEAD_IN_PAYLOAD_US 60u
#define LEAD_DIRECT_US     4u
#define RADIO_EXTRA_BYTES  10u /* of a radio packet: preamble, access address, header, length, CRC */

static inline void start_request(br_radio_tx_req_t *tx, uint8_t chan, uint32_t anchor_us, uint8_t len)
{
	memset(tx, 0, sizeof(*tx));
	tx->anchor_us   = anchor_us;
	tx->chan_1mhz   = chan;
	tx->tx_len      = len;
	tx->duration_us = (uint16_t)((len + RADIO_EXTRA_BYTES) * 8u);
}

/* The packet in the payload up to the end of the sync word: 9 bytes, or the first n of them */
static inline void in_payload(br_radio_tx_req_t *tx, uint64_t sync_word, uint8_t n)
{
	tx->lead_us       = LEAD_IN_PAYLOAD_US;
	tx->access_addr   = ALTERNATING_AA;
	tx->tx_hdr        = ALTERNATING_HDR;
	tx->tx_payload[0] = (uint8_t)(br_preamble4(sync_word) * 0x11u);
	for (uint8_t i = 1; i < n; i++, sync_word >>= 8) {
		tx->tx_payload[i] = (uint8_t)sync_word;
	}
}

void br_air_build_id_tx(uint64_t sync_word, uint8_t chan_1mhz, uint32_t anchor_us,
		br_tx_mode_t mode, bool ends_with_sync, br_radio_tx_req_t *out_tx)
{
	(void)mode;
	const uint8_t n = ends_with_sync ? 6u : 9u;
	start_request(out_tx, chan_1mhz, anchor_us, n);
	in_payload(out_tx, sync_word, n);
	if (ends_with_sync) {
		uint8_t pdu[2u + 6u] = { ALTERNATING_HDR, 6u };
		memcpy(&pdu[2], out_tx->tx_payload, 6u);
		/* bits 40 to 63, the first of them the highest of the register */
		const uint32_t last = br_rev8((uint32_t)(sync_word >> 40) & 0xFFu) << 16 |
		                      br_rev8((uint32_t)(sync_word >> 48) & 0xFFu) << 8 | br_rev8((uint32_t)(sync_word >> 56));
		out_tx->crc_preset     = br_air_ble_crc24_preset(last, pdu, sizeof(pdu));
		out_tx->crc_preset_set = true;
	}
}

static inline uint8_t *put32(uint8_t *q, uint32_t v)
{
	q[0] = (uint8_t)v;
	q[1] = (uint8_t)(v >> 8);
	q[2] = (uint8_t)(v >> 16);
	q[3] = (uint8_t)(v >> 24);
	return q + 4;
}

/* A payload with its CRC in words. 245 bytes at most: what fits into a radio packet of 255. */
#define BODY_WORDS 64u
typedef union {
	uint32_t w[BODY_WORDS];
	uint8_t  b[4u * BODY_WORDS];
} body_t;

static BR_HOT bool build(uint64_t sync_word, uint8_t uap, uint8_t whiten_seed7, const br_pkt_hdr_t *hdr,
		const uint8_t *body, uint32_t body_len, bool with_payload, bool with_crc,
		br_payload_cipher_fn cipher_fn, void *cipher_ctx, uint8_t chan_1mhz, uint32_t anchor_us, br_tx_mode_t mode,
		br_radio_tx_req_t *out_tx)
{
	const bool     fec   = with_payload && br_pkt_uses_fec23(hdr->type);
	const uint32_t total = with_payload ? body_len + (with_crc ? 2u : 0u) : 0u;
	const uint32_t bits  = 4u + 54u + (fec ? (total * 8u + 9u) / 10u * 15u : total * 8u);
	const uint32_t rest  = (bits + 7u) / 8u; /* bytes after the sync word */
	/* direct: the length byte counts the last two bytes of the sync word and those */
	const bool     direct = mode == BR_TX_MODE_DIRECT_AA && rest + 2u == ((uint32_t)(sync_word >> 40) & 0xFFu);
	const uint32_t len    = direct ? rest + 2u : rest + 9u;
	if (rest + 9u > 255u) {
		return false;
	}

	start_request(out_tx, chan_1mhz, anchor_us, (uint8_t)len);
	uint8_t *q = out_tx->tx_payload;
	if (direct) {
		out_tx->lead_us     = LEAD_DIRECT_US;
		out_tx->access_addr = (uint32_t)sync_word;
		out_tx->tx_hdr      = (uint8_t)(sync_word >> 32);
		q[0] = (uint8_t)(sync_word >> 48);
		q[1] = (uint8_t)(sync_word >> 56);
		q += 2;
	} else {
		in_payload(out_tx, sync_word, 9u);
		q += 9;
	}

	/* The trailer, and the header and its HEC whitened and three times: 58 bits */
	br_white_t white;
	br_white_begin(&white, whiten_seed7);
	const uint32_t h10 = br_pkt_hdr_pack10(hdr);
	const uint32_t h18 = (h10 | (br_hec10(h10, br_rev8(uap)) << 10)) ^ br_white_header(&white);
	const uint32_t a = br_fec13_encode6(h18), b = br_fec13_encode6(h18 >> 6), c = br_fec13_encode6(h18 >> 12);
	q = put32(q, br_trailer4(sync_word) | (a << 4) | (b << 22));
	uint32_t carry = (b >> 10) | (c << 8); /* bits not yet written: 26 */
	if (total == 0u) {
		(void)put32(q, carry);
		return true;
	}

	/* The payload: CRC, cipher, whitening */
	body_t p;
	if (body_len != 0u) {
		memcpy(p.b, body, body_len);
	}
	if (with_crc) {
		const uint32_t crc = br_crc16_words(crc_start(uap), p.w, body_len);
		p.b[body_len]      = (uint8_t)crc;
		p.b[body_len + 1u] = (uint8_t)(crc >> 8);
	}
	if (cipher_fn != NULL) {
		cipher_fn(cipher_ctx, p.b, total);
	}
	for (uint32_t i = 0; 4u * i < total; i++) {
		p.w[i] ^= br_white_32(&white);
	}
	p.w[total >> 2] &= (1u << (8u * (total & 3u))) - 1u; /* what fills up the last block of ten is 0 on the air */

	/* And its bits after those 26 */
	const uint8_t *const end = &out_tx->tx_payload[len];
	if (!fec) {
		const uint32_t *w = p.w;
		while (q + 4 <= end) {
			q     = put32(q, carry | (*w << 26));
			carry = *w++ >> 6;
		}
	} else {
		uint8_t have = 26u;
		uint32_t left = (bits - 58u) / 15u;
		/* ten bits at a time: they start at an even bit and lie in two bytes */
		for (uint32_t at = 0; left > 0u; left--, at += 10u) {
			const uint8_t *const from = &p.b[at >> 3];
			const uint32_t code = br_fec23_encode((((uint32_t)from[0] | ((uint32_t)from[1] << 8)) >> (at & 7u)) & 0x3FFu);
			carry |= code << have;
			have   = (uint8_t)(have + 15u);
			if (have >= 32u) {
				q     = put32(q, carry);
				have  = (uint8_t)(have - 32u);
				carry = code >> (15u - have);
			}
		}
	}
	for (; q < end; carry >>= 8) {
		*q++ = (uint8_t)carry;
	}
	return true;
}

BR_HOT bool br_air_build_packet_tx(uint64_t sync_word, uint8_t uap, uint8_t whiten_seed7,
		const br_pkt_hdr_t *hdr, const uint8_t *body, uint16_t body_len,
		br_payload_cipher_fn cipher_fn, void *cipher_ctx,
		uint8_t chan_1mhz, uint32_t anchor_us, br_tx_mode_t mode,
		br_radio_tx_req_t *out_tx)
{
	const bool pay = br_pkt_has_crc(hdr->type);
	return build(sync_word, uap, whiten_seed7, hdr, body, body_len, pay, pay, cipher_fn, cipher_ctx, chan_1mhz,
			anchor_us, mode, out_tx);
}

bool br_air_build_sync_tx(uint64_t sync_word, uint8_t uap, uint8_t whiten_seed7,
		const br_pkt_hdr_t *hdr, const uint8_t *payload, uint8_t len, bool with_crc,
		br_payload_cipher_fn cipher_fn, void *cipher_ctx,
		uint8_t chan_1mhz, uint32_t anchor_us, br_tx_mode_t mode,
		br_radio_tx_req_t *out_tx)
{
	const bool pay = hdr->type == BR_PKT_HV3;
	return build(sync_word, uap, whiten_seed7, hdr, payload, len, pay, with_crc, cipher_fn, cipher_ctx, chan_1mhz,
			anchor_us, mode, out_tx);
}

/* ================= Taking packets apart =================
 *
 * Bits of a reception are counted from bit 32 of the sync word, where the access address ends: the header is at 36 and
 * the payload at 90, all of it `slip` later when the radio found the packet early. */

#define AT_HEADER  36
#define AT_PAYLOAD 90
#define SLIP_MAX   3
/* Wrong bits allowed in the second half of the sync word: fewer if no header with the right HEC comes after it */
#define SYNC_WRONG_MAX       3u
#define SYNC_WRONG_MAX_ALONE 2u

typedef struct {
	const uint8_t *raw;  /* from bit 16 on */
	int32_t        bits; /* that came */
	uint32_t       sync; /* the first 32 of them */
	int8_t         slip;
} rx_t;

/* What the caller knows about the payload */
typedef struct {
	br_payload_cipher_fn cipher_fn;
	void                *cipher_ctx;
	uint8_t              uap;
	bool                 mic;      /* an ACL payload has a MIC before the CRC */
	uint8_t              sync_len; /* type 7 is a voice packet of this many bytes */
	bool                 sync_crc;
} rx_form_t;

/* n bits, at most 25, from bit `at` (16 or later) on; what did not come is 0 */
static __attribute__((noinline)) BR_HOT uint32_t rx_bits(const rx_t *r, int32_t at, uint8_t n)
{
	const uint32_t first = (uint32_t)(at - 16) >> 3, len = (uint32_t)(r->bits - 16) >> 3;
	uint32_t v = 0u;
	for (uint8_t i = 0; i < 4u && first + i < len; i++) {
		v |= (uint32_t)r->raw[first + i] << (8u * i);
	}
	return (v >> (at & 7)) & ((1u << n) - 1u);
}

/* Payload bytes 0 to n - 1 into words, without whitening. False: they have not come. */
static bool rx_white(const rx_t *r, const rx_form_t *f, bool fec, uint32_t n, br_white_t white, body_t *p,
		uint16_t *fixes)
{
	int32_t at = AT_PAYLOAD + r->slip;
	*fixes = 0u;
	if (!fec) {
		if (at + (int32_t)(8u * n) > r->bits) {
			return false;
		}
		const uint8_t *from = &r->raw[(uint32_t)(at - 16) >> 3];
		const uint8_t  sh   = (uint8_t)(at & 7);
		const uint8_t *const end = &r->raw[(uint32_t)(r->bits - 16) >> 3];
		uint32_t carry = (uint32_t)*from++ >> sh;
		for (uint32_t i = 0; 4u * i < n; i++) {
			uint32_t v = 0u;
			if (end - from >= 4) {
				v = (uint32_t)from[0] | ((uint32_t)from[1] << 8) | ((uint32_t)from[2] << 16) | ((uint32_t)from[3] << 24);
				from += 4;
			} else {
				for (uint8_t k = 0; from < end; k++) {
					v |= (uint32_t)*from++ << (8u * k);
				}
			}
			p->w[i] = (carry | (v << (8u - sh))) ^ br_white_32(&white);
			carry   = v >> (24u + sh);
		}
	} else {
		uint32_t acc = 0u, i = 0u, info = 8u * n;
		uint8_t  have = 0u;
		if (at + (int32_t)(info / 10u * 15u + (info % 10u == 0u ? 0u : (f->mic ? info % 10u : 15u))) > r->bits) {
			return false;
		}
		for (uint32_t got = 0; got < info; got += 10u, at += 15) {
			uint32_t v = rx_bits(r, at, 15u);
			if (at + 15 <= r->bits) {
				bool fixed;
				v = br_fec23_decode(v, &fixed);
				*fixes = (uint16_t)(*fixes + (fixed ? 1u : 0u));
			} else {
				/* With a MIC the packet may end with its last bit of information: the end of a full DM1 is 6 bits past
				 * what our own addresses let the radios receive. Nothing to correct those with. */
				v &= 0x3FFu;
			}
			acc |= v << have;
			have = (uint8_t)(have + 10u);
			if (have >= 32u) {
				p->w[i++] = acc ^ br_white_32(&white);
				have = (uint8_t)(have - 32u);
				acc  = v >> (10u - have);
			}
		}
		if (have != 0u) {
			p->w[i] = acc ^ br_white_32(&white);
		}
	}
	return true;
}

/* The same without the cipher too, except in an FHS, which is never encrypted */
static bool rx_payload(const rx_t *r, const rx_form_t *f, uint8_t type, uint32_t n, const br_white_t *white, body_t *p,
		uint16_t *fixes)
{
	if (!rx_white(r, f, br_pkt_uses_fec23(type), n, *white, p, fixes)) {
		return false;
	}
	if (f->cipher_fn != NULL && type != BR_PKT_FHS) {
		f->cipher_fn(f->cipher_ctx, p->b, n);
	}
	return true;
}

/* The most data of a type that has a payload header. A 5-slot packet is taken as far as a 3-slot one goes: the radios
 * cannot receive more. */
static uint8_t most_data(uint8_t type)
{
	switch (type) {
	case BR_PKT_DM1: return BR_MAX_DM1_BYTES;
	case BR_PKT_DH1: return BR_MAX_DH1_BYTES;
	case BR_PKT_DM3:
	case BR_PKT_DM5: return BR_MAX_DM3_BYTES;
	default:         return BR_MAX_DH3_BYTES;
	}
}

/* The payload after a header that is right; crc_ok, body and body_len stay 0 if it is not. white: at its first bit */
static void take_payload(const rx_t *r, const rx_form_t *f, const br_white_t *white, br_rx_decoded_t *out)
{
	const uint8_t type  = out->hdr.type;
	const bool    voice = type == BR_PKT_HV3 && f->sync_len != 0u;
	const bool    crc   = voice ? f->sync_crc : br_pkt_has_crc(type);
	if (!voice && !crc) {
		out->crc_ok = true; /* nothing to check */
		return;
	}
	body_t     p;
	uint16_t   fixes;
	uint32_t   n; /* without the CRC */
	if (voice) {
		n = f->sync_len;
	} else if (type == BR_PKT_FHS) {
		n = 18u;
	} else {
		uint8_t  llid, flow, size;
		uint16_t len;
		const bool multi = br_pkt_is_multislot(type);
		if (!rx_payload(r, f, type, multi ? 2u : 1u, white, &p, &fixes)) {
			return;
		}
		/* 0xFFFF: the data comes later, only the header itself is looked at here */
		if (!br_acl_hdr_unpack(multi, p.b, 0xFFFFu, &llid, &flow, &len, &size) || len > most_data(type)) {
			return;
		}
		n = (uint32_t)size + len + (f->mic ? BR_MIC_BYTES : 0u);
	}
	if (!rx_payload(r, f, type, n + (crc ? 2u : 0u), white, &p, &fixes)) {
		return;
	}
	if (crc && br_crc16_words(crc_start(f->uap), p.w, n) != ((uint32_t)p.b[n] | ((uint32_t)p.b[n + 1u] << 8))) {
		return;
	}
	out->crc_ok      = true;
	out->fec23_fixes = fixes;
	out->body_len    = (uint16_t)n;
	memcpy(out->body, p.b, n);
}

/* The header with one whitening, 18 bits as they came. True: its HEC is right, and what follows is taken too. */
static BR_HOT bool take_packet(const rx_t *r, const rx_form_t *f, uint8_t whiten_seed7, uint32_t h18, bool only_fhs,
		br_rx_decoded_t *out)
{
	br_white_t white;
	br_white_begin(&white, whiten_seed7);
	h18 ^= br_white_header(&white);
	const uint32_t h10 = h18 & 0x3FFu;
	if (br_hec10(h10, br_rev8(f->uap)) != h18 >> 10 || (only_fhs && ((h10 >> 3) & 0xFu) != BR_PKT_FHS)) {
		return false;
	}
	out->whiten_seed_used = whiten_seed7;
	out->crc_ok           = false;
	br_pkt_hdr_unpack10((uint16_t)h10, &out->hdr);
	if (out->hdr.type <= BR_PKT_POLL) {
		out->crc_ok = true; /* most answers in a stream: without the code for the rest, which is in flash */
	} else {
		take_payload(r, f, &white, out);
	}
	return true;
}

/* The same with the 64 whitenings of an FHS packet. Only while a link is made, so not in RAM. */
static __attribute__((noinline)) bool take_fhs(const rx_t *r, const rx_form_t *f, uint32_t h18, br_rx_decoded_t *out)
{
	const br_pkt_hdr_t hdr  = out->hdr;
	const uint8_t      used = out->whiten_seed_used;
	for (uint8_t seed = 0x40u; seed < 0x80u; seed++) {
		if (take_packet(r, f, seed, h18, true, out) && out->crc_ok) {
			return true;
		}
	}
	out->hdr              = hdr; /* a header alone is right by chance too often */
	out->whiten_seed_used = used;
	return false;
}

static BR_HOT bool extract(uint64_t sync_word, uint8_t whiten_seed7, bool search, const rx_form_t *f,
		const br_radio_rx_ind_t *ind, br_rx_decoded_t *out)
{
	memset(out, 0, sizeof(*out));
	if (ind == NULL || ind->skipped || !ind->sync_matched || ind->raw_payload == NULL || ind->raw_len < 2u) {
		return false;
	}
	const uint8_t *const raw = ind->raw_payload;
	rx_t r = {
		.raw  = raw,
		.bits = 16 + 8 * (int32_t)ind->raw_len,
		.sync = ind->rx_hdr | ((uint32_t)ind->rx_len << 8) | ((uint32_t)raw[0] << 16) | ((uint32_t)raw[1] << 24),
	};
	for (uint8_t i = 0; i <= 2u * SLIP_MAX; i++) { /* 0, -1, 1, -2, 2 .. */
		const int8_t slip = (int8_t)((i & 1u) ? -((i + 1) / 2) : i / 2);
		const uint32_t came = slip == 0 ? r.sync
		                    : slip < 0  ? r.sync << -slip
		                                : (r.sync >> slip) | (rx_bits(&r, 32, (uint8_t)slip) << (32 - slip));
		const uint8_t wrong = ones(came ^ (uint32_t)(sync_word >> 32));
		if (wrong > SYNC_WRONG_MAX) {
			continue;
		}
		if (wrong <= SYNC_WRONG_MAX_ALONE && !out->sync_ok) {
			out->sync_ok   = true;
			out->is_id_pkt = true;
			out->bit_slip  = slip;
		}
		if (AT_HEADER + slip + 54 > r.bits) {
			continue;
		}
		uint32_t h18 = 0u;
		uint8_t  flips = 0u;
		for (uint8_t k = 0; k < 3u; k++) {
			uint32_t differ;
			h18  |= br_fec13_decode18(rx_bits(&r, AT_HEADER + slip + 18 * k, 18u), &differ) << (6u * k);
			flips = (uint8_t)(flips + ones(differ));
		}
		if (flips > 12u) {
			continue;
		}
		r.slip = slip;
		bool taken = take_packet(&r, f, whiten_seed7, h18, false, out);
		if (search && !out->crc_ok) {
			taken |= take_fhs(&r, f, h18, out);
		}
		if (taken) {
			out->sync_ok     = true;
			out->is_id_pkt   = false;
			out->hec_ok      = true;
			out->bit_slip    = slip;
			out->fec13_flips = flips;
			if (out->crc_ok) {
				return true;
			}
		}
	}
	return out->sync_ok;
}

BR_HOT bool br_air_extract_rx(uint64_t sync_word, uint8_t uap, uint8_t whiten_seed7,
		bool search_fhs_seeds, br_payload_cipher_fn decipher_fn, void *cipher_ctx,
		const br_radio_rx_ind_t *rx_ind, br_rx_decoded_t *out)
{
	const rx_form_t f = { .cipher_fn = decipher_fn, .cipher_ctx = cipher_ctx, .uap = uap };
	return extract(sync_word, whiten_seed7, search_fhs_seeds, &f, rx_ind, out);
}

#if SOFTBR_WITH_SECURE_CONNECTIONS
bool br_air_extract_rx_mic(uint64_t sync_word, uint8_t uap, uint8_t whiten_seed7,
		const br_radio_rx_ind_t *rx_ind, br_rx_decoded_t *out)
{
	const rx_form_t f = { .uap = uap, .mic = true };
	return extract(sync_word, whiten_seed7, false, &f, rx_ind, out);
}
#endif

bool br_air_extract_sync(uint64_t sync_word, uint8_t uap, uint8_t whiten_seed7,
		br_payload_cipher_fn decipher_fn, void *cipher_ctx, const br_radio_rx_ind_t *rx_ind,
		uint8_t len, bool with_crc, br_rx_decoded_t *out)
{
	const rx_form_t f = { .cipher_fn = decipher_fn, .cipher_ctx = cipher_ctx, .uap = uap, .sync_len = len,
	                      .sync_crc = with_crc };
	if (len == 0u || len > BR_SCO_PKT_BYTES) {
		memset(out, 0, sizeof(*out));
		return false;
	}
	return extract(sync_word, whiten_seed7, false, &f, rx_ind, out);
}

/* ================= For simulators and tests ================= */

size_t br_air_tx_to_bitstream(const br_radio_tx_req_t *tx, uint8_t *out_air_bytes, size_t max_bytes, size_t *out_bits)
{
	const size_t n = 1u + 4u + 2u + (size_t)tx->tx_len;
	if (max_bytes < n) {
		return 0u;
	}
	/* The radio's preamble goes on with the first change of the access address. */
	out_air_bytes[0] = (tx->access_addr & 1u) != 0u ? 0x55u : 0xAAu;
	(void)put32(&out_air_bytes[1], tx->access_addr);
	out_air_bytes[5] = tx->tx_hdr;
	out_air_bytes[6] = tx->tx_len;
	memcpy(&out_air_bytes[7], tx->tx_payload, tx->tx_len);
	*out_bits = 8u * n;
	return n;
}

/* n bits, up to 32, of a stream of so many; 0 outside of it */
static uint32_t stream_bits(const uint8_t *air, int64_t bits, int64_t at, uint8_t n)
{
	uint32_t v = 0u;
	for (uint8_t i = 0; i < n; i++) {
		const int64_t k = at + i;
		if (k >= 0 && k < bits) {
			v |= (uint32_t)((air[k >> 3] >> (k & 7)) & 1u) << i;
		}
	}
	return v;
}

bool br_air_bitstream_to_c6_rx(const uint8_t *air_bytes, size_t air_bits, uint64_t sync_word,
		bool id_only, int8_t bit_slip,
		uint8_t *rx_hdr_out, uint8_t *rx_len_out, uint8_t *raw_payload_out, uint16_t *raw_len_out)
{
	const int64_t bits = (int64_t)air_bits;
	for (int64_t at = 0; at + 32 <= bits; at++) {
		if (stream_bits(air_bytes, bits, at, 32u) != (uint32_t)sync_word) {
			continue;
		}
		const int64_t from = at + 32 - bit_slip;
		*rx_hdr_out = (uint8_t)stream_bits(air_bytes, bits, from, 8u);
		*rx_len_out = (uint8_t)stream_bits(air_bytes, bits, from + 8, 8u);
		*raw_len_out = id_only ? 4u : *rx_len_out;
		for (uint16_t i = 0; i < *raw_len_out; i++) {
			raw_payload_out[i] = (uint8_t)stream_bits(air_bytes, bits, from + 16 + 8 * (int64_t)i, 8u);
		}
		return true;
	}
	return false;
}
