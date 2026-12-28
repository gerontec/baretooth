/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Packets, br_air.c and br_proto.c: against the specification's samples, and through the air and back with every type
 * and length, wrong bits, late bits, voice packets and FHS packets of unknown whitening. Then what is our own: device
 * addresses that the radios can receive, and where in a foreign sync word to correlate.
 */
#include "br_air.h"
#include "br_bits.h"
#include "br_hop.h"
#include "spec_util.h"

static uint64_t mirrored64(uint64_t v)
{
	uint64_t r = 0u;
	for (int i = 0; i < 64; i++) {
		r |= ((v >> i) & 1u) << (63 - i);
	}
	return r;
}

/* ---- The specification's samples ---- */

static int test_access_codes(void)
{
	for (size_t i = 0; i < COUNT(k_access); i++) {
		const uint64_t sw = br_syncword_from_lap(k_access[i].lap);
		CHECK(mirrored64(sw) == k_access[i].sync, "sync word of %06x", k_access[i].lap);
		CHECK(br_preamble4(sw) == (k_access[i].preamble == 0xAu ? 0x5u : 0xAu), "preamble of %06x", k_access[i].lap);
		CHECK(br_trailer4(sw) == (k_access[i].trailer == 0xAu ? 0x5u : 0xAu), "trailer of %06x", k_access[i].lap);
	}
	/* no two sync words are closer than 14 bits (the code's minimum distance) */
	uint64_t s = 3u;
	for (int n = 0; n < 100000; n++) {
		const uint32_t a = rnd32(&s) & 0xFFFFFFu, b = (n & 1) ? a ^ (1u << (rnd32(&s) % 24u)) : rnd32(&s) & 0xFFFFFFu;
		CHECK(a == b || __builtin_popcountll(br_syncword_from_lap(a) ^ br_syncword_from_lap(b)) >= 14, "%06x and %06x", a, b);
	}
	return 0;
}

static int test_headers(void)
{
	for (size_t i = 0; i < COUNT(k_hec); i++) {
		br_pkt_hdr_t h;
		br_pkt_hdr_unpack10(k_hec[i].header, &h);
		CHECK(br_pkt_hdr_pack10(&h) == k_hec[i].header, "header %03x and back", k_hec[i].header);
		const uint32_t v = k_hec[i].header | ((uint32_t)br_hec_compute(k_hec[i].header, k_hec[i].uap) << 10);
		uint64_t air = 0u;
		for (uint8_t g = 0; g < 3u; g++) {
			air |= (uint64_t)br_fec13_encode6((v >> (6u * g)) & 63u) << (18u * g);
		}
		CHECK(mirrored64(air) >> 10 == k_hec[i].air, "header %03x on the air", k_hec[i].header);
	}
	/* an FHS payload and the payload headers, field by field, the first at bit 0 */
	uint64_t s = 11u;
	for (int n = 0; n < 5000; n++) {
		const br_fhs_t f = { .parity34 = (((uint64_t)rnd32(&s) << 32) | rnd32(&s)) & 0x3FFFFFFFFull, .lap = rnd32(&s) & 0xFFFFFFu,
		                     .eir = (rnd32(&s) & 1u) != 0u, .sr = (uint8_t)(rnd32(&s) % 3u), .sp = (uint8_t)(rnd32(&s) & 3u),
		                     .uap = (uint8_t)rnd32(&s), .nap = (uint16_t)rnd32(&s), .class_of_device = rnd32(&s) & 0xFFFFFFu,
		                     .lt_addr = (uint8_t)(rnd32(&s) & 7u), .clk27_2 = rnd32(&s) & 0x3FFFFFFu,
		                     .page_scan_mode = (uint8_t)(rnd32(&s) & 7u) };
		const struct { uint64_t v; uint8_t bits; } field[] = {
			{ f.parity34, 34 }, { f.lap, 24 }, { f.eir, 1 }, { 0, 1 }, { f.sr, 2 }, { f.sp, 2 }, { f.uap, 8 }, { f.nap, 16 },
			{ f.class_of_device, 24 }, { f.lt_addr, 3 }, { f.clk27_2, 26 }, { f.page_scan_mode, 3 },
		};
		uint8_t out[18];
		br_fhs_pack(&f, out);
		size_t at = 0;
		for (size_t i = 0; i < COUNT(field); i++) {
			for (uint8_t b = 0; b < field[i].bits; b++, at++) {
				CHECK(bit_of(out, at) == (uint32_t)((field[i].v >> b) & 1u), "FHS field %zu, bit %u", i, b);
			}
		}
		CHECK(at == 144u, "an FHS has 144 bits");
		br_fhs_t g;
		br_fhs_unpack(out, &g);
		CHECK(g.parity34 == f.parity34 && g.lap == f.lap && g.eir == f.eir && g.sr == f.sr && g.sp == f.sp && g.uap == f.uap &&
		      g.nap == f.nap && g.class_of_device == f.class_of_device && g.lt_addr == f.lt_addr && g.clk27_2 == f.clk27_2 &&
		      g.page_scan_mode == f.page_scan_mode, "FHS and back");
	}
	for (uint32_t len = 0; len < 512u; len++) { /* a DH5, the longest without EDR, has 339 */
		for (uint8_t v = 0; v < 8u; v++) {
			for (int multi = 0; multi < 2; multi++) {
				if (!multi && len > 31u) {
					continue;
				}
				uint8_t h[2] = { 0, 0 }, llid = 9, flow = 9, size = 9;
				uint16_t got = 9;
				const uint16_t n = br_acl_hdr_pack(multi != 0, v & 3u, v >> 2, (uint16_t)len, h);
				CHECK(n == (multi ? 2u : 1u) && (h[0] | (uint32_t)h[1] << 8) == ((v & 3u) | (uint32_t)(v >> 2) << 2 | len << 3),
				      "payload header of %u bytes", len);
				CHECK(br_acl_hdr_unpack(multi != 0, h, (uint16_t)(n + len), &llid, &flow, &got, &size) && llid == (v & 3u) &&
				      flow == (v >> 2) && got == len && size == n, "and back");
				CHECK(!br_acl_hdr_unpack(multi != 0, h, (uint16_t)(n + len - 1u), &llid, &flow, &got, &size), "a byte is missing");
			}
		}
	}
	return 0;
}

/* The bits after sync word and trailer of a request: number of them, 0 when the access code is wrong */
static size_t after_access_code(const br_radio_tx_req_t *tx, uint64_t sw, uint8_t *air, size_t size, size_t *first)
{
	size_t bits = 0;
	if (br_air_tx_to_bitstream(tx, air, size, &bits) == 0u) {
		return 0u;
	}
	for (size_t at = 4u; at + 68u <= bits; at++) {
		uint32_t wrong = 0u;
		for (uint32_t i = 0; i < 64u && wrong == 0u; i++) {
			wrong = bit_of(air, at + i) ^ (uint32_t)((sw >> i) & 1u);
		}
		for (uint32_t i = 0; i < 4u; i++) {
			wrong |= bit_of(air, at - 4u + i) ^ ((uint32_t)br_preamble4(sw) >> i & 1u);
			wrong |= bit_of(air, at + 64u + i) ^ ((uint32_t)br_trailer4(sw) >> i & 1u);
		}
		if (wrong == 0u) {
			*first = at + 68u;
			return bits - *first;
		}
	}
	return 0u;
}

/* What a radio takes that found the first half of the sync word: n bytes, slip bits early */
static void take(const uint8_t *air, size_t first, size_t bits, uint32_t n, int slip, uint8_t *raw, br_radio_rx_ind_t *ind)
{
	memset(raw, 0, n);
	const size_t from = first - 36u; /* bit 32 of the sync word */
	for (uint32_t i = 0; i < 8u * n; i++) {
		const size_t at = (size_t)((long)from + (long)i - slip);
		raw[i >> 3] = (uint8_t)(raw[i >> 3] | ((at < bits ? bit_of(air, at) : 0u) << (i & 7u)));
	}
	memset(ind, 0, sizeof(*ind));
	ind->sync_matched = true;
	ind->rx_hdr       = raw[0];
	ind->rx_len       = raw[1];
	ind->raw_payload  = &raw[2];
	ind->raw_len      = (uint16_t)(n - 2u);
}

/* The two whole packets of the samples, which are not whitened: a seed of 0 is a register that stays 0. */
static int test_sample_packets(void)
{
	static const struct { uint8_t type; const char *air; } k[2] = { { BR_PKT_DH1, k_air_dh1 }, { BR_PKT_DM1, k_air_dm1 } };
	const uint64_t sw = br_syncword_from_lap(0x123456u);
	for (size_t i = 0; i < COUNT(k); i++) {
		const br_pkt_hdr_t h = { .lt_addr = 3u, .type = k[i].type, .flow = 0u, .arqn = 1u, .seqn = 0u };
		uint8_t body[6];
		CHECK(br_acl_hdr_pack(false, BR_LLID_L2CAP_START, 1u, 5u, body) == 1u, "one byte of payload header");
		for (uint8_t b = 1; b < 6u; b++) {
			body[b] = b;
		}
		for (int m = 0; m < 2; m++) {
			br_radio_tx_req_t tx;
			CHECK(br_air_build_packet_tx(sw, 0x47u, 0u, &h, body, sizeof(body), NULL, NULL, 0u, 0u,
			                             m ? BR_TX_MODE_DIRECT_AA : BR_TX_MODE_IN_PAYLOAD, &tx), "sample packet %zu", i);
			uint8_t air[300], raw[64];
			size_t first = 0;
			const size_t n = after_access_code(&tx, sw, air, sizeof(air), &first);
			CHECK(n >= strlen(k[i].air), "sample packet %zu on the air", i);
			for (size_t b = 0; b < strlen(k[i].air); b++) {
				CHECK(bit_of(air, first + b) == (uint32_t)(k[i].air[b] - '0'), "sample packet %zu, bit %zu", i, b);
			}
			br_radio_rx_ind_t ind;
			br_rx_decoded_t d;
			take(air, first, first + n, 40u, 0, raw, &ind);
			CHECK(br_air_extract_rx(sw, 0x47u, 0u, false, NULL, NULL, &ind, &d) && d.hec_ok && d.crc_ok && d.body_len == 6u &&
			      memcmp(d.body, body, 6u) == 0 && memcmp(&d.hdr, &h, sizeof(h)) == 0, "sample packet %zu and back", i);
		}
	}
	return 0;
}

/* ---- Through the air and back ---- */

/* A cipher that says how it was called: once, from the first byte of the payload on */
typedef struct {
	uint8_t key;
	size_t  len;
	int     calls;
} cipher_t;

static void toy_cipher(void *ctx, uint8_t *p, size_t len)
{
	cipher_t *const c = ctx;
	for (size_t i = 0; i < len; i++) {
		p[i] ^= (uint8_t)(c->key + 31u * i);
	}
	c->len = len;
	c->calls++;
}

static const struct { uint8_t type, least; uint16_t most; } k_kind[] = {
	{ BR_PKT_NULL, 0, 0 }, { BR_PKT_POLL, 0, 0 }, { BR_PKT_FHS, 18, 18 }, { BR_PKT_DM1, 1, 18 }, { BR_PKT_DH1, 1, 28 },
	{ BR_PKT_DM3, 2, 123 }, { BR_PKT_DH3, 2, 185 },
};

static int test_every_length(void)
{
	uint64_t s = 99u;
	uint32_t packets = 0u, late = 0u, fixed = 0u;
	for (size_t t = 0; t < COUNT(k_kind); t++) {
		const uint8_t type = k_kind[t].type;
		const uint16_t hb = br_pkt_is_multislot(type) ? 2u : 1u;
		for (uint16_t len = k_kind[t].least; len <= k_kind[t].most; len++) {
			for (int again = 0; again < 24; again++) {
				const uint64_t sw   = br_syncword_from_lap(rnd32(&s) & 0xFFFFFFu);
				const uint8_t  uap  = (uint8_t)rnd32(&s), seed = br_whiten_seed_clk(rnd32(&s) & 0xFFFFFFFu);
				const bool     direct = (again & 1) != 0, secret = (again & 2) != 0;
				const uint32_t r = rnd32(&s);
				const br_pkt_hdr_t h = { .lt_addr = (uint8_t)(r & 7u), .type = type, .flow = (uint8_t)((r >> 3) & 1u),
				                         .arqn = (uint8_t)((r >> 4) & 1u), .seqn = (uint8_t)((r >> 5) & 1u) };
				uint8_t body[190];
				rnd_fill(&s, body, sizeof(body));
				if (len != 0u && type != BR_PKT_FHS) {
					(void)br_acl_hdr_pack(hb == 2u, BR_LLID_L2CAP_START, 1u, (uint16_t)(len - hb), body);
				}
				cipher_t c = { .key = (uint8_t)rnd32(&s) };
				br_radio_tx_req_t tx;
				const bool built = br_air_build_packet_tx(sw, uap, seed, &h, body, len, secret ? toy_cipher : NULL, &c, 7u, 5000u,
				                                          direct ? BR_TX_MODE_DIRECT_AA : BR_TX_MODE_IN_PAYLOAD, &tx);
				CHECK(built, "type %u with %u bytes", type, len);
				CHECK(tx.chan_1mhz == 7u && tx.anchor_us == 5000u, "channel and slot");
				const uint32_t info = len != 0u ? len + 2u : 0u;
				CHECK(c.calls == ((secret && len != 0u) ? 1 : 0) && (c.calls == 0 || type == BR_PKT_FHS || c.len == info),
				      "the cipher sees payload and CRC, once");

				uint8_t air[320], raw[264];
				size_t first = 0;
				const size_t have = after_access_code(&tx, sw, air, sizeof(air), &first);
				const uint32_t coded = br_pkt_uses_fec23(type) ? (8u * info + 9u) / 10u * 15u : 8u * info;
				CHECK(have >= 54u + coded, "type %u, %u bytes: %zu bits after the access code", type, len, have);

				/* wrong bits that the codes correct: one of three in the header, one of 15 in the payload */
				uint32_t flips = 0u, fixes = 0u;
				if ((again & 4) != 0) {
					for (uint32_t i = 0; i < 12u; i++) {
						const size_t at = first + 3u * (rnd32(&s) % 6u + 6u * (i % 3u)) + i % 3u;
						const size_t group = (at - first) / 3u;
						const uint32_t a = bit_of(air, first + 3u * group), b = bit_of(air, first + 3u * group + 1u),
						               e = bit_of(air, first + 3u * group + 2u);
						if (a == b && b == e) {
							air[at >> 3] ^= (uint8_t)(1u << (at & 7u));
							flips++;
						}
					}
					for (uint32_t i = 0; br_pkt_uses_fec23(type) && i < coded / 15u; i++) {
						const size_t at = first + 54u + 15u * i + rnd32(&s) % 15u;
						air[at >> 3] ^= (uint8_t)(1u << (at & 7u));
						fixes++;
					}
				}
				const int slip = (again & 8) ? (int)(rnd32(&s) % 7u) - 3 : 0;
				uint32_t n = (uint32_t)((36u + 54u + coded + 7u + 3u) / 8u);
				br_radio_rx_ind_t ind;
				br_rx_decoded_t d;
				take(air, first, first + have, n < 16u ? 16u : n, slip, raw, &ind);
				cipher_t back = { .key = c.key };
				CHECK(br_air_extract_rx(sw, uap, seed, false, secret ? toy_cipher : NULL, &back, &ind, &d), "something came");
				CHECK(d.sync_ok && d.hec_ok && !d.is_id_pkt && memcmp(&d.hdr, &h, sizeof(h)) == 0 && d.bit_slip == slip,
				      "type %u, %u bytes: the header (slip %d, seen %d)", type, len, slip, d.bit_slip);
				CHECK(d.fec13_flips == flips, "%u wrong bits in the header, %u seen", flips, d.fec13_flips);
				if (type != BR_PKT_FHS || !secret) { /* an FHS is never encrypted, and is not deciphered */
					CHECK(d.crc_ok && d.body_len == len && memcmp(d.body, body, len) == 0, "type %u, %u bytes: the payload", type, len);
					CHECK(d.fec23_fixes == fixes, "%u wrong bits in the payload, %u seen", fixes, d.fec23_fixes);
				}

				/* one more wrong bit where nothing corrects it */
				if (len != 0u && !br_pkt_uses_fec23(type)) {
					const size_t at = 36u + 54u + rnd32(&s) % coded + (size_t)slip;
					raw[at >> 3] ^= (uint8_t)(1u << (at & 7u));
					back = (cipher_t){ .key = c.key };
					(void)br_air_extract_rx(sw, uap, seed, false, secret ? toy_cipher : NULL, &back, &ind, &d);
					CHECK(d.hec_ok && !d.crc_ok && d.body_len == 0u, "a wrong bit in a payload");
				}
				packets++;
				late  += slip != 0;
				fixed += (flips | fixes) != 0u;
			}
		}
	}
	printf("packets: %u through the air (%u early or late, %u with corrected bits)\n", packets, late, fixed);
	CHECK(packets > 6000u && late > 2000u && fixed > 2000u, "enough of each");
	/* more than the 255 bytes of a radio's packet: refused, and the request stays as it was */
	uint8_t big[344];
	memset(big, 0, sizeof(big));
	br_radio_tx_req_t tx, before;
	memset(&tx, 0x5A, sizeof(tx));
	before = tx;
	for (int m = 0; m < 2; m++) {
		const br_pkt_hdr_t dm5 = { .type = BR_PKT_DM5 }, dh5 = { .type = BR_PKT_DH5 };
		const br_tx_mode_t mode = m ? BR_TX_MODE_DIRECT_AA : BR_TX_MODE_IN_PAYLOAD;
		CHECK(!br_air_build_packet_tx(1u, 0u, 0u, &dm5, big, 226u, NULL, NULL, 0u, 0u, mode, &tx) &&
		      !br_air_build_packet_tx(1u, 0u, 0u, &dh5, big, 341u, NULL, NULL, 0u, 0u, mode, &tx) &&
		      memcmp(&tx, &before, sizeof(tx)) == 0, "5-slot packets do not fit");
	}
	return 0;
}

/* An ID packet ends with the sync word: the CRC the radio adds is its last 24 bits. */
static int test_id_packets(void)
{
	uint64_t s = 21u;
	for (int n = 0; n < 3000; n++) {
		const uint64_t sw = br_syncword_from_lap(rnd32(&s) & 0xFFFFFFu);
		br_radio_tx_req_t tx;
		br_air_build_id_tx(sw, 12u, 777u, BR_TX_MODE_IN_PAYLOAD, true, &tx);
		CHECK(tx.crc_preset_set && tx.chan_1mhz == 12u && tx.anchor_us == 777u, "a request with a CRC start");
		uint8_t pdu[2 + BR_RAW_BUF_MAX];
		pdu[0] = tx.tx_hdr;
		pdu[1] = tx.tx_len;
		memcpy(&pdu[2], tx.tx_payload, tx.tx_len);
		/* the radio's CRC, bit by bit */
		uint32_t reg = tx.crc_preset;
		for (size_t i = 0; i < 8u * (2u + (size_t)tx.tx_len); i++) {
			const uint32_t back = ((reg >> 23) ^ bit_of(pdu, i)) & 1u;
			reg = ((reg << 1) & 0xFFFFFFu) ^ (back ? 0x00065Bu : 0u);
		}
		CHECK(br_air_ble_crc24(tx.crc_preset, pdu, 2u + (size_t)tx.tx_len) == reg, "the radio's CRC");
		uint8_t air[64];
		size_t bits = 0;
		CHECK(br_air_tx_to_bitstream(&tx, air, sizeof(air), &bits) != 0u, "its bits");
		for (uint32_t i = 0; i < 24u; i++) {
			air[(bits + i) >> 3] = (uint8_t)((air[(bits + i) >> 3] & ~(1u << ((bits + i) & 7u))) |
			                                 (((reg >> (23u - i)) & 1u) << ((bits + i) & 7u)));
		}
		bits += 24u;
		for (uint32_t i = 0; i < 64u; i++) {
			CHECK(bit_of(air, bits - 64u + i) == (uint32_t)((sw >> i) & 1u), "the packet ends with the sync word");
		}
		for (uint32_t i = 0; i < 4u; i++) {
			CHECK(bit_of(air, bits - 68u + i) == ((uint32_t)br_preamble4(sw) >> i & 1u), "after its preamble");
		}
		/* heard: the other half of the sync word, with some bits wrong, and noise */
		const uint32_t wrong = (uint32_t)n % 5u;
		uint8_t raw[60];
		rnd_fill(&s, raw, sizeof(raw));
		uint32_t half = (uint32_t)(sw >> 32), done = 0u;
		while (done < wrong) {
			const uint32_t bit = 1u << (rnd32(&s) & 31u);
			if (((half ^ (uint32_t)(sw >> 32)) & bit) == 0u) {
				half ^= bit;
				done++;
			}
		}
		for (uint8_t i = 0; i < 4u; i++) {
			raw[i] = (uint8_t)(half >> (8u * i));
		}
		const br_radio_rx_ind_t ind = { .sync_matched = true, .rx_hdr = raw[0], .rx_len = raw[1], .raw_payload = &raw[2],
		                                .raw_len = 2u };
		br_rx_decoded_t d;
		const bool ok = br_air_extract_rx(sw, 0x12u, 0x55u, false, NULL, NULL, &ind, &d);
		CHECK(ok == (wrong <= 2u) && (!ok || (d.is_id_pkt && d.sync_ok && !d.hec_ok)), "an ID packet with %u wrong bits", wrong);
	}
	return 0;
}

/* The answer to a search: its whitening has the X of a channel, which may be unknown. And voice. */
static int test_fhs_and_voice(void)
{
	uint64_t s = 5u;
	for (int n = 0; n < 3000; n++) {
		const uint64_t sw = br_syncword_from_lap(rnd32(&s) & 0xFFFFFFu);
		const uint8_t uap = (uint8_t)rnd32(&s), x = (uint8_t)(rnd32(&s) & 31u);
		br_pkt_hdr_t h = { .type = BR_PKT_FHS };
		uint8_t body[30], air[320], raw[80];
		rnd_fill(&s, body, sizeof(body));
		br_radio_tx_req_t tx;
		br_radio_rx_ind_t ind;
		br_rx_decoded_t d;
		size_t first = 0, have;
		CHECK(br_air_build_packet_tx(sw, uap, br_whiten_seed_x(x), &h, body, 18u, NULL, NULL, 0u, 0u, BR_TX_MODE_IN_PAYLOAD, &tx),
		      "an FHS");
		have = after_access_code(&tx, sw, air, sizeof(air), &first);
		CHECK(have != 0u, "on the air");
		take(air, first, first + have, 45u, 0, raw, &ind);
		const uint8_t other = br_whiten_seed_x((uint8_t)((x + 1u + rnd32(&s) % 31u) & 31u));
		CHECK(br_air_extract_rx(sw, uap, other, true, NULL, NULL, &ind, &d) && d.hec_ok && d.crc_ok && d.body_len == 18u &&
		      memcmp(d.body, body, 18u) == 0 && d.whiten_seed_used == br_whiten_seed_x(x), "an FHS with an X nobody told us");

		/* voice: an EV3 or an HV3 of any length, encrypted or not */
		const uint8_t len = (uint8_t)(1u + rnd32(&s) % 30u), seed = br_whiten_seed_clk(rnd32(&s) & 0xFFFFFFFu);
		const bool ev3 = (n & 1) != 0, secret = (n & 2) != 0;
		cipher_t c = { .key = (uint8_t)rnd32(&s) }, back = { .key = c.key };
		h = (br_pkt_hdr_t){ .lt_addr = 2u, .type = BR_PKT_EV3, .flow = 1u, .arqn = (uint8_t)(n >> 2 & 1), .seqn = (uint8_t)(n >> 3 & 1) };
		CHECK(br_air_build_sync_tx(sw, uap, seed, &h, body, len, ev3, secret ? toy_cipher : NULL, &c, 0u, 0u,
		                           (n & 16) ? BR_TX_MODE_DIRECT_AA : BR_TX_MODE_IN_PAYLOAD, &tx), "a voice packet");
		have = after_access_code(&tx, sw, air, sizeof(air), &first);
		CHECK(have >= 54u + 8u * (len + (ev3 ? 2u : 0u)), "on the air");
		const uint32_t whole = (36u + 54u + 8u * (len + (ev3 ? 2u : 0u)) + 7u) / 8u;
		take(air, first, first + have, whole, 0, raw, &ind);
		CHECK(br_air_extract_sync(sw, uap, seed, secret ? toy_cipher : NULL, &back, &ind, len, ev3, &d) && d.hec_ok && d.crc_ok &&
		      d.body_len == len && memcmp(d.body, body, len) == 0 && memcmp(&d.hdr, &h, sizeof(h)) == 0, "voice, %u bytes", len);
		CHECK(!secret || (c.calls == 1 && c.len == (size_t)len + (ev3 ? 2u : 0u)), "encrypted with its CRC");
		ind.raw_len = (uint16_t)(ind.raw_len - 2u);
		back = (cipher_t){ .key = c.key };
		(void)br_air_extract_sync(sw, uap, seed, secret ? toy_cipher : NULL, &back, &ind, len, ev3, &d);
		CHECK(!d.crc_ok, "cut off");
	}
	return 0;
}

#if SOFTBR_WITH_SECURE_CONNECTIONS
/* With a MIC the longest payloads are 4 bytes longer, and come back as they are. */
static int test_mic(void)
{
	uint64_t s = 8u;
	static const struct { uint8_t type; uint16_t most; } k[] = { { BR_PKT_DM1, 18 + 4 }, { BR_PKT_DH1, 28 + 4 }, { BR_PKT_DH3, 185 + 4 } };
	for (int n = 0; n < 3000; n++) {
		const size_t i = rnd32(&s) % COUNT(k);
		const uint16_t hb = br_pkt_is_multislot(k[i].type) ? 2u : 1u, least = (uint16_t)(hb + 4u);
		const uint16_t len = (uint16_t)(n < 100 ? k[i].most : least + rnd32(&s) % (uint32_t)(k[i].most - least + 1u));
		if (k[i].type == BR_PKT_DM1 && len > 18u) {
			continue; /* a DM1 has 17 bytes in all */
		}
		const uint64_t sw = br_syncword_from_lap(rnd32(&s) & 0xFFFFFFu);
		const uint8_t uap = (uint8_t)rnd32(&s), seed = br_whiten_seed_clk(rnd32(&s) & 0xFFFFFFFu);
		const br_pkt_hdr_t h = { .lt_addr = 1u, .type = k[i].type, .flow = 1u };
		uint8_t body[200], air[320], raw[264];
		rnd_fill(&s, body, sizeof(body));
		(void)br_acl_hdr_pack(hb == 2u, BR_LLID_L2CAP_START, 1u, (uint16_t)(len - hb - 4u), body); /* the length without the MIC */
		br_radio_tx_req_t tx;
		CHECK(br_air_build_packet_tx(sw, uap, seed, &h, body, len, NULL, NULL, 0u, 0u, BR_TX_MODE_IN_PAYLOAD, &tx),
		      "type %u, %u bytes with the MIC", k[i].type, len);
		size_t first = 0;
		const size_t have = after_access_code(&tx, sw, air, sizeof(air), &first);
		br_radio_rx_ind_t ind;
		br_rx_decoded_t d;
		take(air, first, first + have, (uint32_t)(36u + have + 7u) / 8u, 0, raw, &ind);
		CHECK(br_air_extract_rx_mic(sw, uap, seed, &ind, &d) && d.hec_ok && d.crc_ok && d.body_len == len &&
		      memcmp(d.body, body, len) == 0, "type %u, %u bytes with the MIC and back", k[i].type, len);
	}
	return 0;
}
#endif

/* ---- Addresses and offsets for these radios ---- */

static int test_own_addresses(void)
{
	/* Both windows, for boards of one maker (the first three bytes are the same): lengths, access addresses, not the
	 * inquiry LAPs, and LAPs of their own (they were all the same before 2026-12-16) */
	static uint8_t seen[1u << 16];
	memset(seen, 0, sizeof(seen));
	uint32_t distinct = 0;
	for (uint32_t n = 0; n < 4000u; n++) {
		const uint8_t mac[6] = {0xAA, 0xBB, 0xCC, (uint8_t)(n >> 8), (uint8_t)n, (uint8_t)(n * 2u)};
		uint8_t bd[6], uap = 0;
		uint32_t lap = 0;
		uint16_t nap = 0;
		br_derive_c6_bdaddr(mac, 46u, bd);
		br_bdaddr_to_parts(bd, &lap, &uap, &nap);
		const uint64_t sw = br_syncword_from_lap(lap);
		const uint8_t l1 = (uint8_t)(sw >> 40), l2 = (uint8_t)(sw >> 48);
		CHECK(l1 == 46u, "short length byte");
		CHECK(l2 >= BR_LONG_LEN_MIN && l2 <= BR_LONG_LEN_MAX && br_lap_takes_3slot(lap), "long length byte");
		CHECK(br_access_addr_quality_ok((uint32_t)sw) && br_access_addr_quality_ok((uint32_t)(sw >> 8)),
		      "access address rules in both windows");
		CHECK((lap & 0xFFFFC0u) != 0x9E8B00u, "not an inquiry LAP");
		CHECK((nap & 0x0300u) == 0x0200u, "locally administered, not multicast");
		const uint32_t f = (lap & 0x3Fu) | (((lap >> 14) & 7u) << 6) | ((lap >> 22) << 9);
		distinct += seen[f] ? 0u : 1u;
		seen[f] = 1u;
	}
	/* with room for a MIC a quarter of them is left (br_derive_c6_bdaddr) */
	CHECK(distinct > (SOFTBR_WITH_SECURE_CONNECTIONS ? 250u : 1000u), "LAPs spread over the usable ones");
	CHECK(!br_lap_takes_3slot(BR_LAP_GIAC) && !br_lap_takes_3slot(0x954B80u), "other LAPs stay with 1-slot packets");
	return 0;
}

/* The offsets of the access address for any central (br_pick_offsets) and the bytes moved
 * back from them (br_frame_from_offset). */
static uint32_t lcg(uint32_t *x)
{
	*x = *x * 1664525u + 1013904223u;
	return *x >> 8;
}

static int test_offsets_for_any_central(void)
{
	/* our own addresses: bits 8..39 for 3-slot windows and 0..31 for 1-slot ones, nothing cut, as before */
	for (uint32_t i = 0; i < 4000u; i++) {
		const uint8_t mac[6] = { 0x24u, 0x0Au, 0xC4u, (uint8_t)i, (uint8_t)(i >> 8), (uint8_t)(i * 7u) };
		uint8_t bd[6];
		br_derive_c6_bdaddr(mac, 46u, bd);
		const uint32_t lap = (uint32_t)bd[0] | ((uint32_t)bd[1] << 8) | ((uint32_t)bd[2] << 16);
		br_offsets_t o;
		br_pick_offsets(br_syncword_from_lap(lap), &o);
		CHECK(o.has_long && o.k_long == 8u && !o.cut_long && o.k_short == 0u && o.len_short == 46u && !o.cut_short &&
		      o.short_ok, "our own addresses keep offsets 8 and 0");
	}
	/* the length byte at every offset against the air: sync word, then its trailer (br_trailer4) */
	{
		uint32_t y = 777u;
		for (int n = 0; n < 1000; n++) {
			const uint64_t sw = ((uint64_t)lcg(&y) << 40) ^ ((uint64_t)lcg(&y) << 16) ^ lcg(&y);
			const uint64_t tr = br_trailer4(sw);
			for (uint8_t k = 0; k <= BR_OFFSET_MAX; k++) {
				uint8_t v = 0u;
				for (uint8_t i = 0; i < 8u; i++) {
					const uint32_t t = 40u + k + i;
					const uint32_t b = (t < 64u) ? (uint32_t)((sw >> t) & 1u) : (uint32_t)((tr >> (t - 64u)) & 1u);
					v |= (uint8_t)(b << i);
				}
				CHECK(br_offset_len(sw, k) == v, "length byte with the trailer");
			}
		}
	}
	/* the bytes moved back: against a bit-by-bit reference, every offset */
	uint32_t x = 12345u;
	for (int n = 0; n < 2000; n++) {
		const uint64_t sw = ((uint64_t)lcg(&x) << 40) ^ ((uint64_t)lcg(&x) << 16) ^ lcg(&x);
		const uint8_t k = (uint8_t)(lcg(&x) % (BR_OFFSET_MAX + 1u));
		uint8_t stream[100], q[80], out[90], ref[90];
		for (size_t i = 0; i < sizeof(stream); i++) {
			stream[i] = (uint8_t)lcg(&x);
		}
		/* the air from sync word bit 32 on: the rest of the sync word, then stream */
		for (uint32_t t = 0; t < 8u * sizeof(ref); t++) {
			const uint32_t b = (t < 32u) ? (uint32_t)((sw >> (32u + t)) & 1u)
			                             : (uint32_t)((stream[(t - 32u) >> 3] >> ((t - 32u) & 7u)) & 1u);
			if ((t & 7u) == 0u) {
				ref[t >> 3] = 0u;
			}
			ref[t >> 3] |= (uint8_t)(b << (t & 7u));
		}
		/* what the modem gives with the access address at offset k: the air from bit k + 32 on */
		for (uint32_t i = 0; i < sizeof(q); i++) {
			uint8_t v = 0u;
			for (uint32_t j = 0; j < 8u; j++) {
				const uint32_t t = k + 8u * i + j;
				v |= (uint8_t)(((ref[t >> 3] >> (t & 7u)) & 1u) << j);
			}
			q[i] = v;
		}
		const uint16_t m = br_frame_from_offset(sw, k, q, 70u, out, sizeof(out));
		CHECK(m >= 70u, "bytes moved back");
		CHECK(memcmp(out, ref, 70u) == 0, "bytes moved back match the air");
	}

	/* foreign centrals: a sample of LAPs, the share that gets 3-slot packets */
	uint32_t has_long = 0, cut_long = 0, short_ok = 0, cut_short = 0, total = 0;
	for (uint32_t lap = 0; lap < (1u << 24); lap += 251u) {
		br_offsets_t o;
		br_pick_offsets(br_syncword_from_lap(lap), &o);
		total++;
		has_long += o.has_long;
		cut_long += o.has_long && o.cut_long;
		short_ok += o.short_ok;
		cut_short += o.cut_short;
		CHECK(!o.has_long || o.len_long >= BR_LONG_LEN_MIN, "long length");
		CHECK(o.k_long <= BR_OFFSET_MAX && o.k_short <= BR_OFFSET_MAX, "offsets in range");
	}
	printf("offsets, %u LAPs: 3-slot %.2f %% (cut %.2f %%), 1-slot whole %.2f %% (early look %.2f %%)\n", total,
	       100.0 * has_long / total, 100.0 * cut_long / total, 100.0 * short_ok / total, 100.0 * cut_short / total);
	CHECK(has_long * 100u > total * 90u, "most centrals get 3-slot packets");
	return 0;
}

/* Most answers of a stream are a NULL or a POLL, and br_air_extract_rx has a short way for them. The long way is what
 * br_air_extract_sync takes for a packet that is no voice: both must say the same, whatever bits are wrong. */
static int test_short_answers(void)
{
	uint32_t rnd = 12345u, taken = 0u, refused = 0u;
	for (uint32_t n = 0; n < 20000u; n++) {
		const uint32_t lap = (lcg(&rnd) >> 8) & 0xFFFFFFu;
		const uint8_t  uap = (uint8_t)(lcg(&rnd) >> 13);
		const uint64_t sw  = br_syncword_from_lap(lap);
		const uint8_t  seed = br_whiten_seed_clk(lcg(&rnd) & 0x0FFFFFFFu);
		const uint32_t v = lcg(&rnd) >> 9;
		br_pkt_hdr_t h = {.lt_addr = (uint8_t)(v & 7u), .type = (v & 8u) ? BR_PKT_POLL : BR_PKT_NULL,
		                  .flow = (uint8_t)((v >> 4) & 1u), .arqn = (uint8_t)((v >> 5) & 1u),
		                  .seqn = (uint8_t)((v >> 6) & 1u)};
		br_radio_tx_req_t tx;
		CHECK(br_air_build_packet_tx(sw, uap, seed, &h, NULL, 0u, NULL, NULL, 5u, 1000u, BR_TX_MODE_IN_PAYLOAD, &tx),
		      "build a NULL or a POLL");
		uint8_t air[256], rxh = 0, rxl = 0, raw[256];
		size_t  air_bits = 0;
		uint16_t raw_len = 0;
		CHECK(br_air_tx_to_bitstream(&tx, air, sizeof(air), &air_bits) > 0u, "its bits");
		CHECK(br_air_bitstream_to_c6_rx(air, air_bits, sw, false, (int8_t)((v >> 7) % 8u == 0u ? 1 : 0), &rxh, &rxl, raw,
		                                &raw_len), "received");
		/* bits lost: none to three of the sync word's second half, none to eleven of the header */
		for (uint32_t k = (v >> 10) & 3u; k > 0u; k--) {
			raw[(lcg(&rnd) >> 11) & 1u] ^= (uint8_t)(1u << ((lcg(&rnd) >> 12) & 7u));
		}
		for (uint32_t k = ((v >> 12) & 3u) == 3u ? (v >> 14) % 12u : 0u; k > 0u; k--) {
			const uint32_t b = 20u + (lcg(&rnd) >> 10) % 54u;
			raw[b >> 3] ^= (uint8_t)(1u << (b & 7u));
		}
		const br_radio_rx_ind_t ind = {.sync_matched = true, .rx_hdr = rxh, .rx_len = rxl,
		                               .raw_len = (uint16_t)((v >> 18) % 16u == 0u ? 9u : raw_len), .raw_payload = raw};
		br_rx_decoded_t a, b;
		const bool ok_a = br_air_extract_rx(sw, uap, seed, false, NULL, NULL, &ind, &a);
		const bool ok_b = br_air_extract_sync(sw, uap, seed, NULL, NULL, &ind, 10u, false, &b);
		CHECK(ok_a == ok_b && memcmp(&a, &b, sizeof(a)) == 0, "the short way says what the long one says");
		taken   += ok_a ? 1u : 0u;
		refused += ok_a ? 0u : 1u;
	}
	CHECK(taken > 10000u && refused > 500u, "both kinds came up");
	return 0;
}

int main(void)
{
	if (test_access_codes() != 0 || test_headers() != 0 || test_sample_packets() != 0 || test_every_length() != 0 ||
	    test_id_packets() != 0 || test_fhs_and_voice() != 0) {
		return 1;
	}
#if SOFTBR_WITH_SECURE_CONNECTIONS
	if (test_mic() != 0) {
		return 1;
	}
#endif
	if (test_own_addresses() != 0 || test_offsets_for_any_central() != 0 || test_short_answers() != 0) {
		return 1;
	}
	printf("test_air PASS\n");
	return 0;
}
