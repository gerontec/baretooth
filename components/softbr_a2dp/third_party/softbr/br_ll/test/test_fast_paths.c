/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The per-packet work of the engine against its first, bit-by-bit versions.
 *
 * Building one encrypted 3-slot packet took up to 1.7 ms on the ESP32-C6 (sound trials 2 to 12), which is why a
 * 3-slot pair took 5 ms instead of 3.75. The CRC, the whitening, the packing and the start of E0 were written a
 * bit at a time then. The official sample data (test_bits.c, test_air.c, test_crypto.c) check the first bytes of
 * each; this file checks everything else: thousands of random packets, of every type and length, must come out bit
 * for bit as the bit-by-bit code made them. The numbers below were recorded from that code (commit f0d1581) with this
 * same file, built with clang on Windows and with gcc on Linux: both gave the same numbers.
 */
#include "br_air.h"
#include "br_fast.h"
#include "br_hop.h"
#include "br_crypto.h"
#include "br_proto.h"
#include <stdio.h>
#include <string.h>

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
		return 1; \
	} \
} while (0)

static uint32_t g_rng; /* each test starts it from its own value */

static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 17;
	g_rng ^= g_rng << 5;
	return g_rng;
}

static void rnd_bytes(uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		b[i] = (uint8_t)(rnd() & 0xFFu);
	}
}

/* FNV-1a, 64 bit. */
static uint64_t g_hash;

static void hash_start(void)
{
	g_hash = 0xCBF29CE484222325ULL;
}

static void hash_bytes(const void *p, size_t n)
{
	const uint8_t *b = (const uint8_t *)p;
	for (size_t i = 0; i < n; i++) {
		g_hash ^= b[i];
		g_hash *= 0x100000001B3ULL;
	}
}

static void hash_u32(uint32_t v)
{
	const uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
	hash_bytes(b, sizeof(b));
}

static int same(const char *what, uint64_t recorded)
{
	if (g_hash != recorded) {
		fprintf(stderr, "FAIL: %s differs from the bit-by-bit code: 0x%016llxULL, recorded 0x%016llxULL\n", what,
				(unsigned long long)g_hash, (unsigned long long)recorded);
		return 1;
	}
	return 0;
}

/* A stand-in for the cipher: any reversible change of the bytes will do for the packing. */
static void xor_cipher(void *ctx, uint8_t *buf, size_t len)
{
	uint8_t k = *(const uint8_t *)ctx;
	for (size_t i = 0; i < len; i++) {
		buf[i] ^= k;
		k = (uint8_t)(k * 29u + 7u);
	}
}

static int test_crc(void)
{
	g_rng = 0x2545F491u;
	hash_start();
	for (int i = 0; i < 3000; i++) {
		uint8_t data[244];
		const size_t len = rnd() % (sizeof(data) + 1u);
		rnd_bytes(data, len);
		hash_u32(br_crc16_compute(data, len, (uint8_t)(rnd() & 0xFFu)));
	}
	return same("CRC of 3000 random payloads", 0xCAC85C476DB9C1ADULL);
}

typedef struct {
	uint8_t  type;
	uint16_t min_body;
	uint16_t max_body;
} pkt_kind_t;

static const pkt_kind_t g_kinds[] = {
	{ BR_PKT_NULL, 0u, 0u },   { BR_PKT_POLL, 0u, 0u },   { BR_PKT_FHS, 18u, 18u }, { BR_PKT_DM1, 1u, 18u },
	{ BR_PKT_DH1, 1u, 28u },   { BR_PKT_DM3, 2u, 123u },  { BR_PKT_DH3, 2u, 185u },
};

/* Every packet type at every length, with and without a cipher, in both ways of handing it to the modem; and
 * each one read back the way the engine reads a received packet. */
static int test_packets(void)
{
	g_rng = 0x7F4A7C15u;
	hash_start();
	uint32_t built = 0, read_back = 0;
	for (int i = 0; i < 6000; i++) {
		const pkt_kind_t *k   = &g_kinds[rnd() % (sizeof(g_kinds) / sizeof(g_kinds[0]))];
		const uint64_t sw     = br_syncword_from_lap(rnd() & 0xFFFFFFu);
		const uint8_t uap     = (uint8_t)(rnd() & 0xFFu);
		const uint8_t seed    = (uint8_t)(rnd() & 0x7Fu);
		const uint16_t len    = (uint16_t)(k->min_body + rnd() % (uint32_t)(k->max_body - k->min_body + 1u));
		const br_tx_mode_t mode = (rnd() & 1u) ? BR_TX_MODE_DIRECT_AA : BR_TX_MODE_IN_PAYLOAD;
		const bool ciphered   = (k->type != BR_PKT_FHS) && (rnd() & 1u);
		uint8_t key           = (uint8_t)(rnd() & 0xFFu);
		const uint8_t key0    = key;
		/* One draw per statement: the order in which a compiler evaluates the arguments of one call, or the
		 * members of one initializer, is its own choice, and the numbers below must not depend on it. */
		br_pkt_hdr_t hdr;
		hdr.type    = k->type;
		hdr.lt_addr = (uint8_t)(rnd() & 7u);
		hdr.flow    = (uint8_t)(rnd() & 1u);
		hdr.arqn    = (uint8_t)(rnd() & 1u);
		hdr.seqn    = (uint8_t)(rnd() & 1u);
		const uint8_t chan    = (uint8_t)(rnd() % 79u);
		const uint32_t anchor = rnd();
		const int8_t slip     = (int8_t)((int)(rnd() % 3u) - 1);
		uint8_t body[190];
		rnd_bytes(body, sizeof(body));
		/* A body the receiver can take apart: the payload header carries the length. */
		if (k->type == BR_PKT_DM1 || k->type == BR_PKT_DH1) {
			(void)br_acl_hdr_pack(false, BR_LLID_L2CAP_START, 1u, (uint16_t)(len - 1u), body);
		} else if (k->type == BR_PKT_DM3 || k->type == BR_PKT_DH3) {
			(void)br_acl_hdr_pack(true, BR_LLID_L2CAP_START, 1u, (uint16_t)(len - 2u), body);
		}
		br_radio_tx_req_t tx;
		memset(&tx, 0xEE, sizeof(tx));
		const bool ok = br_air_build_packet_tx(sw, uap, seed, &hdr, body, len, ciphered ? xor_cipher : NULL,
				ciphered ? &key : NULL, chan, anchor, mode, &tx);
		hash_u32(ok ? 1u : 0u);
		if (!ok) {
			continue;
		}
		built++;
		hash_u32(tx.anchor_us);
		hash_u32(tx.lead_us);
		hash_u32(tx.duration_us);
		hash_u32(tx.chan_1mhz);
		hash_u32(tx.access_addr);
		hash_u32(tx.tx_hdr);
		hash_u32(tx.tx_len);
		hash_bytes(tx.tx_payload, sizeof(tx.tx_payload));

		uint8_t air[320];
		size_t air_bits = 0;
		if (br_air_tx_to_bitstream(&tx, air, sizeof(air), &air_bits) == 0u) {
			continue;
		}
		br_radio_rx_ind_t ind;
		memset(&ind, 0, sizeof(ind));
		uint8_t raw[256];
		memset(raw, 0, sizeof(raw));
		if (!br_air_bitstream_to_c6_rx(air, air_bits, sw, false, slip, &ind.rx_hdr, &ind.rx_len, raw, &ind.raw_len)) {
			continue;
		}
		ind.sync_matched = true;
		ind.raw_payload  = raw;
		br_rx_decoded_t dec;
		memset(&dec, 0, sizeof(dec));
		key = key0;
		const bool got = br_air_extract_rx(sw, uap, seed, false, ciphered ? xor_cipher : NULL, ciphered ? &key : NULL,
				&ind, &dec);
		hash_u32((got ? 1u : 0u) | (got && dec.hec_ok ? 2u : 0u));
		if (!got || !dec.hec_ok) {
			continue; /* a capture that ends inside the header: see below */
		}
		CHECK(dec.hdr.type == hdr.type && dec.hdr.lt_addr == hdr.lt_addr && dec.hdr.seqn == hdr.seqn &&
		      dec.hdr.arqn == hdr.arqn && dec.hdr.flow == hdr.flow, "the header comes back as it was sent");
		/* The modem takes its length byte from the sync word, so with a random address the capture can end before
		 * the packet does and the CRC fails for that reason; what matters here is that it fails or holds as it
		 * did, and that a packet whose CRC holds is the packet that was sent. */
		if (br_pkt_has_crc(hdr.type) && dec.crc_ok) {
			CHECK(dec.body_len == len && memcmp(dec.body, body, len) == 0, "the payload comes back as it was sent");
		}
		read_back++;
		hash_u32(dec.crc_ok ? 1u : 0u);
		hash_u32(dec.body_len);
		hash_bytes(dec.body, dec.body_len);
		hash_u32((uint32_t)dec.fec23_fixes | ((uint32_t)dec.fec13_flips << 16) | ((uint32_t)(uint8_t)dec.bit_slip << 24));
	}
	CHECK(built >= 5000u && read_back >= 4000u, "nearly all of the 6000 packets were built and read back");
	return same("6000 random packets, built and read back", 0xF94D7CFF6117A90FULL);
}

static int test_e0(void)
{
	g_rng = 0x1B873593u;
	hash_start();
	for (int i = 0; i < 400; i++) {
		uint8_t kc[16], addr[6], ks[244];
		rnd_bytes(kc, sizeof(kc));
		rnd_bytes(addr, sizeof(addr));
		const size_t len   = 1u + rnd() % sizeof(ks);
		const uint32_t clk = rnd() & 0x0FFFFFFFu;
		memset(ks, 0, sizeof(ks));
		br_crypto_e0_keystream(kc, addr, clk, ks, len);
		hash_bytes(ks, sizeof(ks));
	}
	return same("E0 key stream for 400 random keys, addresses and clocks", 0x37BDCE7FD7EC1764ULL);
}

/* The interrupt-time decoder and header writer (br_fast.c) against the general ones, over whole packets, cut off
 * captures and damaged ones. */
static int test_fast_isr(void)
{
	g_rng = 0x5851F42Du;
	uint32_t whole = 0, cut = 0, crc_bad = 0, hdr_set = 0;
	for (int i = 0; i < 20000; i++) {
		const pkt_kind_t *k = &g_kinds[rnd() % (sizeof(g_kinds) / sizeof(g_kinds[0]))];
		const uint64_t sw   = br_syncword_from_lap(rnd() & 0xFFFFFFu);
		const uint8_t uap   = (uint8_t)(rnd() & 0xFFu);
		const uint8_t seed  = (uint8_t)(rnd() & 0x7Fu);
		const uint16_t len  = (uint16_t)(k->min_body + rnd() % (uint32_t)(k->max_body - k->min_body + 1u));
		const bool ciphered = (k->type != BR_PKT_FHS) && (rnd() & 1u);
		uint8_t key         = (uint8_t)(rnd() & 0xFFu);
		const uint8_t key0  = key;
		br_pkt_hdr_t hdr;
		hdr.type    = k->type;
		hdr.lt_addr = (uint8_t)(rnd() & 7u);
		hdr.flow    = (uint8_t)(rnd() & 1u);
		hdr.arqn    = (uint8_t)(rnd() & 1u);
		hdr.seqn    = (uint8_t)(rnd() & 1u);
		uint8_t body[190];
		rnd_bytes(body, sizeof(body));
		if (k->type == BR_PKT_DM1 || k->type == BR_PKT_DH1) {
			(void)br_acl_hdr_pack(false, BR_LLID_L2CAP_START, 1u, (uint16_t)(len - 1u), body);
		} else if (k->type == BR_PKT_DM3 || k->type == BR_PKT_DH3) {
			(void)br_acl_hdr_pack(true, BR_LLID_L2CAP_START, 1u, (uint16_t)(len - 2u), body);
		}
		br_radio_tx_req_t tx;
		if (!br_air_build_packet_tx(sw, uap, seed, &hdr, body, len, ciphered ? xor_cipher : NULL, ciphered ? &key : NULL,
				0u, 0u, BR_TX_MODE_IN_PAYLOAD, &tx)) {
			continue;
		}

		/* the header of the packet written again with another ARQN is the packet built that way */
		br_pkt_hdr_t other = hdr;
		other.arqn ^= 1u;
		br_radio_tx_req_t want, got = tx;
		key = key0;
		CHECK(br_air_build_packet_tx(sw, uap, seed, &other, body, len, ciphered ? xor_cipher : NULL,
				ciphered ? &key : NULL, 0u, 0u, BR_TX_MODE_IN_PAYLOAD, &want), "built before, so built again");
		(void)br_fast_tx_set_header(&got, br_fast_header_white(seed), uap, &other);
		CHECK(got.tx_len == want.tx_len && memcmp(got.tx_payload, want.tx_payload, sizeof(got.tx_payload)) == 0,
				"br_fast_tx_set_header writes what br_air_build_packet_tx writes");
		hdr_set++;

		uint8_t air[320];
		size_t air_bits = 0;
		if (br_air_tx_to_bitstream(&tx, air, sizeof(air), &air_bits) == 0u) {
			continue;
		}
		if ((rnd() & 3u) == 0u) { /* up to 6 wrong bits after the correlated half of the sync word */
			for (uint32_t n = rnd() % 7u; n > 0u; n--) {
				const uint32_t at = 96u + rnd() % ((uint32_t)air_bits - 96u);
				air[at >> 3] ^= (uint8_t)(1u << (at & 7u));
			}
		}
		uint8_t raw[260];
		memset(raw, 0, sizeof(raw));
		/* the whole packet as a radio with a long enough length limit takes it, or the first part of it */
		const uint32_t after = 56u + 8u + 32u; /* bits before the sync word in the transmit buffer, its first half */
		const uint32_t full  = ((uint32_t)air_bits - after + 7u) / 8u;
		const uint32_t n     = (rnd() & 3u) ? full : 4u + rnd() % (full - 3u);
		for (uint32_t bit = 0; bit < n * 8u && after + bit < air_bits; bit++) {
			if ((air[(after + bit) >> 3] >> ((after + bit) & 7u)) & 1u) {
				raw[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
			}
		}
		br_radio_rx_ind_t ind;
		memset(&ind, 0, sizeof(ind));
		ind.sync_matched = true;
		ind.rx_hdr       = raw[0];
		ind.rx_len       = raw[1];
		ind.raw_payload  = &raw[2];
		ind.raw_len      = (uint16_t)(n - 2u);

		uint8_t ks[BR_FAST_BODY_MAX];
		memset(ks, 0, sizeof(ks));
		key = key0;
		if (ciphered) {
			xor_cipher(&key, ks, sizeof(ks));
		}
		br_fast_rx_t ctx;
		static uint32_t turn;
		if (ciphered && (++turn & 1u)) {
			/* in two goes, the second perhaps twice (the interrupt in the middle of the task's) */
			const uint8_t first = (turn & 4u) ? 32u : 0u; /* 0: nothing before the header has come */
			br_fast_rx_prepare(&ctx, sw, uap, seed, first ? ks : NULL, first);
			CHECK(ctx.mask_len == first, "mask of the first bytes");
			if (first == 0u) {
				br_fast_res_t none;
				uint8_t left[BR_FAST_BODY_MAX];
				br_fast_rx_decode(&ctx, &ind, &none, left);
				CHECK(!none.hec_ok || (br_pkt_has_crc(none.hdr.type) ? none.cut_off && !none.crc_ok : !none.cut_off),
						"a payload without a key stream asks for it");
			}
			br_fast_rx_extend(&ctx, seed, &ks[first], BR_FAST_BODY_MAX);
			if (turn & 2u) {
				ctx.mask_len = first;
				br_fast_rx_extend(&ctx, seed, &ks[first], BR_FAST_BODY_MAX);
			}
			br_fast_rx_t once;
			br_fast_rx_prepare(&once, sw, uap, seed, ks, BR_FAST_BODY_MAX);
			CHECK(ctx.mask_len == once.mask_len && memcmp(ctx.mask, once.mask, sizeof(ctx.mask)) == 0,
					"the mask in two goes is another");
		} else {
			br_fast_rx_prepare(&ctx, sw, uap, seed, ciphered ? ks : NULL, BR_FAST_BODY_MAX);
		}
		br_fast_res_t res;
		uint8_t out[BR_FAST_BODY_MAX];
		br_fast_rx_decode(&ctx, &ind, &res, out);

		br_rx_decoded_t dec;
		key = key0;
		const bool slow = br_air_extract_rx(sw, uap, seed, false, ciphered ? xor_cipher : NULL, ciphered ? &key : NULL,
				&ind, &dec) && dec.bit_slip == 0;
		if (slow && dec.hec_ok) {
			CHECK(res.hec_ok && memcmp(&res.hdr, &dec.hdr, sizeof(dec.hdr)) == 0, "the same header");
			CHECK(res.crc_ok == dec.crc_ok, "the same verdict on the CRC");
			if (dec.crc_ok && br_pkt_has_crc(hdr.type)) {
				CHECK(res.body_len == dec.body_len && memcmp(out, dec.body, dec.body_len) == 0, "the same payload");
				whole++;
			} else if (!dec.crc_ok && res.cut_off) {
				cut++; /* the general decoder calls a capture that ends early a bad CRC */
			} else if (!dec.crc_ok) {
				crc_bad++;
			}
		} else {
			CHECK(!res.crc_ok || !br_pkt_has_crc(res.hdr.type), "no payload the general decoder does not see");
		}
	}
	printf("ISR paths: %u packets, %u cut off, %u with a bad CRC, %u headers rewritten\n", (unsigned)whole, (unsigned)cut,
			(unsigned)crc_bad, (unsigned)hdr_set);
	CHECK(whole > 8000u && cut > 1000u && crc_bad > 200u && hdr_set > 15000u, "all cases were met");
	return 0;
}

/* The modem with its correlator on sync word bits 8..39 and the length byte of our addresses: the longest packets fit,
 * and read in the engine's framing exactly as from bits 0..31. 1-slot packets read from the first 40 bytes. */
static int test_long_window(void)
{
	static const struct { uint8_t type; uint16_t len; bool multi; } k[] = {
		{ BR_PKT_DH3, 185u, true }, { BR_PKT_DM3, 123u, true }, { BR_PKT_DH3, 2u, true }, { BR_PKT_DH1, 28u, false },
		{ BR_PKT_DM1, 18u, false }, { BR_PKT_POLL, 0u, false }, { BR_PKT_NULL, 0u, false },
	};
	for (uint32_t n = 0; n < 64u; n++) {
		const uint8_t mac[6] = { 0x11u, 0x22u, 0x33u, (uint8_t)n, (uint8_t)(n * 7u), (uint8_t)(n * 13u) };
		uint8_t bd[6], uap = 0;
		uint32_t lap = 0;
		uint16_t nap = 0;
		br_derive_c6_bdaddr(mac, 46u, bd);
		br_bdaddr_to_parts(bd, &lap, &uap, &nap);
		const uint64_t sw = br_syncword_from_lap(lap);
		for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
			uint8_t body[190];
			rnd_bytes(body, sizeof(body));
			if (k[i].len != 0u) {
				const uint16_t hb = k[i].multi ? 2u : 1u;
				(void)br_acl_hdr_pack(k[i].multi, BR_LLID_L2CAP_START, 1u, (uint16_t)(k[i].len - hb), body);
			}
			const br_pkt_hdr_t hdr = { .lt_addr = 1u, .type = k[i].type, .flow = 1u, .arqn = (uint8_t)(n & 1u),
			                           .seqn = (uint8_t)((n >> 1) & 1u) };
			br_radio_tx_req_t tx;
			memset(&tx, 0, sizeof(tx));
			if (!br_air_build_packet_tx(sw, uap, 0x45u, &hdr, body, k[i].len, NULL, NULL, 10u, 1000u,
					BR_TX_MODE_IN_PAYLOAD, &tx)) {
				fprintf(stderr, "FAIL long window: type %u not built\n", k[i].type);
				return 1;
			}
			uint8_t air[320];
			memset(air, 0, sizeof(air));
			size_t bits = 0, at = 0;
			(void)br_air_tx_to_bitstream(&tx, air, sizeof(air), &bits);
			#define AIR_BIT(x) (((x) < bits) ? (uint32_t)((air[(x) >> 3] >> ((x) & 7u)) & 1u) : 0u)
			for (at = 0; at + 64u <= bits; at++) { /* the sync word */
				uint64_t v = 0;
				for (uint32_t b = 0; b < 64u; b++) {
					v |= (uint64_t)AIR_BIT(at + b) << b;
				}
				if (v == sw) {
					break;
				}
			}
			uint8_t after[260];
			for (uint32_t b = 0; b < sizeof(after); b++) {
				after[b] = 0;
				for (uint32_t j = 0; j < 8u; j++) {
					after[b] = (uint8_t)(after[b] | (AIR_BIT(at + 40u + 8u * b + j) << j));
				}
			}
			br_radio_rx_ind_t ind;
			memset(&ind, 0, sizeof(ind));
			ind.sync_matched = true;
			br_long_window_frame(&ind, (uint8_t)(sw >> 32), after, k[i].multi ? (uint16_t)(after[1] + 1u) : 40u);
			if (after[1] < BR_LONG_LEN_MIN || after[1] > BR_LONG_LEN_MAX) {
				fprintf(stderr, "FAIL long window: length byte %u\n", after[1]);
				return 1;
			}
			br_fast_rx_t ctx;
			br_fast_rx_prepare(&ctx, sw, uap, 0x45u, NULL, BR_FAST_BODY_MAX);
			br_fast_res_t r, h;
			uint8_t out[BR_FAST_BODY_MAX];
			br_fast_rx_decode(&ctx, &ind, &r, out);
			const bool hok = br_fast_rx_header(&ctx, &ind, &h);
			if (!hok || h.hdr.type != k[i].type || !r.hec_ok || !r.crc_ok || r.cut_off || r.hdr.type != k[i].type ||
			    r.hdr.arqn != hdr.arqn || r.body_len != k[i].len || memcmp(out, body, k[i].len) != 0) {
				fprintf(stderr, "FAIL long window: type %u len %u (hec %d crc %d cut %d got %u)\n", k[i].type, k[i].len,
						r.hec_ok, r.crc_ok, r.cut_off, r.body_len);
				return 1;
			}
		}
	}
	printf("long window: ok\n");
	return 0;
}

int main(void)
{
	int rc = 0;
	rc |= test_fast_isr();
	rc |= test_crc();
	rc |= test_packets();
	rc |= test_e0();
	rc |= test_long_window();
	if (rc == 0) {
		printf("test_fast_paths: OK\n");
	}
	return rc;
}
