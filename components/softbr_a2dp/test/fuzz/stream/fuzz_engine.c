/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for the baseband engine (br_engine.c, br_slave.c, br_fast.c, br_sco.c, br_air.c): two engines talk
 * over the simulated air of br_ll/sim/sim_duplex.c, and the input forges what one of them hears.
 *
 * The first byte picks a stage, reached once with the simulator's own script and kept as a snapshot: scanning and
 * inquiry, paging, connected (1-slot, 3-slot, encrypted), and a voice link (HV3, EV3, EV3 with a window). Then steps:
 * - a packet built next gets another header or other contents before HEC, CRC, encryption and whitening are added
 *   (--wrap on the library's packet builders), so that it is a valid packet of a hostile peer. This is also how a
 *   forged FHS, L2CAP start or continuation, LMP PDU or voice packet gets through;
 * - bits of the next packet on the air are flipped, or it is cut short;
 * - a peer goes silent, time passes, and each host sends frames, LMP PDUs, a hop map, a new voice link, a disconnection.
 *
 * Contract: br_radio_rx_ind_t says that raw_payload holds raw_len bytes, so each reception goes to the engine in a heap
 * block of that length. The engine's storage is a heap block of br_engine_storage_size() bytes. A forged packet is no
 * longer than its type allows.
 */
#include "br_air.h"
#include "br_engine.h"
#include "br_fast.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ==== The simulator, with the engine's storage and its receptions in heap blocks of the exact size ==== */

static void *g_store[2];
static int   g_stores;

static br_engine_t *fz_init(void *mem, size_t bytes, const br_platform_ops_t *ops, const uint8_t seed[6])
{
	(void)mem;
	(void)bytes;
	void *s = calloc(1, br_engine_storage_size());
	g_store[g_stores++ & 1] = s;
	return br_engine_init(s, br_engine_storage_size(), ops, seed);
}

static br_radio_rx_ind_t fz_exact(const br_radio_rx_ind_t *ind)
{
	br_radio_rx_ind_t i = *ind;
	if (ind->raw_payload != NULL) {
		uint8_t *b = malloc(ind->raw_len ? ind->raw_len : 1u);
		memcpy(b, ind->raw_payload, ind->raw_len);
		i.raw_payload = b;
	}
	return i;
}

static void fz_rx_done(br_engine_t *e, uint32_t tag, const br_radio_rx_ind_t *ind)
{
	const br_radio_rx_ind_t i = fz_exact(ind);
	br_engine_on_rx_done(e, tag, &i);
	free((void *)(uintptr_t)i.raw_payload);
}

static const br_radio_tx_req_t *fz_pick(br_engine_t *e, uint32_t tag, const br_radio_rx_ind_t *ind)
{
	const br_radio_rx_ind_t i = fz_exact(ind);
	(void)br_engine_peek(e, tag, &i); /* the C6 port asks this first */
	const br_radio_tx_req_t *tx = br_engine_pick_reply(e, tag, &i);
	free((void *)(uintptr_t)i.raw_payload);
	return tx;
}

static const br_radio_tx_req_t *fz_guess(br_engine_t *e, uint32_t tag, const br_radio_rx_ind_t *ind, uint8_t *slots)
{
	const br_radio_rx_ind_t i = fz_exact(ind);
	const br_radio_tx_req_t *tx = br_engine_reply_guess(e, tag, &i, slots);
	free((void *)(uintptr_t)i.raw_payload);
	return tx;
}

#define br_engine_init        fz_init
#define br_engine_on_rx_done  fz_rx_done
#define br_engine_pick_reply  fz_pick
#define br_engine_reply_guess fz_guess
#define main                  sim_duplex_main
#pragma GCC diagnostic ignored "-Wunused-function"
#include "../../../third_party/softbr/br_ll/sim/sim_duplex.c"
#undef main
#undef br_engine_init
#undef br_engine_on_rx_done
#undef br_engine_pick_reply
#undef br_engine_reply_guess

/* ==== The input ==== */

static const uint8_t *g_in;
static size_t         g_left;

static uint8_t u8(void)
{
	if (g_left == 0u) {
		return 0u;
	}
	g_left--;
	return *g_in++;
}

/* what the next packets get; skip counts packets that go out as they are */
static struct {
	uint8_t  skip;
	bool     header, body, sync, air;
	uint8_t  type, bits;
	uint16_t len;
	uint8_t  data[256];
	uint8_t  air_n, air_cut;
	uint16_t air_bit[8];
} F;

static uint16_t max_body(uint8_t type)
{
	switch (type) {
	case BR_PKT_FHS: return 18u;
	case BR_PKT_DM1: return 18u;
	case BR_PKT_DH1: return 28u;
	case BR_PKT_DM3: return 123u;
	case BR_PKT_DH3: return 185u;
	default:         return 0u;
	}
}

bool __real_br_air_build_packet_tx(uint64_t sw, uint8_t uap, uint8_t seed, const br_pkt_hdr_t *hdr, const uint8_t *body,
		uint16_t len, br_payload_cipher_fn fn, void *ctx, uint8_t ch, uint32_t at, br_tx_mode_t mode, br_radio_tx_req_t *out);
bool __wrap_br_air_build_packet_tx(uint64_t sw, uint8_t uap, uint8_t seed, const br_pkt_hdr_t *hdr, const uint8_t *body,
		uint16_t len, br_payload_cipher_fn fn, void *ctx, uint8_t ch, uint32_t at, br_tx_mode_t mode, br_radio_tx_req_t *out)
{
	if (!F.header && !F.body) {
		return __real_br_air_build_packet_tx(sw, uap, seed, hdr, body, len, fn, ctx, ch, at, mode, out);
	}
	if (F.skip > 0u) {
		F.skip--;
		return __real_br_air_build_packet_tx(sw, uap, seed, hdr, body, len, fn, ctx, ch, at, mode, out);
	}
	br_pkt_hdr_t h = *hdr;
	if (F.header) {
		h.type    = F.type & 0x0Fu;
		h.lt_addr = (F.bits & 0x08u) ? (uint8_t)(F.bits >> 5) : h.lt_addr;
		h.flow    = (F.bits & 1u) != 0u;
		h.arqn    = (F.bits & 2u) != 0u;
		h.seqn    = (F.bits & 4u) != 0u;
	}
	const uint8_t *b = body;
	uint16_t       n = len;
	if (F.body) {
		b = F.data;
		n = F.len;
	}
	if (n > max_body(h.type)) {
		n = max_body(h.type);
	}
	uint8_t none[256] = { 0 };
	if (b == NULL || n > (F.body ? F.len : len)) {
		b = none;
	}
	F.header = F.body = false;
	const bool ok = __real_br_air_build_packet_tx(sw, uap, seed, &h, b, n, fn, ctx, ch, at, mode, out);
	return ok ? ok : __real_br_air_build_packet_tx(sw, uap, seed, hdr, body, len, fn, ctx, ch, at, mode, out);
}

bool __real_br_air_build_sync_tx(uint64_t sw, uint8_t uap, uint8_t seed, const br_pkt_hdr_t *hdr, const uint8_t *pay,
		uint8_t len, bool crc, br_payload_cipher_fn fn, void *ctx, uint8_t ch, uint32_t at, br_tx_mode_t mode,
		br_radio_tx_req_t *out);
bool __wrap_br_air_build_sync_tx(uint64_t sw, uint8_t uap, uint8_t seed, const br_pkt_hdr_t *hdr, const uint8_t *pay,
		uint8_t len, bool crc, br_payload_cipher_fn fn, void *ctx, uint8_t ch, uint32_t at, br_tx_mode_t mode,
		br_radio_tx_req_t *out)
{
	if (!F.sync || F.skip > 0u) {
		F.skip = (uint8_t)(F.sync ? F.skip - 1u : F.skip);
		return __real_br_air_build_sync_tx(sw, uap, seed, hdr, pay, len, crc, fn, ctx, ch, at, mode, out);
	}
	F.sync = false;
	const uint8_t n = (uint8_t)(1u + F.len % 30u);
	return __real_br_air_build_sync_tx(sw, uap, seed, hdr, F.data, n, (F.bits & 1u) ? !crc : crc, fn, ctx, ch, at, mode, out);
}

/* the last word on the header of a peripheral's answer */
uint8_t __real_br_fast_tx_set_header(br_radio_tx_req_t *tx, uint32_t white, uint8_t uap, const br_pkt_hdr_t *hdr);
uint8_t __wrap_br_fast_tx_set_header(br_radio_tx_req_t *tx, uint32_t white, uint8_t uap, const br_pkt_hdr_t *hdr)
{
	br_pkt_hdr_t h = *hdr;
	if (F.header && F.skip == 0u) {
		h.type   = F.type & 0x0Fu;
		h.flow   = (F.bits & 1u) != 0u;
		h.arqn   = (F.bits & 2u) != 0u;
		h.seqn   = (F.bits & 4u) != 0u;
		F.header = false;
	}
	return __real_br_fast_tx_set_header(tx, white, uap, &h);
}

size_t __real_br_air_tx_to_bitstream(const br_radio_tx_req_t *tx, uint8_t *out, size_t max, size_t *bits);
size_t __wrap_br_air_tx_to_bitstream(const br_radio_tx_req_t *tx, uint8_t *out, size_t max, size_t *bits)
{
	const size_t r = __real_br_air_tx_to_bitstream(tx, out, max, bits);
	if (F.air) {
		F.air = false;
		for (uint8_t i = 0; i < F.air_n; i++) {
			const size_t b = F.air_bit[i];
			if (b < *bits) {
				out[b >> 3] ^= (uint8_t)(1u << (b & 7u));
			}
		}
		if (F.air_cut > 0u && *bits > 8u * (size_t)F.air_cut) {
			*bits -= 8u * (size_t)F.air_cut;
		}
	}
	return r;
}

/* ==== The stages ==== */

enum { ST_SCAN = 0, ST_PAGE, ST_CONN, ST_3SLOT, ST_ENC, ST_SCO, ST_ESCO, ST_ESCO_W, ST_AES, ST_AES_ESCO, STAGES };

static struct {
	uint8_t w[sizeof(W)];
	uint8_t *eng[2];
	int c, p, v;
} g_snap[STAGES];

static void save(int s)
{
	memcpy(g_snap[s].w, &W, sizeof(W));
	for (int k = 0; k < 2; k++) {
		g_snap[s].eng[k] = malloc(br_engine_storage_size());
		memcpy(g_snap[s].eng[k], g_store[k], br_engine_storage_size());
	}
	g_snap[s].c = C;
	g_snap[s].p = P;
	g_snap[s].v = v_mode;
}

static void load(int s)
{
	memcpy(&W, g_snap[s].w, sizeof(W));
	for (int k = 0; k < 2; k++) {
		memcpy(g_store[k], g_snap[s].eng[k], br_engine_storage_size());
	}
	C      = g_snap[s].c;
	P      = g_snap[s].p;
	v_mode = g_snap[s].v;
	g_aes  = s >= ST_AES;
}

static void need(bool ok)
{
	if (!ok) {
		fprintf(stderr, "fuzz_engine: a stage was not reached\n");
		abort();
	}
}

static void stages(void)
{
	static const uint8_t s0[6] = { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u };
	static const uint8_t s1[6] = { 0x9Au, 0x8Bu, 0x7Cu, 0x6Du, 0x5Eu, 0x4Fu };
	static const uint8_t scan[] = { 0x01u, 0x1Au, 0x0Cu, 0x01u, 0x03u };
	static const uint8_t inq[]  = { 0x01u, 0x01u, 0x04u, 0x05u, 0x33u, 0x8Bu, 0x9Eu, 0x04u, 0x01u };
	const uint8_t three = 3u;
	W.turn_us    = 200u;
	W.lead_us    = 192u;
	W.latency_us = 50u;
	W.early_us   = 80u;
	W.quiet      = true;
	W.prng       = 0x2545F491u;
	node_init(&W.n[0], 0, s0, 1000000, 0);
	node_init(&W.n[1], 1, s1, 5000000, 20000);
	W.now = 1000000LL;
	C = 0;
	P = 1;
	need(W.n[0].eng != NULL && W.n[1].eng != NULL);
	send_h4(&W.n[P], scan, sizeof(scan));
	send_h4(&W.n[C], inq, sizeof(inq));
	save(ST_SCAN);
	need(run_until(c_inq, 6000u) && W.n[C].h.inq_result);
	run_until(c_inq_done, 6000u);
	uint8_t cc[17] = { 0x01u, 0x05u, 0x04u, 13u };
	br_engine_get_bdaddr(W.n[P].eng, &cc[4]);
	cc[10] = 0x18u;
	cc[11] = 0xCCu;
	cc[12] = 0x01u;
	cc[14] = (uint8_t)W.n[C].h.clk_off;
	cc[15] = (uint8_t)((W.n[C].h.clk_off >> 8) | 0x80u);
	W.n[C].h.conn_status = 0xFFu;
	send_h4(&W.n[C], cc, sizeof(cc));
	save(ST_PAGE);
	need(run_until(any_conn_end, 12000u) && both_conn());
	run_until(NULL, 50u);
	save(ST_CONN);
	for (int k = 0; k < 2; k++) {
		send_vendor(&W.n[k], BR_VS_SET_TX_SLOTS, &three, 1u);
		send_vendor(&W.n[k], BR_VS_SET_RX_SLOTS, &three, 1u);
	}
	run_until(NULL, 20u);
	save(ST_3SLOT);
	need(start_enc() == 0);
	run_until(NULL, 20u);
	save(ST_ENC);
	for (int v = 1; v <= 3; v++) {
		load(ST_ENC);
		v_mode = v;
		uint8_t add[10] = { 0x00u, 0x0Bu, v >= 2 ? 1u : 0u, 2u, 6u, 2u, v == 3 ? 2u : 0u, 0u, BR_SCO_PKT_BYTES, 0x55u };
		for (int k = 0; k < 2; k++) {
			send_vendor(&W.n[k], BR_VS_SCO_ADD, add, 10u);
			need(W.n[k].h.last_status == 0u);
			voice_on(&W.n[k]);
		}
		run_until(NULL, 40u);
		save(ST_SCO + v - 1);
	}
	/* the same with AES-CCM, and a call on it: eSCO only */
	load(ST_3SLOT);
	g_aes     = true;
	W.turn_us = 190u;
	need(start_enc() == 0);
	run_until(NULL, 20u);
	save(ST_AES);
	v_mode = 2;
	uint8_t add[10] = { 0x00u, 0x0Bu, 1u, 2u, 6u, 2u, 0u, 0u, BR_SCO_PKT_BYTES, 0x55u };
	for (int k = 0; k < 2; k++) {
		send_vendor(&W.n[k], BR_VS_SCO_ADD, add, 10u);
		need(W.n[k].h.last_status == 0u);
		voice_on(&W.n[k]);
	}
	run_until(NULL, 40u);
	save(ST_AES_ESCO);
}

/* ==== One input ==== */

/* Simulator events of one input: a run of "a longer time" would otherwise take 10 s and count as a hang. */
#define STEPS_MAX 6000u
static uint32_t g_steps;

static void run_steps(uint32_t n)
{
	while (n-- > 0u && g_steps < STEPS_MAX && step()) {
		g_steps++;
	}
}

static void take_data(void)
{
	F.len = u8();
	for (uint16_t i = 0; i < F.len; i++) {
		F.data[i] = u8();
	}
}

static void one_step(void)
{
	const uint8_t op = u8();
	node_t *n = &W.n[(op >> 7) & 1u];
	switch (op & 0x0Fu) {
	case 0: /* time */
		run_steps(1u + u8());
		break;
	case 1: /* the next packet: another header */
		F.skip   = (uint8_t)((op >> 4) & 3u);
		F.type   = u8();
		F.bits   = u8();
		F.header = true;
		run_steps(24u);
		break;
	case 2: /* other contents */
		F.skip = (uint8_t)((op >> 4) & 3u);
		take_data();
		F.body = true;
		run_steps(24u);
		break;
	case 3: /* both */
		F.skip   = (uint8_t)((op >> 4) & 3u);
		F.type   = u8();
		F.bits   = u8();
		take_data();
		F.header = F.body = true;
		run_steps(24u);
		break;
	case 4: /* a voice packet */
		F.skip = (uint8_t)((op >> 4) & 3u);
		F.bits = u8();
		take_data();
		F.sync = true;
		run_steps(24u);
		break;
	case 5: /* wrong bits on the air */
		F.air_n = (uint8_t)(1u + ((op >> 4) & 7u));
		for (uint8_t i = 0; i < F.air_n; i++) {
			F.air_bit[i] = (uint16_t)(u8() | ((uint16_t)(u8() & 7u) << 8));
		}
		F.air_cut = u8() & 0x3Fu;
		F.air     = true;
		run_steps(12u);
		break;
	case 6: /* a frame from a host, up to the 672 bytes an ACL packet of the engine takes */
		send_sdu(n, (uint16_t)(4u + (664u * (uint32_t)u8()) / 255u));
		break;
	case 7: { /* an LMP PDU from a host: 1 to 17 bytes (btc_lmp.cpp sends no other) */
		uint8_t pdu[17];
		const uint8_t len = (uint8_t)(1u + u8() % 17u);
		for (uint8_t i = 0; i < len; i++) {
			pdu[i] = u8();
		}
		send_lmp(n, pdu, len);
		break;
	}
	case 8: /* silence */
		n->deaf = !n->deaf;
		run_steps(8u);
		break;
	case 9: { /* a hop map with an instant, from the central */
		uint8_t afh[13] = { 0x00u, 0x0Bu, 1u };
		for (int i = 0; i < 10; i++) {
			afh[3 + i] = u8();
		}
		send_vendor(&W.n[C], BR_VS_SET_AFH, afh, sizeof(afh));
		break;
	}
	case 10: { /* a synchronous link added or removed */
		const uint8_t v = u8();
		uint8_t add[10] = { 0x00u, 0x0Bu, v & 1u, 2u, (v & 2u) ? 12u : 6u, (uint8_t)(v >> 5), (v & 4u) ? 2u : 0u, 0u,
		                    BR_SCO_PKT_BYTES, 0x55u };
		send_vendor(n, (v & 8u) ? BR_VS_SCO_REMOVE : BR_VS_SCO_ADD, add, (v & 8u) ? 2u : 10u);
		break;
	}
	case 11: { /* a disconnection by the host */
		const uint8_t disc[] = { 0x01u, 0x06u, 0x04u, 0x03u, 0x00u, 0x0Bu, 0x13u };
		send_h4(n, disc, sizeof(disc));
		run_steps(40u);
		break;
	}
	case 12: { /* scanning on or off */
		const uint8_t scan[] = { 0x01u, 0x1Au, 0x0Cu, 0x01u, (uint8_t)(u8() & 3u) };
		send_h4(n, scan, sizeof(scan));
		break;
	}
	case 13: { /* Sniff mode, with parameters that make sense for the most part */
		const uint8_t v = u8(), t = u8();
		const uint16_t slots = (uint16_t)(12u + 2u * (t & 0x7Fu) + ((t & 0x80u) ? 600u : 0u));
		const uint16_t d     = (uint16_t)((v & 0x40u) ? (slots - 2u) : (v & 0x80u) ? 3u : 0u);
		const uint8_t s[13]  = { 0x00u, 0x0Bu, (uint8_t)(v & 7u), n == &W.n[P] ? 1u : 0u, (uint8_t)((v >> 3) & 2u),
		                         (uint8_t)d, (uint8_t)(d >> 8), (uint8_t)slots, (uint8_t)(slots >> 8),
		                         (uint8_t)(1u + ((v >> 3) & 1u) * 3u), 0u, (uint8_t)((v >> 5) & 1u), 0u };
		send_vendor(n, BR_VS_SNIFF, s, (v & 7u) == 7u ? 4u : sizeof(s));
		break;
	}
	default: /* a longer time */
		run_steps(8u * (1u + (uint32_t)u8()));
		break;
	}
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static bool ready;
	if (!ready) {
		stages();
		ready = true;
	}
	if (size < 2u) {
		return 0;
	}
	memset(&F, 0, sizeof(F));
	g_steps = 0u;
	g_in    = data;
	g_left  = size;
	const uint8_t first = u8();
	load(first % STAGES);
	W.c6 = (first & 0x40u) != 0u; /* the peripheral receives as an ESP32-C6 does */
	for (int i = 0; i < 64 && g_left > 0u; i++) {
		one_step();
	}
	g_steps = 0u;
	run_steps(200u);
	return 0;
}
