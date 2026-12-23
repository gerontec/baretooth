/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Local change: bench probes of the peripheral role's timing on the ESP32-C6 (docs/re/c6-slave-timing.md, section 11
 * and "Probe results"). Built only with -DSOFTBR_C6_PROBE=<phases> (a bit mask, see br_c6_probe_main); the example
 * calls br_c6_probe_main() instead of connecting. Another board sends the packets: a central in inquiry sends ID
 * packets on the GIAC access code, 8 frequencies at a time for 0.64 s each, one ID every 10 ms on each. The RX
 * probes stay on a frequency while it brings IDs and move to the next one of the list when a window stays empty.
 * Every event is printed as one line ("PR ...") for the analysis on the bench host.
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "br_c6.h"

#define GIAC_AA 0x331A3AE2u
#define GIAC_SW 0x4E7A2CCE331A3AE2ull

#ifndef SOFTBR_C6_PROBE
#define SOFTBR_C6_PROBE 1
#endif

/* GIAC inquiry frequencies (2402 + n MHz) that a sniffer centred on 2440 MHz sees at 8 MS/s */
static const uint8_t k_near[] = { 39, 41, 35, 37 };
/* all 32 */
static const uint8_t k_all[] = { 55, 71, 39, 10, 57, 73, 41, 75, 43, 59, 27, 77, 45, 61, 29, 0,
                                 47, 63, 31, 2, 49, 65, 33, 4, 51, 67, 35, 6, 53, 69, 37, 8 };

static uint8_t s_ci;
static bool s_hit;
static uint32_t s_stamp; /* of the last ID heard */

static void pr_print(const char *tag)
{
	br_c6_pr_ev_t e;
	while (br_c6_pr_ev_pop(&e)) {
		static const char *const k[] = { "?", "END", "RX", "TX", "REPLY", "WATCH" };
		if (e.kind == BR_PR_EV_END && e.stamp != 0u) {
			s_hit   = true;
			s_stamp = e.stamp;
		}
		printf("PR %s %s s%u t=%lu latch=%lu st=%08lx stamp=%lu stat=%08lx hdr=%02x len=%u a=%lu b=%lu c=%lu d=%ld "
		       "data=%02x%02x%02x%02x%02x%02x%02x%02x\n",
				tag, k[e.kind < 6u ? e.kind : 0u], e.slot, (unsigned long)e.t, (unsigned long)e.latch,
				(unsigned long)e.state, (unsigned long)e.stamp, (unsigned long)e.status, e.hdr, e.len,
				(unsigned long)e.a, (unsigned long)e.b, (unsigned long)e.c, (long)e.d, e.data[0], e.data[1],
				e.data[2], e.data[3], e.data[4], e.data[5], e.data[6], e.data[7]);
	}
}

static int pr_cmd(const br_c6_pr_cmd_t *c, const char *tag)
{
	br_c6_pr_out_t o;
	const int rc = br_c6_pr_exec(c, &o);
	printf("PR %s CMD op=%u ch=%u rc=%d slot=%u/%u now=%lu sch11=%lu w2=%lu sch12=%lu\n", tag, c->op, c->chan, rc,
			o.slot, o.slot2, (unsigned long)o.now, (unsigned long)o.sch11, (unsigned long)o.word2,
			(unsigned long)o.sch12);
	return rc;
}

static void pr_free(const char *tag)
{
	const br_c6_pr_cmd_t c = { .op = BR_PR_FREE };
	br_c6_pr_out_t o;
	(void)br_c6_pr_exec(&c, &o);
	pr_print(tag);
}

static void pr_proc(uint16_t us)
{
	const br_c6_pr_cmd_t c = { .op = BR_PR_PROC, .arg = us };
	pr_cmd(&c, "proc");
}

/* One RX window on the current frequency; moves to the next frequency of the list when it stays empty. */
static void pr_rx(const char *tag, const uint8_t *list, size_t n, br_c6_pr_cmd_t c, uint32_t wait_ms)
{
	c.op   = BR_PR_RX;
	c.chan = list[s_ci % n];
	c.aa   = GIAC_AA;
	c.sw   = GIAC_SW;
	s_hit  = false;
	pr_cmd(&c, tag);
	vTaskDelay(pdMS_TO_TICKS(wait_ms));
	pr_print(tag);
	if (c.reply != 0u) {
		pr_free(tag);
	}
	if (!s_hit) {
		s_ci++;
	}
}

/* Phase 1 (P7, P13a): RX windows with the END interrupt unmasked, for several length caps, until each cap has
 * received `want` IDs (or 200 windows passed). */
static void phase_end_cap(int want)
{
	static const uint8_t caps[] = { 40, 20, 8, 4, 2, 1, 0 };
	for (size_t i = 0; i < sizeof(caps); i++) {
		int got = 0;
		for (int r = 0; r < 200 && got < want; r++) {
			char tag[16];
			snprintf(tag, sizeof(tag), "cap%u", caps[i]);
			const br_c6_pr_cmd_t c = { .cap = caps[i], .end_irq = true, .start_in = 3000u, .win = 21000u };
			pr_rx(tag, k_all, sizeof(k_all), c, 30);
			got += s_hit ? 1 : 0;
		}
	}
}

/* Phase 16: when does an RX item start listening? A window of `win` us 3 ms ahead, nothing sent on its frequency
 * (2402 MHz + 20): the END of the empty window shows where its sync search ended. */
static void phase_rx_start(bool timed)
{
	static const uint32_t starts[] = { 3000, 1000, 400 };
	static const uint32_t wins[] = { 1000, 5000 };
	for (size_t i = 0; i < 3; i++) {
		for (size_t j = 0; j < 2; j++) {
			for (int r = 0; r < 3; r++) {
				char tag[24];
				snprintf(tag, sizeof(tag), "rxs%d_%lu_%lu", timed, (unsigned long)starts[i], (unsigned long)wins[j]);
				br_c6_pr_cmd_t c = { .op = BR_PR_RX, .chan = 20, .aa = GIAC_AA, .end_irq = true,
				                     .start_in = starts[i], .win = wins[j], .timed = timed };
				pr_cmd(&c, tag);
				vTaskDelay(pdMS_TO_TICKS(12));
				pr_print(tag);
			}
		}
	}
}

/* Phase 64 (P13, P14, P3 in the case that matters): the next ID of a frequency comes 10 ms after the last one, so a
 * short window is laid on it with no length cap (GIAC: length byte 44, the RX ends 433 us after the ID's start) and
 * a TX item 625 us after the ID is queued behind it. The END interrupt leaves it, changes it or withdraws it.
 * off_us moves the window off the ID, for windows that stay empty. */
/* Finds a frequency that brings IDs; false: none in 400 windows. */
static bool find_id(void)
{
	for (int r = 0; r < 400; r++) {
		const br_c6_pr_cmd_t f = { .cap = 1, .end_irq = true, .start_in = 1000u, .win = 21000u };
		pr_rx("find", k_near, sizeof(k_near), f, 25);
		if (s_hit) {
			return true;
		}
	}
	return false;
}

/* One window on the next ID of the current frequency (off_us beside it); shift: the access address is sync word bits
 * shift..shift+31, which moves the length byte. False: the window stayed empty. */
static bool one_on_id(const char *tag, br_c6_pr_cmd_t c, uint32_t off_us, uint8_t shift)
{
	const uint32_t now = br_c6_now_us(NULL);
	uint32_t p = s_stamp - 40u;
	while ((int32_t)(p - now) < 4000) {
		p += 10000u;
	}
	c.op      = BR_PR_RX;
	c.chan    = k_near[s_ci % sizeof(k_near)];
	c.aa      = (uint32_t)(GIAC_SW >> shift);
	c.sw      = GIAC_SW;
	c.end_irq = true;
	c.at      = p - 30u + off_us;
	c.win     = 60u + 90u;
	if (c.chain != 0u) {
		c.tx_at = p + 625u + off_us;
	}
	if (c.watch_to != 0u) {
		c.watch_to += p;
	}
	const uint32_t old = s_stamp;
	printf("PR %s P=%lu\n", tag, (unsigned long)(p + off_us));
	pr_cmd(&c, tag);
	vTaskDelay(pdMS_TO_TICKS((p + off_us - now) / 1000u + 4u));
	s_stamp = 0u;
	pr_print(tag);
	const bool heard = s_stamp != 0u;
	s_stamp = heard ? s_stamp - shift : old;
	return heard;
}

static void phase_chain(int reps, uint8_t shift, int from, int to, int untimed)
{
	for (int mode = from; mode <= to; mode++) {
		for (int timed = 1; timed >= (untimed ? 0 : 1); timed--) {
			for (uint32_t off = 0; off <= 3000u; off += 3000u) {
				int done = 0;
				while (done < reps && find_id()) {
					int miss = 0;
					while (miss < 2 && done < reps) {
						char tag[24];
						snprintf(tag, sizeof(tag), "ch%d_t%d_o%lu_k%u", mode, timed, (unsigned long)off, shift);
						const br_c6_pr_cmd_t c = { .timed = timed != 0, .chain = (uint8_t)mode };
						const bool heard = one_on_id(tag, c, off, shift);
						done++;
						if (off == 0u) {
							miss = heard ? 0 : miss + 1;
						} else if ((done % 8) == 0) {
							break;
						}
					}
				}
				pr_free("chain");
			}
		}
	}
}

/* Phase 128 (P11 and the shifted access address): when the bytes land, and the RX end for other length bytes. */
static void phase_watch(int reps)
{
	static const uint8_t shifts[] = { 0, 1, 3, 4, 8 };
	for (size_t i = 0; i < sizeof(shifts); i++) {
		int done = 0;
		for (int r = 0; r < 60 && done < reps && find_id(); r++) {
			char tag[24];
			snprintf(tag, sizeof(tag), "watch_k%u", shifts[i]);
			const br_c6_pr_cmd_t c = { .timed = true, .watch_to = (done & 1) ? 600u : 0u };
			if (one_on_id(tag, c, 0u, shifts[i])) {
				done++;
			}
		}
	}
}

/* Phase 2/4 (P12, P1 at the ISR): the END interrupt answers with an ID on the same frequency (GIAC sync word), by the
 * fast restart (mode 1) or a scheduler insert from the interrupt (mode 2), reply_at after the RX stamp. The sniffer
 * measures the distance between the central's ID and ours. */
static void phase_reply(uint8_t mode, uint8_t cap, int32_t reply_at, int want)
{
	int got = 0;
	for (int r = 0; r < 600 && got < want; r++) {
		char tag[24];
		snprintf(tag, sizeof(tag), "rep%u_c%u_%ld", mode, cap, (long)reply_at);
		const br_c6_pr_cmd_t c = { .cap = cap, .end_irq = true, .reply = mode, .start_in = 3000u, .win = 21000u,
		                           .reply_at = reply_at };
		pr_rx(tag, k_near, sizeof(k_near), c, 30);
		got += s_hit ? 1 : 0;
	}
}

/* Phase 8 (P1): a lone TX item d us after now, for the insert limit and the air time (END latch - sch[11]). */
static void phase_tx_lead(void)
{
	static const uint16_t ds[] = { 20, 30, 40, 50, 60, 80, 120, 160, 200, 250, 300, 400 };
	static const uint16_t procs[] = { 100, 40, 10 };
	for (size_t p = 0; p < sizeof(procs) / sizeof(procs[0]); p++) {
		pr_proc(procs[p]);
		for (size_t i = 0; i < sizeof(ds) / sizeof(ds[0]); i++) {
			for (int r = 0; r < 4; r++) {
				char tag[24];
				snprintf(tag, sizeof(tag), "tx_p%u_d%u", procs[p], ds[i]);
				const br_c6_pr_cmd_t c = { .op = BR_PR_TX, .chan = 39, .end_irq = true, .sw = GIAC_SW,
				                           .start_in = ds[i], .tx_len = (r & 1) ? 20u : 0u };
				pr_cmd(&c, tag);
				vTaskDelay(pdMS_TO_TICKS(5));
				pr_print(tag);
			}
		}
	}
	pr_proc(100);
}

/* Phase 32 (P3, P-e): a DH1 every few ms on 2441 MHz; every other one is changed k us before its BLE frame starts:
 * mode 1 its header (ARQN), 2 turned into an RX item (withdrawn), 3 replaced by a NULL. The others are unchanged
 * markers of the run. The sniffer tells what went out. */
static void phase_late(uint32_t run_ms)
{
	static const int16_t ks[] = { 200, 120, 80, 60, 40, 20, 0, -40 };
	static const uint8_t modes[] = { 1, 2, 3 };
	for (size_t m = 0; m < sizeof(modes); m++) {
		for (size_t i = 0; i < sizeof(ks) / sizeof(ks[0]); i++) {
			const TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(run_ms);
			uint8_t seq = 0;
			printf("PR late run mode=%u k=%d\n", modes[m], ks[i]);
			while ((int32_t)(xTaskGetTickCount() - end) < 0) {
				const br_c6_pr_cmd_t c = { .op = BR_PR_LATE, .chan = 39, .sw = GIAC_SW, .reply_at = ks[i],
				                           .late = (seq & 1u) ? 4u : modes[m], .seq = seq, .tx_len = modes[m] };
				br_c6_pr_out_t o;
				(void)br_c6_pr_exec(&c, &o);
				if (seq < 4u) {
					printf("PR late m%u k%d seq%u rc=%ld patch=%lu..%lu frame=%lu\n", modes[m], ks[i], seq,
							(long)o.rc, (unsigned long)o.now, (unsigned long)o.word2,
							(unsigned long)(o.sch11 + 91u));
				}
				seq++;
				vTaskDelay(1);
				br_c6_pr_ev_t e;
				while (br_c6_pr_ev_pop(&e)) {
				}
			}
			pr_free("late");
		}
	}
}

/* Phase 512 (P9, P10): receptions through the nRF52-style registers with the controller idle, on the GIAC access code
 * of a central in inquiry: N bytes after the access address with no length field (the ID's sync word has 4 more, the
 * rest is what the air brings), the controller's own packet format for comparison, an answer by TIFS, the bit counter.
 * `want` IDs for each setting (or 300 tries). */
static void phase_direct(int want)
{
	static const struct { uint8_t n; uint8_t late; uint16_t tifs; const char *tag; } k[] = {
		{ 4, 0, 0, "N4" }, { 20, 0, 0, "N20" }, { 60, 0, 0, "N60" }, { 200, 0, 0, "N200" }, { 0, 1, 0, "ctl" },
		{ 20, 0, 500, "N20 tifs500" }, { 20, 0, 150, "N20 tifs150" }, { 20, 2, 0, "N20 bcc64" },
	};
	static const char *const evn[] = { "READY", "ADDRESS", "PAYLOAD", "END", "DISABLED" };
	for (size_t v = 0; v < sizeof k / sizeof k[0]; v++) {
		int got = 0;
		for (int r = 0; r < 300 && got < want; r++) {
			const br_c6_pr_cmd_t c = { .op = BR_PR_DIRECT, .chan = k_all[s_ci % sizeof(k_all)], .aa = GIAC_AA,
			                           .cap = k[v].n, .late = k[v].late, .arg = k[v].tifs, .win = 12000u };
			br_c6_pr_out_t o;
			const int rc = br_c6_pr_exec(&c, &o);
			const br_c6_pr_direct_t *d = &g_br_pr_direct;
			if (d->storm > 1u) {
				printf("PD storm %lu after %s: st %08lx/%08lx ev %lx %lx %lx %lx %lx en %08lx/%08lx\n",
				       (unsigned long)d->storm, k[v].tag, (unsigned long)d->storm_st0, (unsigned long)d->storm_st1,
				       (unsigned long)d->storm_ev[0], (unsigned long)d->storm_ev[1], (unsigned long)d->storm_ev[2],
				       (unsigned long)d->storm_ev[3], (unsigned long)d->storm_ev[4], (unsigned long)d->en0,
				       (unsigned long)d->en1);
			}
			bool addr = false;
			for (int i = 0; i < d->n_ev; i++) {
				addr |= (d->ev[i] == 0x41u);
			}
			if (!addr) {
				s_ci++;
				if (rc < 0 || r < 3) {
					/* what the radio did without a packet: its events, state, the BLE clock */
					printf("PD %s miss ch=%u rc=%d n_ev=%u st=%lu/%lu bleclk+%lu pcnf=%08lx/%08lx tifs=%lu bcc=%lu ev:",
					       k[v].tag, c.chan, rc, d->n_ev, (unsigned long)d->state_before,
					       (unsigned long)d->state_after, (unsigned long)(d->clk1 - d->clk0),
					       (unsigned long)d->pcnf0_read, (unsigned long)d->pcnf1_read, (unsigned long)d->tifs_read,
					       (unsigned long)d->bcc_read);
					for (int i = 0; i < d->n_ev; i++) {
						printf(" %02x@%ld", d->ev[i], (long)(d->ev_t[i] - d->t0));
					}
					printf("\n");
				}
				/* the LL task spends the whole wait in the probe: without a pause the idle task never runs (task
				 * watchdog, 2026-12-18) */
				vTaskDelay(pdMS_TO_TICKS(rc < 0 ? 20 : 10));
				continue;
			}
			got++;
			printf("PD %s ch=%u rc=%d en=%08lx/%08lx bleclk+%lu tifs=%lu bcc=%lu pcnf=%08lx/%08lx st=%lu/%lu int=%08lx/%08lx written=%u data=",
			       k[v].tag, c.chan, rc, (unsigned long)d->en0, (unsigned long)d->en1, (unsigned long)(d->clk1 - d->clk0), (unsigned long)d->tifs_read, (unsigned long)d->bcc_read,
			       (unsigned long)d->pcnf0_read, (unsigned long)d->pcnf1_read, (unsigned long)d->state_before,
			       (unsigned long)d->state_after, (unsigned long)d->int0_st, (unsigned long)d->int1_st, d->written);
			for (int i = 0; i < 16; i++) {
				printf("%02x", d->data[i]);
			}
			printf(" ev:");
			for (int i = 0; i < d->n_ev; i++) {
				const uint8_t e = d->ev[i];
				printf(" %s@%ld", e >= 0x40u && e <= 0x44u ? evn[e - 0x40u] : (e == 0x4au ? "BCMATCH" : "?"),
				       (long)(d->ev_t[i] - d->t0));
			}
			printf("\n");
			vTaskDelay(pdMS_TO_TICKS(5));
		}
		printf("PD %s done: %d\n", k[v].tag, got);
	}
}

/* SOFTBR_C6_PROBE bits: 1 END and length cap, 2 reply by fast restart, 4 reply by insert, 8 TX insert lead,
 * 16 RX start, 32 late change of a queued TX, 64 a TX queued behind an RX,
 * 128 when received bytes land, 256 a blank item made a TX by the END interrupt, 512 the nRF52-style registers */
void br_c6_probe_main(void)
{
	vTaskDelay(pdMS_TO_TICKS(1500));
	const br_c6_pr_cmd_t sc = { .op = BR_PR_STATS };
	pr_cmd(&sc, "stats");
	const unsigned phases = (unsigned)SOFTBR_C6_PROBE;
	printf("PR start phases=0x%x\n", phases);
	for (int round = 0;; round++) {
		if (phases & 512u) {
			phase_direct(8);
		}
		if (phases & 16u) {
			phase_rx_start(false);
			phase_rx_start(true);
		}
		if (phases & 32u) {
			phase_late(10000);
		}
		if (phases & 8u) {
			phase_tx_lead();
		}
		if (phases & 1u) {
			phase_end_cap(6);
		}
		if (phases & 2u) {
			phase_reply(1, 4, 585, 40);
		}
		if (phases & 4u) {
			pr_proc(40);
			phase_reply(2, 4, 585, 40);
			pr_proc(100);
		}
		if (phases & 64u) {
			pr_proc(10);
			phase_chain(60, 0, 1, 3, 1);
			phase_chain(40, 4, 1, 3, 1);
			pr_proc(100);
		}
		if (phases & 256u) {
			pr_proc(10);
			phase_chain(60, 0, 6, 8, 0);
			pr_proc(100);
		}
		if (phases & 128u) {
			phase_watch(8);
		}
		pr_cmd(&sc, "stats");
		printf("PR round %d done\n", round);
		vTaskDelay(pdMS_TO_TICKS(2000));
	}
}
