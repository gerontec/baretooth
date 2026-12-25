/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The peripheral's exchange that is given up before the radio has reported it (br_slave_give_up): what the interrupt has
 * picked, and with that acknowledged, counts all the same; what it has not picked was no exchange. And what an answer
 * counts as for the load.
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

static uint32_t g_now = 10000u, g_lmp;
static uint8_t  g_status;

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
	if (len >= 12u && h4[1] == BR_HCI_EVT_VENDOR && h4[7] == BR_VSEVT_LMP_RX) {
		g_lmp++;
	} else if (len >= 7u && h4[1] == BR_HCI_EVT_CMD_COMPLETE) {
		g_status = h4[6];
	}
}

static uint64_t g_mem[24576u / 8u];
#define CLK 0x400u

/* A link as the peripheral, and an exchange of it in the air that brings an LMP PDU. */
static br_engine_t *linked(uint8_t kind, bool picked, uint8_t op)
{
	static const br_platform_ops_t ops = {
		.schedule_tx = m_tx, .schedule_rx = m_rx, .schedule_tx_rx = m_tx_rx, .cancel_all = m_void, .radio_caps = m_caps,
		.hci_to_host = m_host, .now_us = m_now, .random = m_rand, .timer_start = m_timer, .timer_stop = m_void,
	};
	static const uint8_t seed[6] = { 0x24, 0x6F, 0x28, 0xAA, 0xBB, 0xCC };
	br_engine_t *e = br_engine_init(g_mem, sizeof(g_mem), &ops, seed);
	br_i_link_fields_init(e);
	g_lmp = 0u;
	e->state          = BR_STATE_CONNECTED;
	e->is_slave       = true;
	e->lt_addr        = 1u;
	e->last_peer_rx_us = g_now;
	br_slave_t *s = &e->sl;
	s->st       = SL_LINK;
	s->pclk     = CLK;
	s->pclk_us  = g_now;
	s->sync_us  = g_now;
	s->next_clk = 0x7Cu;
	s->miss_run = 3u;
	br_xchg_t *x = &s->x;
	memset(x, 0, sizeof(*x));
	x->kind      = kind;
	x->clk       = CLK;
	x->expect_us = g_now;
	x->armed     = true;
	x->picked    = picked;
	const uint8_t pdu[2] = { (uint8_t)(op << 1), 0x13u };
	x->res.hec_ok      = true;
	x->res.crc_ok      = true;
	x->res.hdr.lt_addr = 1u;
	x->res.hdr.flow    = 1u;
	x->res.hdr.type    = BR_PKT_DM1;
	x->res.hdr.seqn    = (uint8_t)(e->last_rx_seqn ^ 1u);
	const uint16_t hb = br_acl_hdr_pack(false, BR_LLID_LMP, 1u, 2u, x->body);
	memcpy(&x->body[hb], pdu, 2u);
	x->res.body_len = (uint16_t)(hb + 2u);
	return e;
}

#define LMP_NAME_REQ 1u

static int given_up(void)
{
	br_engine_t *e = linked(XK_LINK, true, LMP_NAME_REQ);
	const uint8_t seqn = e->last_rx_seqn;
	br_slave_give_up(e);
	br_slave_t *s = &e->sl;
	CHECK(g_lmp == 1u && e->last_rx_seqn != seqn, "picked: the PDU is the host's");
	CHECK(s->miss_run == 0u && s->last_x_heard && s->diag.heard == 1u, "and the central was heard");
	CHECK(!s->x.armed && s->next_clk == ((CLK + 4u) & 0x0FFFFFFCu), "the next exchange is not queued yet");
	br_slave_give_up(e);
	CHECK(g_lmp == 1u && s->diag.heard == 1u, "once");

	e = linked(XK_LINK, false, LMP_NAME_REQ);
	s = &e->sl;
	br_slave_give_up(e);
	CHECK(g_lmp == 0u && e->last_rx_seqn == seqn && s->miss_run == 3u && s->diag.heard == 0u, "not picked: nothing came");
	CHECK(!s->x.armed && s->next_clk == CLK + 4u, "and it goes on after it");

	e = linked(XK_FHS, true, LMP_NAME_REQ);
	s = &e->sl;
	br_slave_give_up(e);
	CHECK(g_lmp == 0u && s->miss_run == 3u && !s->x.armed && s->next_clk == 0x7Cu, "not an exchange of the link");
	return 0;
}

/* Voice slots that come up at that moment take the radio's queue with them. */
static int voice_begins(void)
{
	const uint8_t add[21] = { 0x01u, 0x31u, 0xFCu, 17u, 'B', 'R', 'C', '6', BR_VS_SCO_ADD, 0x00u, 0x0Bu, 1u, 3u, 6u, 2u, 0u, 0u, 30u, 0x55u, 0u, 0u };
	for (unsigned i = 0u; i < 2u; i++) {
		br_engine_t *e = linked(XK_LINK, true, i ? BR_LMP_OP_DETACH : LMP_NAME_REQ);
		e->sco.on         = true;
		e->sco.it[0].used = true;
		g_status = 0xFFu;
		(void)br_engine_hci_from_host(e, add, (uint16_t)sizeof(add));
		CHECK(g_status == 0u && e->sco.on && !e->sco.it[0].used, "the voice is on");
		CHECK(g_lmp == 1u && e->sl.miss_run == 0u && e->detach == (i ? BR_DETACH_ENDING : BR_DETACH_NONE), "what had come is not lost");
	}
	return 0;
}

#if SOFTBR_WITH_SOURCE
/* Which answers count as used, and which had nothing to carry (BR_VS_GET_LOAD) */
static int load(void)
{
	static const struct { uint8_t replied, flow, hold, light, data, acked, next, n, spare; const char *what; } k[] = {
		{ 1, 1, 0, 0, 0, 0, 0, 1, 1, "nothing to send" },
		{ 1, 1, 0, 0, 1, 1, 0, 1, 1, "acknowledged, and nothing after it" },
		{ 1, 1, 0, 0, 1, 0, 0, 1, 0, "a packet" },
		{ 1, 1, 0, 0, 1, 1, 1, 1, 0, "the next packet" },
		{ 1, 1, 0, 1, 1, 0, 0, 1, 0, "too little time for the packet" },
		{ 1, 1, 0, 1, 1, 1, 0, 1, 0, "too little time to look for the next one" },
		{ 0, 1, 0, 0, 0, 0, 0, 0, 0, "no answer" },
		{ 1, 0, 0, 0, 0, 0, 0, 0, 0, "the central takes nothing" },
		{ 1, 1, 1, 0, 0, 0, 0, 0, 0, "held back for encryption" },
	};
	for (size_t i = 0u; i < 2u * sizeof(k) / sizeof(k[0]); i++) {
		const size_t j = i / 2u;
		br_engine_t *e = linked(XK_LINK, true, LMP_NAME_REQ);
		br_slave_t  *s = &e->sl;
		br_xchg_t   *x = &s->x;
		const uint16_t full = (i & 1u) ? 0xFFFFu : 0u; /* a count that nobody asks for stays where it is */
		s->load_n = s->load_spare = full;
		e->enc_hold      = k[j].hold != 0u;
		x->replied       = k[j].replied != 0u;
		x->res.hdr.flow  = k[j].flow;
		x->light         = k[j].light != 0u;
		x->has_data      = k[j].data != 0u;
		x->acked         = k[j].acked != 0u;
		x->has_next      = k[j].next != 0u;
		x->replied_data  = x->has_data && !x->light && (!x->acked || x->has_next);
		br_slave_give_up(e);
		CHECK(s->load_n == (full ? full : k[j].n) && s->load_spare == (full ? full : k[j].spare), k[j].what);
	}
	return 0;
}
#else
static int load(void) { return 0; }
#endif

int main(void)
{
	if (given_up() != 0 || voice_begins() != 0 || load() != 0) {
		return 1;
	}
	printf("test_late_report: OK\n");
	return 0;
}
