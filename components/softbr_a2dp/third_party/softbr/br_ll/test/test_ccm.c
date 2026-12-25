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

static uint32_t g_now, g_mic, g_mic_n, g_acl;
static uint8_t  g_llid = BR_LLID_L2CAP_START; /* of what sealed() makes */

static int  m_tx(void *ctx, const br_radio_tx_req_t *tx) { (void)ctx; (void)tx; return 0; }
static int  m_rx(void *ctx, const br_radio_rx_req_t *rx) { (void)ctx; (void)rx; return 0; }
static br_radio_tx_req_t g_tx; /* the central's last packet */
static int  m_tx_rx(void *ctx, const br_radio_tx_req_t *tx, const br_radio_rx_req_t *rx) { (void)ctx; (void)rx; g_tx = *tx; return 0; }
static void m_void(void *ctx) { (void)ctx; }
static bool g_holds; /* a radio like the ESP32-C3's */
static void m_caps(void *ctx, br_radio_caps_t *out)
{
	(void)ctx;
	out->sched_lead_us = 200u;
	out->max_pipelined_slots = 4u;
	out->rx_holds_next_slot = g_holds;
}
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
	g_acl += h4[0] == 0x02u ? 1u : 0u;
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
			/* "a zero-length ... with LLID 01" has a nonce of its own (Vol 2 Part H 9.1): both kinds of an empty one */
			const uint8_t llid = n == 0u && br_pkt_is_multislot(type) ? BR_LLID_L2CAP_CONT : BR_LLID_L2CAP_START;
			const uint16_t hb = br_acl_hdr_pack(br_pkt_is_multislot(type), llid, 1u, n, body);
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
			CHECK(br_i_open(to, &hdr, got, &m, false) && m == hb + n && memcmp(got, plain, hb + n) == 0, "opened");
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
	const uint16_t hb = br_acl_hdr_pack(false, g_llid, 1u, 10u, g_body);
	memset(&g_body[hb], mark, 10u);
	g_body[hb]      = 6u; /* a whole L2CAP frame */
	g_body[hb + 1u] = 0u;
	return br_i_seal(from, &hdr, g_body, (uint16_t)(hb + 10u), next);
}

static bool opens(br_engine_t *to, const uint8_t *body, uint16_t len, uint8_t mark)
{
	const br_pkt_hdr_t hdr = { .lt_addr = 1u, .type = BR_PKT_DH1 };
	uint8_t b[64];
	memcpy(b, body, sizeof(b));
	return br_i_open(to, &hdr, b, &len, false) && len == 11u && b[1] == 6u && b[3] == mark && b[10] == mark;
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

	/* The packet made ahead went out in the answer to the acknowledgement of the one before it (br_slave.c) */
	{
		static br_next_pkt_t nx;
		memset(&nx, 0, sizeof(nx));
		nx.valid = nx.is_l2cap = nx.encrypt = true;
		nx.type     = BR_PKT_DH1;
		nx.body_len = 11u;
		nx.seqn     = (uint8_t)(p->tx_seqn ^ 1u);
		(void)sealed(p, 0x66u, true);
		br_i_commit_next(p, &nx);
		CHECK(p->ccm.sealed && p->ccm.tx_count == 0u, "it is the one in flight");
		br_i_process_acl_ack(p);
		CHECK(p->ccm.tx_count == 1u, "and counts with its acknowledgement");
	}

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
	CHECK(!br_i_open(q, &hdr, b, &m, false), "two header bytes and three of a MIC");
	m = 0u;
	CHECK(!br_i_open(q, &hdr, b, &m, false), "nothing");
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
	CHECK(e->ccm.rx_count == 0u, "none of them counts");
	e->ccm.missed = 3u;
	/* a new key: counted from the start */
	e->l2cap_paused_for_enc = o->l2cap_paused_for_enc = false;
	start(periph ? o : e, periph ? e : o, true);
	CHECK(BR_CCM(e) && e->ccm.mic_fails == 0u && e->ccm.missed == 0u && e->ccm.rx_count == 0u, "a new key");
	return 0;
}

/* What comes from the air with a wrong MIC and the right CRC, by the whole way through the engine */
#define CLK 0x402u
static uint8_t g_raw[300];
static void packet_at(uint64_t sw, uint8_t uap, uint8_t type, uint8_t seqn, uint8_t *body, uint16_t len, uint16_t raw, br_radio_rx_ind_t *ind)
{
	const br_pkt_hdr_t hdr = { .lt_addr = 1u, .type = type, .flow = 1u, .arqn = 0u, .seqn = seqn };
	br_radio_tx_req_t tx;
	(void)br_air_build_packet_tx(sw, uap, br_whiten_seed_clk(CLK), &hdr, body, len, NULL, NULL, 11u, 1000u, 0, &tx);
	on_air(&tx, raw, g_raw, ind);
	ind->sync_matched    = true;
	ind->rx_timestamp_us = g_now;
}

/* The central's pair is over; the ARQN of the packet after it, 9 if there is none */
static uint8_t report(br_engine_t *c, const br_radio_rx_ind_t *ind)
{
	c->pair_in_flight = true;
	c->pair_rx_tag    = TAG_MAKE(PHASE_ACL, CLK);
	memset(&g_tx, 0, sizeof(g_tx));
	br_engine_on_rx_done(c, c->pair_rx_tag, ind);
	br_radio_rx_ind_t out;
	br_rx_decoded_t   dec;
	on_air(&g_tx, BR_RX_LEN_1SLOT_MIC, g_raw, &out);
	out.sync_matched = true;
	return br_air_extract_rx_mic(SW, UAP, br_whiten_seed_clk(TAG_CLK(g_tx.slot_tag)), &out, &dec) && dec.hec_ok ? dec.hdr.arqn : 9u;
}

static int wrong_mic_at_the_central(void)
{
	br_engine_t *c = linked(0, false), *p = linked(1, true);
	start(c, p, true);
	c->enc_tx_on    = true;
	c->local_cac_sw = SW;
	c->local_uap    = UAP;
	c->last_rx_seqn = 0u;
	g_mic = g_acl = 0u;
	const uint8_t seqn = (uint8_t)(c->last_rx_seqn ^ 1u);
	uint16_t n = sealed(p, 0x21u, false);
	br_radio_rx_ind_t ind;
	g_body[4] ^= 0x10u;
	packet_at(SW, UAP, BR_PKT_DH1, seqn, g_body, n, BR_RX_LEN_1SLOT_MIC, &ind);
	c->peer_arqn_to_send = 1u;
	CHECK(report(c, &ind) == 0u && g_mic == 1u && g_acl == 0u && c->last_rx_seqn != seqn, "not acknowledged, not passed on: it will come again");
	CHECK(c->ccm.rx_count == 0u && c->stats.rx_crc_ok == 0u, "and has not counted");
	n = sealed(p, 0x21u, false);
	packet_at(SW, UAP, BR_PKT_DH1, seqn, g_body, n, BR_RX_LEN_1SLOT_MIC, &ind);
	CHECK(report(c, &ind) == 1u && g_mic == 1u && g_acl == 1u && c->last_rx_seqn == seqn && c->ccm.rx_count == 1u, "the same one as it should be");
	return 0;
}

/* An exchange of the peripheral, as the radio's interrupt and then the engine see it */
static void window(br_engine_t *e, bool try_plain)
{
	br_slave_t *s = &e->sl;
	br_xchg_t  *x = &s->x;
	s->st      = SL_LINK;
	s->pclk    = CLK;
	s->pclk_us = s->sync_us = e->last_peer_rx_us = g_now;
	memset(x, 0, sizeof(*x));
	x->kind      = XK_LINK;
	x->clk       = CLK;
	x->expect_us = g_now;
	x->rx_tag    = TAG_MAKE(PHASE_XCHG, CLK);
	x->rx_enc    = x->armed = true;
	x->try_plain = try_plain;
	br_fast_rx_prepare(&x->fast, SW, UAP, br_whiten_seed_clk(CLK), NULL, 32u + BR_MIC_BYTES);
	br_fast_rx_prepare(&x->fast_plain, SW, UAP, br_whiten_seed_clk(CLK), NULL, 32u + BR_MIC_BYTES);
	x->fast.mic = true;
}

static int wrong_mic_at_the_peripheral(void)
{
	br_engine_t *c = linked(0, false), *p = linked(1, true);
	start(c, p, true);
	p->sl.enc_tentative = false;
	p->last_rx_seqn     = 0u;
	g_mic = g_acl = 0u;
	const uint8_t seqn = (uint8_t)(p->last_rx_seqn ^ 1u);
	uint16_t n = sealed(c, 0x21u, false);
	br_radio_rx_ind_t ind;
	g_body[4] ^= 0x10u;
	/* our acknowledgement is lost and it comes again: another failure, as with a central that asks for it again */
	for (unsigned i = 0u; i < 2u; i++) {
		packet_at(SW, UAP, BR_PKT_DH1, seqn, g_body, n, BR_RX_LEN_1SLOT_MIC, &ind);
		window(p, false);
		(void)br_engine_pick_reply(p, p->sl.x.rx_tag, &ind);
		CHECK(p->sl.x.res.crc_ok && p->sl.arqn == 1u, "acknowledged by its CRC");
		br_slave_give_up(p);
		CHECK(p->sl.arqn == 0u, "but not a second time");
		CHECK(g_mic == i + 1u && g_acl == 0u && p->last_rx_seqn != seqn && p->ccm.rx_count == 0u, "a wrong MIC, and the host gets nothing of it");
	}
	c->ccm.tx_count = 1u;
	n = sealed(c, 0x22u, false);
	packet_at(SW, UAP, BR_PKT_DH1, (uint8_t)(seqn ^ 1u), g_body, n, BR_RX_LEN_1SLOT_MIC, &ind);
	window(p, false);
	(void)br_engine_pick_reply(p, p->sl.x.rx_tag, &ind);
	br_slave_give_up(p);
	CHECK(g_mic == 2u && g_acl == 1u && p->ccm.rx_count == 2u, "the next one is right again");
	/* one for the link manager, which would take anything */
	c->ccm.tx_count = 2u;
	g_llid = BR_LLID_LMP;
	n = sealed(c, 0x23u, false);
	g_llid = BR_LLID_L2CAP_START;
	g_body[4] ^= 0x10u;
	packet_at(SW, UAP, BR_PKT_DH1, seqn, g_body, n, BR_RX_LEN_1SLOT_MIC, &ind);
	window(p, false);
	(void)br_engine_pick_reply(p, p->sl.x.rx_tag, &ind);
	br_slave_give_up(p);
	CHECK(g_mic == 3u && p->stats.lmp_rx_cnt == 0u && p->ccm.rx_count == 2u, "nor does the link manager");
	return 0;
}

/* LMP_start_encryption_req once more, in clear, received by a modem that took no more than there is of it */
static int again_in_clear(void)
{
	br_engine_t *c = linked(0, false), *p = linked(1, true);
	start(c, p, true);
	uint8_t body[18] = { 0u };
	p->last_rx_seqn = 1u;
	(void)br_acl_hdr_pack(false, BR_LLID_LMP, 1u, 17u, body);
	body[1] = (uint8_t)(17u << 1);
	br_radio_rx_ind_t ind;
	packet_at(SW, UAP, BR_PKT_DM1, 1u, body, 18u, (uint16_t)((122u - 48u + 240u + 7u) / 8u), &ind);
	window(p, true);
	(void)br_engine_pick_reply(p, p->sl.x.rx_tag, &ind);
	CHECK(p->sl.x.plain && p->sl.x.res.crc_ok && p->sl.x.res.body_len == 18u && p->sl.arqn == 1u, "taken, and acknowledged");
	return 0;
}

/* One exchange of the peripheral; whether it has acknowledged the packet */
static bool exchange(br_engine_t *p, uint8_t seqn, uint16_t len, bool try_plain)
{
	br_radio_rx_ind_t ind;
	packet_at(SW, UAP, BR_PKT_DH1, seqn, g_body, len, BR_RX_LEN_1SLOT_MIC, &ind);
	window(p, try_plain);
	(void)br_engine_pick_reply(p, p->sl.x.rx_tag, &ind);
	const bool ack = p->sl.arqn == 1u;
	br_slave_give_up(p);
	return ack;
}

#define BR_LMP(op) (uint8_t)((uint32_t)(op) << 1)
/* What a packet in clear holds: a whole L2CAP frame, or the LMP PDU [op][a] */
static uint16_t in_clear(bool lmp, uint8_t op, uint8_t a)
{
	const uint16_t hb = br_acl_hdr_pack(false, lmp ? BR_LLID_LMP : BR_LLID_L2CAP_START, 1u, 10u, g_body);
	memset(&g_body[hb], 0, 10u);
	g_body[hb]      = lmp ? BR_LMP(op) : 6u;
	g_body[hb + 1u] = lmp ? a : 0u;
	return (uint16_t)(hb + 10u);
}

/* "Peripheral is configured to transmit and receive encrypted packets" (4.2.5.3): a new packet in clear is not the central's,
 * or comes again encrypted. */
static int clear_at_the_peripheral(void)
{
	br_engine_t *c = linked(0, false), *p = linked(1, true);
	start(c, p, true);
	p->last_rx_seqn = 0u;
	g_acl = g_mic = 0u;
	CHECK(p->sl.enc_tentative, "the central has shown nothing yet");
	CHECK(!exchange(p, 1u, in_clear(false, 0u, 0u), true) && g_acl == 0u, "a frame of the user's");
	CHECK(!exchange(p, 1u, in_clear(true, 60u, 0u), true) && p->stats.lmp_rx_cnt == 0u, "a PDU"); /* LMP_set_AFH */
	CHECK(p->last_rx_seqn == 0u && g_mic == 0u && p->sl.enc_tentative, "as if nothing had come");
	CHECK(exchange(p, 1u, sealed(c, 0x31u, false), true) && g_acl == 1u && !p->sl.enc_tentative, "the same one encrypted");
	return 0;
}

/* With E0 there is no MIC to tell: what comes in clear until the central has shown its key is taken, as it always was. */
static int clear_with_e0(void)
{
	br_engine_t *c = linked(0, false), *p = linked(1, true);
	start(c, p, false);
	p->last_rx_seqn = 0u;
	br_radio_rx_ind_t ind;
	packet_at(SW, UAP, BR_PKT_DH1, 1u, g_body, in_clear(true, 60u, 0u), 40u, &ind);
	window(p, true);
	p->sl.x.fast.mic = false;
	static const uint8_t ks[32] = { 0u, 0x5Au, 0xC3u, 0x77u }; /* a key stream that leaves the length as it is */
	br_fast_rx_prepare(&p->sl.x.fast, SW, UAP, br_whiten_seed_clk(CLK), ks, 32u);
	(void)br_engine_pick_reply(p, p->sl.x.rx_tag, &ind);
	CHECK(p->sl.x.plain && p->sl.x.res.crc_ok && p->sl.arqn == 1u, "a new packet in clear");
	return 0;
}

/* "Central is configured to transmit unencrypted packets and to receive encrypted packets" */
static int clear_at_the_central(void)
{
	br_engine_t *c = linked(0, false), *p = linked(1, true);
	start(c, p, true);
	CHECK(c->enc_rx_on && !c->enc_tx_on, "our LMP_start_encryption_req is out");
	c->local_cac_sw = SW;
	c->local_uap    = UAP;
	c->last_rx_seqn = 0u;
	g_acl = g_mic = 0u;
	br_radio_rx_ind_t ind;
	uint16_t n = in_clear(false, 0u, 0u);
	packet_at(SW, UAP, BR_PKT_DH1, 1u, g_body, n, BR_RX_LEN_1SLOT_MIC, &ind);
	c->peer_arqn_to_send = 1u;
	CHECK(report(c, &ind) == 0u && g_acl == 0u && c->last_rx_seqn == 0u, "a frame of the user's");
	n = in_clear(true, 60u, 0u);
	packet_at(SW, UAP, BR_PKT_DH1, 1u, g_body, n, BR_RX_LEN_1SLOT_MIC, &ind);
	c->peer_arqn_to_send = 1u;
	CHECK(report(c, &ind) == 0u && c->stats.lmp_rx_cnt == 0u && g_mic == 0u, "a PDU");
	packet_at(SW, UAP, BR_PKT_DH1, 0u, g_body, n, BR_RX_LEN_1SLOT_MIC, &ind);
	CHECK(report(c, &ind) == 1u && c->stats.lmp_rx_cnt == 0u, "the last one again: our acknowledgement was lost");
	CHECK(c->enc_rx_on && !c->enc_tx_on && c->ccm.rx_count == 0u, "still waiting");
	n = in_clear(true, 4u, 17u);
	packet_at(SW, UAP, BR_PKT_DH1, 1u, g_body, n, BR_RX_LEN_1SLOT_MIC, &ind);
	CHECK(report(c, &ind) == 1u && c->stats.lmp_rx_cnt == 1u && !c->enc_rx_on, "LMP_not_accepted: the peripheral stays in clear");
	return 0;
}

/* A pause: the link manager's messages are in clear, and nobody sends anything of the user's */
static int clear_in_a_pause(void)
{
	br_engine_t *c = linked(0, false), *p = linked(1, true);
	start(c, p, true);
	c->local_cac_sw = SW;
	c->local_uap    = UAP;
	for (unsigned i = 0u; i < 4u; i++) {
		br_engine_t *e = (i & 1u) ? p : c;
		const bool lmp = (i & 2u) != 0u;
		e->enc_rx_on = e->enc_tx_on = false;
		e->last_rx_seqn = 0u;
		g_acl = 0u;
		br_radio_rx_ind_t ind;
		packet_at(SW, UAP, BR_PKT_DH1, 1u, g_body, in_clear(lmp, 60u, 0u), 40u, &ind);
		if (e == c) {
			c->pair_in_flight = true;
			c->pair_rx_tag    = TAG_MAKE(PHASE_ACL, CLK);
			br_engine_on_rx_done(c, c->pair_rx_tag, &ind);
		} else {
			window(p, false);
			p->sl.x.fast.mic = p->sl.x.rx_enc = false;
			(void)br_engine_pick_reply(p, p->sl.x.rx_tag, &ind);
			br_slave_give_up(p);
		}
		CHECK(e->last_rx_seqn == 1u && g_acl == 0u && e->stats.lmp_rx_cnt == (lmp ? 1u : 0u), "PDUs, and no frames");
	}
	return 0;
}

/* A device in between, with the right CRC and no key. Our interrupt acknowledges what it sends, but the central has not sent
 * that: its own next one comes with the same SEQN and the same count. */
static int forged(void)
{
	br_engine_t *c = linked(0, false), *p = linked(1, true);
	start(c, p, true);
	p->sl.enc_tentative = false;
	p->last_rx_seqn     = 0u;
	g_acl = g_mic = 0u;
	CHECK(exchange(p, 1u, sealed(c, 0x41u, false), false) && g_acl == 1u, "the first of the central");
	c->ccm.tx_count = 1u;
	uint16_t n = sealed(c, 0x42u, false);
	uint8_t was[64];
	memcpy(was, g_body, sizeof(was));
	g_body[5] ^= 1u;
	(void)exchange(p, 0u, n, false);
	CHECK(g_mic == 1u && g_acl == 1u, "a forged one");
	/* the central's first once more: its acknowledgement was lost. Neither a wrong MIC nor a new packet */
	c->ccm.tx_count = 0u;
	CHECK(exchange(p, 1u, sealed(c, 0x41u, false), false) && g_mic == 1u && g_acl == 1u, "the one before, again");
	memcpy(g_body, was, sizeof(was));
	CHECK(exchange(p, 0u, n, false) && g_mic == 1u && g_acl == 2u, "the central's own is not lost");
	/* two in a row, with either SEQN: the counts of the two sides stay the same */
	c->ccm.tx_count = 2u;
	n = sealed(c, 0x43u, false);
	memcpy(was, g_body, sizeof(was));
	g_body[5] ^= 1u;
	(void)exchange(p, 1u, n, false);
	(void)exchange(p, 0u, n, false);
	CHECK(g_acl == 2u && p->detach == BR_DETACH_NONE, "two forged ones");
	memcpy(g_body, was, sizeof(was));
	CHECK(exchange(p, 1u, n, false) && g_acl == 3u && p->ccm.rx_count == 3u && p->ccm.missed == 0u, "in step after them");
	CHECK(exchange(p, 1u, n, false) && g_acl == 3u && p->ccm.missed == 0u, "a repetition is no forged one");
	/* two that the central has taken our acknowledgement of for its own: it goes on at the third */
	for (unsigned i = 0u; i < 2u; i++) {
		c->ccm.tx_count = 3u + i;
		n = sealed(c, 0x44u, false);
		g_body[5] ^= 1u;
		(void)exchange(p, (uint8_t)(i & 1u), n, false);
	}
	c->ccm.tx_count = 5u;
	CHECK(exchange(p, 0u, sealed(c, 0x46u, false), false) && g_acl == 4u && p->ccm.rx_count == 6u, "in step after two lost ones");
	return 0;
}

/* The central's own, damaged where the CRC does not show it: our acknowledgement of it counts, and the next one has the other
 * SEQN and the next count. */
static int damaged(void)
{
	br_engine_t *c = linked(0, false), *p = linked(1, true);
	start(c, p, true);
	p->sl.enc_tentative = false;
	p->last_rx_seqn     = 0u;
	g_acl = g_mic = 0u;
	uint16_t n = sealed(c, 0x51u, false);
	g_body[5] ^= 1u;
	CHECK(exchange(p, 1u, n, false) && g_mic == 1u && g_acl == 0u, "damaged");
	c->ccm.tx_count = 1u;
	CHECK(exchange(p, 0u, sealed(c, 0x52u, false), false) && g_mic == 1u && g_acl == 1u && p->ccm.rx_count == 2u, "the next one");
	c->ccm.tx_count = 2u;
	CHECK(exchange(p, 1u, sealed(c, 0x53u, false), false) && g_mic == 1u && g_acl == 2u, "and the one after it");
	c->ccm.tx_count = 3u;
	CHECK(exchange(p, 1u, sealed(c, 0x54u, false), false) && g_mic == 1u && g_acl == 2u, "a repetition is one again");
	/* the first two of a key */
	c = linked(0, false), p = linked(1, true);
	start(c, p, true);
	p->sl.enc_tentative = false;
	p->last_rx_seqn     = 0u;
	g_acl = 0u;
	for (unsigned i = 0u; i < 2u; i++) {
		c->ccm.tx_count = i;
		n = sealed(c, 0x55u, false);
		g_body[5] ^= 1u;
		(void)exchange(p, (uint8_t)(~i & 1u), n, false);
	}
	c->ccm.tx_count = 2u;
	CHECK(exchange(p, 1u, sealed(c, 0x57u, false), false) && g_acl == 1u && p->ccm.rx_count == 3u, "the third");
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
	/* a new central: another clock, counted from its first voice packet on */
	e->rs.phase = RS_NEW;
	br_rs_peripheral_up(e);
	CHECK(!e->ccm.day_on, "the days of a clock end with it");
	br_i_voice_ks(e, 0x100u, 30u, a);
	CHECK(e->ccm.day == (e->sco.init2 ? 1u : 0u), "and begin again");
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
	/* a board's own address: full packets with a MIC come in at both windows, none of them cut */
	uint32_t distinct = 0;
	static uint8_t seen[1u << 11];
	memset(seen, 0, sizeof(seen));
	for (uint32_t i = 0; i < 4000u; i++) {
		const uint8_t mac[6] = {0xAA, 0xBB, 0xCC, (uint8_t)(i >> 8), (uint8_t)i, (uint8_t)(i * 2u)};
		uint8_t bd[6], uap = 0;
		uint32_t lap = 0;
		uint16_t nap = 0;
		br_derive_c6_bdaddr(mac, 46u, bd);
		br_bdaddr_to_parts(bd, &lap, &uap, &nap);
		br_offsets_t own;
		br_pick_offsets_mic(br_syncword_from_lap(lap), &own);
		CHECK(own.has_long && !own.cut_long && own.k_long == 8u, "our own address takes a full DM3 with a MIC");
		CHECK(own.short_ok && !own.cut_short, "and a full DM1");
		const uint32_t f = (lap & 0x3Fu) | (((lap >> 14) & 7u) << 6) | ((lap >> 22) << 9);
		distinct += seen[f] ? 0u : 1u;
		seen[f] = 1u;
	}
	CHECK(distinct > 250u, "and there are enough of them");
	return 0;
}

/* What a 3-slot packet takes of a long frame: with a MIC one byte less of a DM3 from the central; from the peripheral on a
 * radio like the ESP32-C3's so much less that it lasts no longer than one without */
static int sizes(void)
{
	for (int periph = 0; periph < 2; periph++) for (int holds = 0; holds < 2; holds++) for (int dm = 0; dm < 2; dm++) {
		for (int ccm = 0; ccm < 2; ccm++) for (int next = 0; next < 2; next++) {
			g_holds = holds != 0;
			br_engine_t *e = linked(0, periph != 0);
			e->tx_max_slots         = 3u;
			e->knobs.prefer_fec_dm  = dm != 0;
			e->knobs.dh3_max_bytes  = BR_MAX_DH3_BYTES;
			e->enc_tx_on            = true;
			e->ccm.on               = ccm != 0;
			e->peer_flow_go         = true;
			e->acl_q[e->acl_head].in_use = true;
			e->acl_q[e->acl_head].len    = 600u;
			e->acl_q[e->acl_head].offset = 0u;
			e->acl_count            = 1u;
			br_pkt_hdr_t hdr;
			uint8_t body[256];
			uint16_t len = 0u;
			bool enc = false;
			br_i_prepare_next_acl_tx(e, 100u, &hdr, body, &len, &enc);
			if (next) { /* the one after it, built ahead */
				br_next_pkt_t nx;
				CHECK(br_i_peek_next_acl(e, &nx), "there is more of the frame");
				hdr.type = nx.type;
				len      = nx.body_len;
			}
			const uint16_t full  = dm ? BR_MAX_DM3_BYTES : BR_MAX_DH3_BYTES;
			const uint16_t less  = !ccm ? 0u : !periph ? (dm ? 1u : 0u) : (holds ? BR_MIC_BYTES : 0u);
			CHECK(hdr.type == (dm ? BR_PKT_DM3 : BR_PKT_DH3), "3 slots");
			CHECK(len == 2u + full - less, "the bytes in it");
		}
	}
	g_holds = false;
	return 0;
}

int main(void)
{
	if (lengths() != 0 || counters() != 0 || wrong_mics(false) != 0 || wrong_mics(true) != 0 || fourth() != 0 ||
	    wrong_mic_at_the_central() != 0 || wrong_mic_at_the_peripheral() != 0 || again_in_clear() != 0 ||
	    clear_at_the_peripheral() != 0 || clear_with_e0() != 0 || clear_at_the_central() != 0 || clear_in_a_pause() != 0 ||
	    forged() != 0 || damaged() != 0 || days() != 0 || off_and_other() != 0 || offsets() != 0 || sizes() != 0) {
		return 1;
	}
	printf("test_ccm: OK\n");
	return 0;
}
