/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AES-CCM on the link (Core Spec Vol 2 Part H 9): packets with a MIC through both decoders, as long as the modems let them
 * be, the packet counters, wrong MICs, and the day counter of voice. The ciphers have a test of their own (test_secure).
 */
#include "br_engine_int.h"

#include <stdio.h>
#include <string.h>

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
		return 1; \
	} \
} while (0)

static uint32_t g_now, g_mic, g_mic_n;

static int  m_tx(void *ctx, const br_radio_tx_req_t *tx) { (void)ctx; (void)tx; return 0; }
static int  m_rx(void *ctx, const br_radio_rx_req_t *rx) { (void)ctx; (void)rx; return 0; }
static int  m_tx_rx(void *ctx, const br_radio_tx_req_t *tx, const br_radio_rx_req_t *rx) { (void)ctx; (void)tx; (void)rx; return 0; }
static void m_void(void *ctx) { (void)ctx; }
static void m_caps(void *ctx, br_radio_caps_t *out) { (void)ctx; out->sched_lead_us = 200u; out->max_pipelined_slots = 4u; }
static uint32_t m_now(void *ctx) { (void)ctx; return g_now; }
static void m_rand(void *ctx, uint8_t *b, uint16_t n) { (void)ctx; memset(b, 0x42, n); }
static void m_timer(void *ctx, uint32_t d) { (void)ctx; (void)d; }
static void m_host(void *ctx, const uint8_t *h4, uint16_t len)
{
	(void)ctx;
	if (len >= 11u && h4[1] == BR_HCI_EVT_VENDOR && h4[7] == BR_VSEVT_MIC_FAILED) {
		g_mic++;
		g_mic_n = h4[10];
	}
}

static uint64_t g_mem[2][32768u / 8u];
static const uint8_t k_key[16] = { 0x10u, 0x32u, 0x54u, 0x76u, 0x98u, 0xBAu, 0xDCu, 0xFEu, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u };
static const uint8_t k_iv[8]   = { 0xA0u, 0xA1u, 0xA2u, 0xA3u, 0xA4u, 0xA5u, 0xA6u, 0xA7u };

static br_engine_t *linked(int n, bool periph)
{
	static const br_platform_ops_t ops = {
		.schedule_tx = m_tx, .schedule_rx = m_rx, .schedule_tx_rx = m_tx_rx, .cancel_all = m_void, .radio_caps = m_caps,
		.hci_to_host = m_host, .now_us = m_now, .random = m_rand, .timer_start = m_timer, .timer_stop = m_void,
	};
	static const uint8_t seed[6] = { 0x24, 0x6F, 0x28, 0xAA, 0xBB, 0xCC };
	g_now = 10000u;
	br_engine_t *e = br_engine_init(g_mem[n], sizeof(g_mem[n]), &ops, seed);
	br_i_link_fields_init(e);
	e->state    = BR_STATE_CONNECTED;
	e->is_slave = periph;
	e->lt_addr  = 1u;
	return e;
}

static void vendor(br_engine_t *e, uint8_t sub, const uint8_t *arg, uint8_t n)
{
	uint8_t h4[64] = { 0x01u, 0x31u, 0xFCu, (uint8_t)(7u + n), 'B', 'R', 'C', '6', sub, 0x00u, 0x0Bu };
	memcpy(&h4[11], arg, n);
	(void)br_engine_hci_from_host(e, h4, (uint16_t)(11u + n));
}

/* The keys as the host gives them: the 8 more bytes make it AES-CCM */
static void start(br_engine_t *c, br_engine_t *p, bool ccm)
{
	uint8_t a[40] = { 0u };
	memcpy(&a[16], k_key, 16u);
	memcpy(&a[32], k_iv, 8u);
	vendor(c, BR_VS_START_ENC, a, ccm ? 40u : 32u);
	uint8_t b[25] = { 1u };
	memcpy(&b[1], k_key, 16u);
	memcpy(&b[17], k_iv, 8u);
	vendor(p, BR_VS_SLAVE_ENC, b, ccm ? 25u : 17u);
}

#define SW  0x4E7A1C5538F2D96BULL
#define UAP 0x47u

/* A packet from the air, `raw` bytes behind the modem's length byte */
static void on_air(const br_radio_tx_req_t *tx, uint16_t raw, uint8_t *buf, br_radio_rx_ind_t *ind)
{
	uint8_t bits[400];
	size_t n = 0u;
	memset(bits, 0, sizeof(bits));
	memset(ind, 0, sizeof(*ind));
	(void)br_air_tx_to_bitstream(tx, bits, sizeof(bits), &n);
	(void)br_air_bitstream_to_c6_rx(bits, n, SW, false, 0, &ind->rx_hdr, &ind->rx_len, buf, &ind->raw_len);
	/* the modem takes as many bytes as its length byte says, of the packet and of what is on the air after it */
	uint8_t all[300];
	size_t p = 0u;
	while (p + 32u < n) {
		uint32_t w = 0u;
		for (unsigned i = 0u; i < 32u; i++) {
			w |= (uint32_t)((bits[(p + i) >> 3] >> ((p + i) & 7u)) & 1u) << i;
		}
		if (w == (uint32_t)SW) {
			break;
		}
		p++;
	}
	for (uint16_t i = 0u; i < raw; i++) {
		uint8_t v = 0u;
		for (unsigned j = 0u; j < 8u; j++) {
			const size_t at = p + 48u + 8u * i + j;
			v = (uint8_t)(v | (((at < n ? bits[at >> 3] >> (at & 7u) : (uint8_t)(at * 5u >> 2)) & 1u) << j));
		}
		all[i] = v;
	}
	memcpy(buf, all, raw);
	ind->raw_len     = raw;
	ind->raw_payload = buf;
}

static const struct { uint8_t type; uint16_t most, raw; } k_types[] = {
	{ BR_PKT_DM1, 17u, BR_RX_LEN_1SLOT_MIC }, { BR_PKT_DH1, 27u, BR_RX_LEN_1SLOT_MIC },
	{ BR_PKT_DM3, 121u, BR_RX_LEN_3SLOT_MIC }, { BR_PKT_DH3, 183u, BR_RX_LEN_3SLOT_MIC },
};

/* Every type and length through both decoders, with the reception cut where the engine's max_len does. */
static int lengths(void)
{
	br_engine_t *c = linked(0, false), *p = linked(1, true);
	start(c, p, true);
	CHECK(BR_CCM(c) && BR_CCM(p) && p->enc_rx_on && p->enc_tx_on && c->enc_rx_on, "AES-CCM from the longer commands");
	uint32_t packets = 0u;
	for (unsigned t = 0u; t < 4u; t++) {
		const uint8_t type = k_types[t].type;
		for (uint16_t n = 0u; n <= k_types[t].most; n++) {
			uint8_t body[240], plain[240], raw[300], got[256];
			const uint16_t hb = br_acl_hdr_pack(br_pkt_is_multislot(type), BR_LLID_L2CAP_START, 1u, n, body);
			for (uint16_t i = 0u; i < n; i++) {
				body[hb + i] = (uint8_t)(i * 7u + n);
			}
			memcpy(plain, body, sizeof(plain));
			const br_pkt_hdr_t hdr = { .lt_addr = 1u, .type = type, .flow = 1u, .arqn = 1u, .seqn = (uint8_t)(n & 1u) };
			br_engine_t *from = (n & 2u) ? p : c, *to = (n & 2u) ? c : p;
			const uint16_t len = br_i_seal(from, &hdr, body, (uint16_t)(hb + n), false);
			CHECK(len == hb + n + 4u && memcmp(body, plain, hb) == 0, "the MIC behind it, the payload header in clear");
			CHECK(n < 4u || memcmp(&body[hb], &plain[hb], n) != 0, "encrypted");
			br_radio_tx_req_t tx;
			CHECK(br_air_build_packet_tx(SW, UAP, 0x55u, &hdr, body, len, NULL, NULL, 11u, 1000u, 0, &tx), "built");
			br_radio_rx_ind_t ind;
			on_air(&tx, k_types[t].raw, raw, &ind);
			ind.sync_matched = true;

			br_rx_decoded_t dec;
			CHECK(br_air_extract_rx_mic(SW, UAP, 0x55u, &ind, &dec) && dec.hec_ok && dec.crc_ok, "the central's decoder");
			CHECK(dec.body_len == len && memcmp(dec.body, body, len) == 0, "all of it");
			br_fast_rx_t f;
			br_fast_res_t r;
			br_fast_rx_prepare(&f, SW, UAP, 0x55u, NULL, br_pkt_is_multislot(type) ? BR_FAST_BODY_MAX : 36u);
			br_fast_rx_decode(&f, &ind, &r, got);
			CHECK(!r.crc_ok, "without the MIC the CRC is somewhere else");
			f.mic = true;
			br_fast_rx_decode(&f, &ind, &r, got);
			CHECK(r.hec_ok && r.crc_ok && !r.cut_off && r.body_len == len, "the peripheral's decoder");
			CHECK(memcmp(got, body, len) == 0, "all of it there too");

			/* DM: a wrong bit in each block is put right, in the last one if all of it was received */
			if (type == BR_PKT_DM1 || type == BR_PKT_DM3) {
				const uint32_t info = (uint32_t)(len + 2u) * 8u;
				for (uint32_t blk = 0u; blk < (info + 9u) / 10u; blk++) {
					const uint32_t at = 122u - 48u + blk * 15u + (blk * 7u + n) % (blk * 10u + 10u > info ? info % 10u : 15u);
					if ((at >> 3) >= ind.raw_len) {
						continue;
					}
					raw[at >> 3] ^= (uint8_t)(1u << (at & 7u));
					const bool whole = 122u - 48u + (blk + 1u) * 15u <= ind.raw_len * 8u;
					br_fast_rx_decode(&f, &ind, &r, got);
					const bool ok = br_air_extract_rx_mic(SW, UAP, 0x55u, &ind, &dec) && dec.crc_ok;
					raw[at >> 3] ^= (uint8_t)(1u << (at & 7u));
					CHECK(!whole || (r.crc_ok && memcmp(got, body, len) == 0), "a wrong bit put right (peripheral)");
					CHECK(!whole || (ok && memcmp(dec.body, body, len) == 0), "a wrong bit put right (central)");
					CHECK(whole || (!r.crc_ok && !ok), "in a block without its end it is not");
				}
			}

			uint16_t m = r.body_len;
			memcpy(got, body, len);
			m = len;
			from->ccm.tx_count++;
			CHECK(br_i_open(to, &hdr, got, &m) && m == hb + n && memcmp(got, plain, hb + n) == 0, "opened");
			packets++;
		}
	}
	CHECK(packets == 18u + 28u + 122u + 184u, "all lengths");
	CHECK(c->ccm.tx_count == p->ccm.rx_count && p->ccm.tx_count == c->ccm.rx_count &&
	      c->ccm.tx_count + p->ccm.tx_count == packets, "each counted once");
	return 0;
}

/* One sealed packet of `from`; what it holds is in g_body */
static uint8_t g_body[64];
static uint16_t sealed(br_engine_t *from, uint8_t mark, bool next)
{
	const br_pkt_hdr_t hdr = { .lt_addr = 1u, .type = BR_PKT_DH1 };
	const uint16_t hb = br_acl_hdr_pack(false, BR_LLID_L2CAP_START, 1u, 10u, g_body);
	memset(&g_body[hb], mark, 10u);
	return br_i_seal(from, &hdr, g_body, (uint16_t)(hb + 10u), next);
}

static bool opens(br_engine_t *to, const uint8_t *body, uint16_t len, uint8_t mark)
{
	const br_pkt_hdr_t hdr = { .lt_addr = 1u, .type = BR_PKT_DH1 };
	uint8_t b[64];
	memcpy(b, body, sizeof(b));
	return br_i_open(to, &hdr, b, &len) && len == 11u && b[1] == mark && b[10] == mark;
}

static int counters(void)
{
	br_engine_t *c = linked(0, false), *p = linked(1, true);
	start(c, p, true);
	uint8_t first[64], again[64];
	uint16_t n = sealed(c, 0x11u, false);
	memcpy(first, g_body, sizeof(first));
	(void)sealed(c, 0x11u, false);
	CHECK(memcmp(first, g_body, n) == 0 && c->ccm.sealed && c->ccm.tx_count == 0u, "sent again it is the same packet");
	/* the packet after it, made while it is in flight */
	(void)sealed(c, 0x22u, true);
	memcpy(again, g_body, sizeof(again));
	br_i_process_acl_ack(c);
	CHECK(c->ccm.tx_count == 1u && !c->ccm.sealed, "acknowledged: counted");
	br_i_process_acl_ack(c);
	CHECK(c->ccm.tx_count == 1u, "once");
	(void)sealed(c, 0x22u, false);
	CHECK(memcmp(again, g_body, n) == 0, "and the same as made ahead");

	CHECK(opens(p, first, n, 0x11u) && p->ccm.rx_count == 1u, "the first one");
	CHECK(!opens(p, first, n, 0x11u), "not a second time");
	CHECK(opens(p, again, n, 0x22u) && p->ccm.rx_count == 2u, "the second one");
	CHECK(!opens(p, again, n, 0x22u) && !opens(p, first, n, 0x11u) && p->ccm.rx_count == 2u, "none again");

	/* its own packet sent back to it */
	c = linked(0, false);
	br_engine_t *q = linked(1, true);
	start(c, q, true);
	n = sealed(c, 0x33u, false);
	CHECK(!opens(c, g_body, n, 0x33u) && c->ccm.rx_count == 0u, "not from the peer");

	/* The peer's first packet came in clear, our acknowledgement was lost, and it was sent again encrypted: it has counted */
	n = sealed(c, 0x44u, true);
	CHECK(opens(q, g_body, n, 0x44u) && q->ccm.rx_count == 2u, "the second one first");
	c->ccm.tx_count = 3u;
	n = sealed(c, 0x55u, false);
	CHECK(!opens(q, g_body, n, 0x55u), "but only at the start");
	c->ccm.tx_count = 2u;
	n = sealed(c, 0x55u, false);
	CHECK(opens(q, g_body, n, 0x55u), "in order again");

	/* too short for a MIC, or nothing at all */
	const br_pkt_hdr_t hdr = { .lt_addr = 1u, .type = BR_PKT_DM3 };
	uint8_t b[8] = { 0u };
	uint16_t m = 5u;
	CHECK(!br_i_open(q, &hdr, b, &m), "two header bytes and three of a MIC");
	m = 0u;
	CHECK(!br_i_open(q, &hdr, b, &m), "nothing");
	return 0;
}

/* "The third authentication failure shall initiate an encryption key refresh", one more ends the link (9.5) */
static int wrong_mics(bool periph)
{
	br_engine_t *e = linked(0, periph), *o = linked(1, !periph);
	start(periph ? o : e, periph ? e : o, true);
	g_mic = g_mic_n = 0u;
	for (uint32_t i = 1u; i <= 3u; i++) {
		br_i_mic_failed(e);
		CHECK(g_mic == i && g_mic_n == i && e->detach == BR_DETACH_NONE, "reported, and the link goes on");
	}
	CHECK(e->ccm.rx_count == (periph ? 3u : 0u), "a peripheral has acknowledged them, a central has not");
	/* a new key: counted from the start */
	e->l2cap_paused_for_enc = o->l2cap_paused_for_enc = false;
	start(periph ? o : e, periph ? e : o, true);
	CHECK(BR_CCM(e) && e->ccm.mic_fails == 0u && e->ccm.rx_count == 0u, "a new key");
	return 0;
}

static int fourth(void)
{
	br_engine_t *e = linked(0, true), *o = linked(1, false);
	start(o, e, true);
	for (uint32_t i = 0u; i < 4u; i++) {
		CHECK(e->detach == BR_DETACH_NONE, "not before the fourth");
		br_i_mic_failed(e);
	}
	CHECK(e->detach != BR_DETACH_NONE && e->detach_reason == 0x0Eu, "Connection Rejected Due to Security Reasons");
	return 0;
}

static int days(void)
{
	br_engine_t *e = linked(0, true), *o = linked(1, false);
	start(o, e, true);
	uint8_t a[BR_SCO_KS_BYTES], b[BR_SCO_KS_BYTES];
	/* "initialized to 1 if CLK27 in the first clock format nonce is 0 and initialization procedure 2 is used" */
	for (unsigned i = 0u; i < 4u; i++) {
		e->ccm.day_on = false;
		e->sco.init2  = (i & 1u) != 0u;
		br_i_voice_ks(e, (i & 2u) ? 0x0FFFFF00u : 0x100u, 30u, a);
		CHECK(e->ccm.day == (i == 1u ? 1u : 0u), "the first day");
		CHECK(a[29] != 0u || a[28] != 0u, "all 30 bytes");
		CHECK(a[30] == 0u && a[31] == 0u, "the CRC stays in clear");
	}
	/* it is the end of day 0 now; a slot queued ahead is in the next one, one asked for late still in the old one */
	br_i_voice_ks(e, 0x0FFFFFF0u, 30u, a);
	CHECK(br_i_ccm_day(e, 0x0FFFFFFCu) == 0u && br_i_ccm_day(e, 0x10000004u) == 1u, "midnight");
	CHECK(br_i_ccm_day(e, 0x0FFFFFF0u) == 0u && br_i_ccm_day(e, 0x00000008u) == 1u, "back and forth");
	br_i_voice_ks(e, 0x0FFFFFF0u, 30u, b);
	CHECK(memcmp(a, b, sizeof(a)) == 0, "the same slot, the same key stream");
	for (uint32_t d = 1u; d <= 2050u; d++) {
		for (uint32_t q = 0u; q < 4u; q++) {
			CHECK(br_i_ccm_day(e, 0x01000000u + q * 0x04000000u) == (d & 0x7FFu), "11 bits of days");
		}
		CHECK(br_i_ccm_day(e, 0x0FFFFFFFu) == (d & 0x7FFu), "until midnight");
		CHECK(br_i_ccm_day(e, 0x00000010u) == ((d + 1u) & 0x7FFu), "after it");
	}
	/* E0: as before */
	start(o, e, false);
	return 0;
}

/* A stop and a start with E0 in between: nothing of AES stays */
static int off_and_other(void)
{
	br_engine_t *e = linked(0, true), *o = linked(1, false);
	start(o, e, true);
	const uint8_t off[17] = { 0u };
	(void)sealed(e, 1u, false);
	vendor(e, BR_VS_SLAVE_ENC, off, 17u);
	CHECK(!e->enc_tx_on, "off");
	uint8_t on[17] = { 1u };
	memcpy(&on[1], k_key, 16u);
	vendor(e, BR_VS_SLAVE_ENC, on, 17u);
	CHECK(e->enc_tx_on && !BR_CCM(e), "E0 with the short command");
	return 0;
}

/* The offsets for the access address: long enough for a packet with a MIC up to its payload's last bit */
static int offsets(void)
{
	uint32_t longs = 0u, n = 0u;
	for (uint32_t lap = 5u; lap < 0x1000000u; lap += 9973u) {
		const uint64_t sw = br_syncword_from_lap(lap);
		br_offsets_t o, m, x;
		br_pick_offsets(sw, &o);
		br_pick_offsets_mic(sw, &m);
		br_pick_offsets_for(sw, BR_RX_LEN_3SLOT_MIC, &x);
		CHECK(memcmp(&m, &x, sizeof(m)) == 0, "a window of 203 bytes asks for them");
		br_pick_offsets_for(sw, BR_RX_LEN_3SLOT, &x);
		CHECK(memcmp(&o, &x, sizeof(o)) == 0, "one of 197 does not");
		/* in bits from the sync word on: the reception holds 16 + 32 + k bits, then its length in bytes */
		CHECK(!o.has_long || 48u + o.k_long + 8u * o.len_long >= 122u + 1500u, "a DM3");
		CHECK(!m.has_long || 48u + m.k_long + 8u * m.len_long >= 122u + 1547u, "a DM3 with a MIC");
		CHECK(!o.short_ok || 48u + o.k_short + 8u * o.len_short >= 122u + 240u, "a DH1");
		CHECK(!m.short_ok || 48u + m.k_short + 8u * m.len_short >= 122u + 287u, "a DM1 with a MIC");
		longs += m.has_long ? 1u : 0u;
		n++;
	}
	CHECK(longs * 100u > n * 85u, "most addresses have one");
	return 0;
}

int main(void)
{
	if (lengths() != 0 || counters() != 0 || wrong_mics(false) != 0 || wrong_mics(true) != 0 || fourth() != 0 ||
	    days() != 0 || off_and_other() != 0 || offsets() != 0) {
		return 1;
	}
	printf("test_ccm: OK\n");
	return 0;
}
