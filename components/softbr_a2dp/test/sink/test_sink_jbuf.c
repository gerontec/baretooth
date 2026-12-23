/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Host tests of the sink's jitter buffer and drift correction (src/sink_jbuf.c):
 *  1. priming: silence until the target is in, then the input in order (after the fade-in)
 *  2. underrun: the rest plays, then silence, one underrun counted, priming again
 *  3. overrun: the oldest frames go, down to the target; the buffer never holds more than its capacity
 *  4. draining after the stream stops, without an underrun
 *  5. the gap filled for lost packets
 *  6. drift: a source whose clock is 300 ppm fast or slow against the output's, for a simulated hour, with packets
 *     late by a random amount and now and then held back for up to 80 ms: no underrun and no overrun, the fill
 *     within its bounds, the average within the band, and the output a continuous waveform (no step larger than the
 *     signal's own, no silence) whose length differs from the input's by the corrections alone.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sink_jbuf.h"

#ifndef M_PI /* -std=c11 on glibc leaves it out */
#define M_PI 3.14159265358979323846
#endif

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            printf("FAIL [%s:%d]: ", __FILE__, __LINE__);                   \
            printf(__VA_ARGS__);                                            \
            printf("\n");                                                   \
            return 1;                                                       \
        }                                                                   \
    } while (0)

#define BLOCK 256u

static int16_t s_buf[2u * 40000u];

static void ramp(int16_t *pcm, uint32_t frames, uint32_t first)
{
    for (uint32_t i = 0; i < frames; i++) {
        pcm[2u * i]      = (int16_t)((first + i) % 30000u);
        pcm[2u * i + 1u] = (int16_t)(-(int32_t)((first + i) % 30000u));
    }
}

static int test_priming_underrun(void)
{
    sink_jbuf_t jb;
    const uint32_t cap = sink_jbuf_capacity(100u, 48000u);
    CHECK(cap == 4800u + 960u + 2u * 1920u + 2u, "capacity %u", (unsigned)cap);
    sink_jbuf_init(&jb, s_buf, cap, 1000u);
    sink_jbuf_start(&jb, 48000u, 100u);
    CHECK(jb.target == 4800u && jb.state == SINK_JBUF_PRIMING, "target 100 ms at 48 kHz");

    int16_t in[2u * 128u], out[2u * BLOCK];
    uint32_t written = 0u, got = 0u;
    /* Priming: 128 frames in for each block out, silence until the target is in. */
    while (jb.state == SINK_JBUF_PRIMING) {
        ramp(in, 128u, written);
        sink_jbuf_write(&jb, in, 128u);
        written += 128u;
        if (jb.state != SINK_JBUF_PRIMING) {
            break;
        }
        CHECK(sink_jbuf_read(&jb, out, BLOCK) == 0u, "no audio while priming");
        for (uint32_t i = 0; i < 2u * BLOCK; i++) {
            CHECK(out[i] == 0, "silence while priming");
        }
    }
    CHECK(written == 4864u && jb.fill == 4864u, "running from the write that reached the target (%u)",
          (unsigned)written);
    /* No more input: everything plays in order, then silence and one underrun. */
    for (;;) {
        const uint32_t a = sink_jbuf_read(&jb, out, BLOCK);
        for (uint32_t i = 0; i < a; i++) {
            const uint32_t n = got + i;
            if (n >= SINK_JBUF_FADE) {
                CHECK(out[2u * i] == (int16_t)(n % 30000u) && out[2u * i + 1u] == -(int16_t)(n % 30000u),
                      "frame %u in order", (unsigned)n);
            } else {
                CHECK(abs(out[2u * i]) <= (int)n, "fade-in");
            }
        }
        for (uint32_t i = a; i < BLOCK; i++) {
            CHECK(out[2u * i] == 0 && out[2u * i + 1u] == 0, "silence after the underrun");
        }
        got += a;
        if (a < BLOCK) {
            break;
        }
    }
    CHECK(got == written, "every frame written came out (%u of %u)", (unsigned)got, (unsigned)written);
    CHECK(jb.st.underruns == 1u && jb.state == SINK_JBUF_PRIMING, "one underrun, priming again");
    CHECK(jb.st.removed == 0u && jb.st.inserted == 0u, "no correction without a long-term offset");
    CHECK(sink_jbuf_read(&jb, out, BLOCK) == 0u && jb.st.underruns == 1u, "an empty buffer does not count again");
    /* Input again: priming to the target once more. */
    for (uint32_t k = 0; k < 37u; k++) {
        ramp(in, 128u, k * 128u);
        sink_jbuf_write(&jb, in, 128u);
    }
    CHECK(jb.state == SINK_JBUF_PRIMING && sink_jbuf_read(&jb, out, BLOCK) == 0u, "below the target: silence");
    sink_jbuf_write(&jb, in, 128u);
    CHECK(jb.state == SINK_JBUF_RUNNING && sink_jbuf_read(&jb, out, BLOCK) == BLOCK, "at the target: audio");
    printf("  priming and underrun: silence until %u frames (100 ms), then all %u frames in order\n",
           (unsigned)jb.target, (unsigned)written);
    return 0;
}

static int test_overrun(void)
{
    sink_jbuf_t jb;
    const uint32_t cap = sink_jbuf_capacity(60u, 44100u);
    sink_jbuf_init(&jb, s_buf, cap, 0u); /* without drift correction: the order of what is kept shows */
    sink_jbuf_start(&jb, 44100u, 60u);
    int16_t in[2u * 128u], out[2u * BLOCK];
    uint32_t written = 0u;
    uint32_t most    = 0u;
    for (uint32_t k = 0; k < 3u * cap / 128u; k++) {
        ramp(in, 128u, written);
        sink_jbuf_write(&jb, in, 128u);
        written += 128u;
        most = jb.fill > most ? jb.fill : most;
    }
    CHECK(most <= cap, "never more than the capacity (%u of %u)", (unsigned)most, (unsigned)cap);
    CHECK(jb.st.overruns >= 2u && jb.st.overrun_frames + jb.fill == written, "the oldest dropped and counted");
    /* What is kept is the newest, in order. */
    const uint32_t first = written - jb.fill;
    uint32_t n = 0u;
    while (jb.fill > 0u) {
        const uint32_t a = sink_jbuf_read(&jb, out, BLOCK);
        for (uint32_t i = 0; i < a; i++, n++) {
            if (n >= SINK_JBUF_FADE) {
                CHECK(out[2u * i] == (int16_t)((first + n) % 30000u), "the newest frames kept, in order");
            }
        }
    }
    printf("  overrun: %u writes of 128 into %u frames: %u overruns, at most %u frames held\n",
           (unsigned)(written / 128u), (unsigned)cap, (unsigned)jb.st.overruns, (unsigned)most);
    return 0;
}

static int test_drain(void)
{
    sink_jbuf_t jb;
    sink_jbuf_init(&jb, s_buf, sink_jbuf_capacity(50u, 48000u), 1000u);
    sink_jbuf_start(&jb, 48000u, 50u);
    int16_t in[2u * 128u], out[2u * BLOCK];
    for (uint32_t k = 0; k < 30u; k++) {
        ramp(in, 128u, k * 128u);
        sink_jbuf_write(&jb, in, 128u);
    }
    CHECK(jb.state == SINK_JBUF_RUNNING, "running");
    sink_jbuf_stop(&jb);
    CHECK(jb.state == SINK_JBUF_DRAINING, "draining");
    uint32_t got = 0u;
    for (int k = 0; k < 40; k++) {
        got += sink_jbuf_read(&jb, out, BLOCK);
    }
    CHECK(got == 30u * 128u && jb.state == SINK_JBUF_IDLE && jb.st.underruns == 0u,
          "played out (%u frames), idle, no underrun", (unsigned)got);
    /* Priming that stops before the target plays out too. */
    sink_jbuf_start(&jb, 48000u, 50u);
    sink_jbuf_write(&jb, in, 128u);
    sink_jbuf_stop(&jb);
    CHECK(sink_jbuf_read(&jb, out, BLOCK) == 128u && jb.state == SINK_JBUF_IDLE, "a short stream plays out");
    sink_jbuf_flush(&jb);
    CHECK(jb.fill == 0u && jb.state == SINK_JBUF_IDLE, "flush");
    printf("  drain: what was left played out after the stream stopped, no underrun\n");
    return 0;
}

static int test_gap(void)
{
    CHECK(sink_jbuf_gap(1000u, 1000u, true, 5000u) == 0u, "on time");
    CHECK(sink_jbuf_gap(1000u, 1896u, true, 5000u) == 896u, "one packet of 7 frames lost");
    CHECK(sink_jbuf_gap(1000u, 1896u, false, 5000u) == 0u, "no lost packet: not filled");
    CHECK(sink_jbuf_gap(1000u, 900u, true, 5000u) == 0u, "backwards: not filled");
    CHECK(sink_jbuf_gap(1000u, 9000u, true, 5000u) == 0u, "too long: not filled");
    CHECK(sink_jbuf_gap(0xFFFFFF00u, 0x00000280u, true, 5000u) == 0x380u, "across the wrap");
    sink_jbuf_t jb;
    sink_jbuf_init(&jb, s_buf, sink_jbuf_capacity(50u, 48000u), 1000u);
    sink_jbuf_start(&jb, 48000u, 50u);
    sink_jbuf_write_silence(&jb, 896u);
    CHECK(jb.fill == 896u && jb.st.concealed == 896u, "silence written and counted");
    printf("  lost packets: their samples filled with silence (sequence gap and timestamp gap together)\n");
    return 0;
}

/* ---- drift ---- */

static uint64_t s_rng = 0x9E3779B97F4A7C15ull;
static double rnd(void)
{
    s_rng ^= s_rng >> 12;
    s_rng ^= s_rng << 25;
    s_rng ^= s_rng >> 27;
    return (double)((s_rng * 2685821657736338717ull) >> 11) / 9007199254740992.0;
}

typedef struct {
    const char *name;
    uint32_t    rate;
    double      ppm;        /* the source's clock against the output's: > 0 faster */
    uint32_t    frames;     /* SBC frames (128 samples) per media packet */
    double      seconds;
    uint32_t    target_ms;
    uint32_t    max_ppm;
    double      max_err_ms; /* how far the average may be from the target; 0: the controller's band */
} drift_case_t;

/* Two sines (L 440 Hz, R 330 Hz) from rotating phasors, continuous across packets. */
typedef struct {
    double c[2], s[2], cw[2], sw[2];
    uint32_t n;
} osc_t;

static void osc_init(osc_t *o, uint32_t rate)
{
    const double f[2] = { 440.0, 330.0 };
    for (int ch = 0; ch < 2; ch++) {
        o->c[ch] = 1.0;
        o->s[ch] = 0.0;
        o->cw[ch] = cos(2.0 * M_PI * f[ch] / rate);
        o->sw[ch] = sin(2.0 * M_PI * f[ch] / rate);
    }
    o->n = 0u;
}

static void osc_run(osc_t *o, int16_t *pcm, uint32_t frames)
{
    static const double amp[2] = { 8000.0, 6000.0 };
    for (uint32_t i = 0; i < frames; i++) {
        for (int ch = 0; ch < 2; ch++) {
            pcm[2u * i + (uint32_t)ch] = (int16_t)lrint(amp[ch] * o->s[ch]);
            const double c = o->c[ch] * o->cw[ch] - o->s[ch] * o->sw[ch];
            const double s = o->s[ch] * o->cw[ch] + o->c[ch] * o->sw[ch];
            o->c[ch] = c;
            o->s[ch] = s;
        }
        if (++o->n % 4096u == 0u) {
            for (int ch = 0; ch < 2; ch++) {
                const double m = 1.0 / sqrt(o->c[ch] * o->c[ch] + o->s[ch] * o->s[ch]);
                o->c[ch] *= m;
                o->s[ch] *= m;
            }
        }
    }
}

static int drift_run(const drift_case_t *dc)
{
    static int16_t buf[2u * 40000u];
    sink_jbuf_t jb;
    const uint32_t cap = sink_jbuf_capacity(dc->target_ms, 48000u);
    CHECK(cap <= 40000u, "test buffer");
    sink_jbuf_init(&jb, buf, cap, dc->max_ppm);
    sink_jbuf_start(&jb, dc->rate, dc->target_ms);

    const uint32_t P          = dc->frames * 128u;
    const double   src_period = 1.0 / (dc->rate * (1.0 + dc->ppm * 1e-6)); /* s per source sample */
    const uint64_t total_out  = (uint64_t)(dc->seconds * dc->rate);
    /* The largest step between two samples of the input: the sines' slopes; a correction stretches it by 1/SLEW. */
    const double max_step = (8000.0 * 2.0 * M_PI * 440.0 / dc->rate) * (1.0 + 1.0 / SINK_JBUF_SLEW) + 3.0;

    osc_t osc;
    osc_init(&osc, dc->rate);
    int16_t pkt[2u * SINK_JBUF_PACKET_MAX], out[2u * BLOCK];
    uint64_t n_out = 0u, pkt_no = 0u, written = 0u, audio = 0u;
    double   last_delivery = 0.0, stall_until = -1.0;
    double   next_delivery = (P * src_period) + 0.005;
    int32_t  prev[2] = { 0, 0 };
    uint32_t zero_run = 0u, steps_checked = 0u;
    double   worst_step = 0.0, worst_err_ms = 0.0, settle_s = 120.0;
    uint32_t stalls = 0u;
    while (n_out < total_out) {
        const double t = (double)n_out / dc->rate;
        while (next_delivery <= t) {
            osc_run(&osc, pkt, P);
            for (uint32_t f = 0; f < dc->frames; f++) {
                CHECK(sink_jbuf_write(&jb, &pkt[2u * 128u * f], 128u) == 0u, "%s: no overrun at %.1f s", dc->name, t);
            }
            written += P;
            pkt_no++;
            /* The next packet: made when its last sample is, then 5 ms on its way plus up to 15 ms more; every 4 s
             * or so the link holds packets back for 20 to 80 ms (retransmissions), and they come together after. */
            const double made = (double)(pkt_no + 1u) * P * src_period;
            double at = made + 0.005 + 0.015 * rnd();
            if (stall_until < made && rnd() < P * src_period / 4.0) {
                stall_until = made + 0.020 + 0.060 * rnd();
                stalls++;
            }
            if (at < stall_until) {
                at = stall_until;
            }
            next_delivery = at > last_delivery ? at : last_delivery;
            last_delivery = next_delivery;
        }
        const uint32_t a = sink_jbuf_read(&jb, out, BLOCK);
        if (audio > SINK_JBUF_FADE) {
            CHECK(a == BLOCK, "%s: a full block of audio at %.3f s (got %u, underruns %u)", dc->name, t,
                  (unsigned)a, (unsigned)jb.st.underruns);
        }
        for (uint32_t i = 0; i < a; i++, audio++) {
            if (audio > SINK_JBUF_FADE) {
                for (int ch = 0; ch < 2; ch++) {
                    const double d = fabs((double)out[2u * i + (uint32_t)ch] - prev[ch]);
                    worst_step = d > worst_step ? d : worst_step;
                    CHECK(d <= max_step, "%s: a step of %.0f at %.3f s (limit %.0f)", dc->name, d, t, max_step);
                }
                steps_checked++;
                zero_run = (out[2u * i] == 0 && out[2u * i + 1u] == 0) ? zero_run + 1u : 0u;
                CHECK(zero_run < 2u, "%s: silence in the output at %.3f s", dc->name, t);
            }
            prev[0] = out[2u * i];
            prev[1] = out[2u * i + 1u];
        }
        n_out += BLOCK;
        if (t > settle_s && jb.state == SINK_JBUF_RUNNING) {
            const double err = ((double)sink_jbuf_avg(&jb) - jb.target) * 1000.0 / dc->rate;
            worst_err_ms = fabs(err) > worst_err_ms ? fabs(err) : worst_err_ms;
        }
    }
    const double ms = 1000.0 / dc->rate;
    CHECK(jb.st.underruns == 0u && jb.st.overruns == 0u, "%s: underruns %u overruns %u", dc->name,
          (unsigned)jb.st.underruns, (unsigned)jb.st.overruns);
    CHECK(jb.st.fill_max <= cap && jb.st.fill_min > 0u, "%s: fill within 0..capacity", dc->name);
    const double limit_ms = dc->max_err_ms > 0.0 ? dc->max_err_ms : (double)SINK_JBUF_BAND_MS;
    CHECK(worst_err_ms <= limit_ms, "%s: the average %.1f ms from the target (limit %.0f ms)", dc->name,
          worst_err_ms, limit_ms);
    /* Every frame in came out, apart from what is still in the buffer and the corrections (one of which may be under
     * way at the end). */
    const int64_t off = (int64_t)audio - (int64_t)(written - jb.fill + jb.st.inserted - jb.st.removed);
    CHECK(off >= -1 && off <= 1, "%s: frames in and out (%d off)", dc->name, (int)off);
    const double net      = (double)jb.st.removed - (double)jb.st.inserted;
    const double expected = dc->ppm * 1e-6 * (double)total_out;
    CHECK(fabs(net - expected) <= 0.01 * fabs(expected) + (jb.band + jb.target) / 2.0,
          "%s: %.0f frames corrected, the clocks' difference is %.0f", dc->name, net, expected);
    CHECK(jb.st.removed + jb.st.inserted <= (uint64_t)(dc->max_ppm * 1e-6 * (double)total_out) + 1u,
          "%s: never more than %u ppm", dc->name, (unsigned)dc->max_ppm);
    printf("  %-34s %6.0f s, %u ppm limit: fill %.1f..%.1f ms (target %u, capacity %.1f), average within %.1f ms, "
           "%u removed %u inserted (%.0f ppm), %u stalls, largest step %.0f, %u steps checked\n",
           dc->name, dc->seconds, (unsigned)dc->max_ppm, jb.st.fill_min * ms, jb.st.fill_max * ms,
           (unsigned)dc->target_ms, cap * ms, worst_err_ms, (unsigned)jb.st.removed, (unsigned)jb.st.inserted,
           net * 1e6 / (double)total_out, (unsigned)stalls, worst_step, (unsigned)steps_checked);
    return 0;
}

int main(void)
{
    printf("=== A2DP sink: jitter buffer and drift correction ===\n");
    int fails = 0;
    fails += test_priming_underrun();
    fails += test_overrun();
    fails += test_drain();
    fails += test_gap();
    static const drift_case_t k[] = {
        { "48 kHz, source 300 ppm fast", 48000u, 300.0, 7u, 3600.0, 150u, 1000u, 0.0 },
        { "48 kHz, source 300 ppm slow", 48000u, -300.0, 7u, 3600.0, 150u, 1000u, 0.0 },
        { "44.1 kHz, 300 ppm fast, 15 frames", 44100u, 300.0, 15u, 600.0, 150u, 1000u, 0.0 },
        { "44.1 kHz, 300 ppm slow, 15 frames", 44100u, -300.0, 15u, 600.0, 150u, 1000u, 0.0 },
        { "32 kHz, 800 ppm fast, 1000 limit", 32000u, 800.0, 5u, 600.0, 120u, 1000u, 0.0 },
        { "16 kHz, 300 ppm slow, 15 frames", 16000u, -300.0, 15u, 600.0, 200u, 1000u, 0.0 },
        /* 95 % of the limit, where a proportional controller works outside its band: before the drift was counted
         * during corrections, at most about 940 ppm of 1000 came out and the average was 37 ms off the target */
        { "48 kHz, 950 ppm fast, 1000 limit", 48000u, 950.0, 7u, 1800.0, 150u, 1000u, 30.0 },
        { "48 kHz, 950 ppm slow, 1000 limit", 48000u, -950.0, 7u, 1800.0, 150u, 1000u, 30.0 },
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        fails += drift_run(&k[i]);
    }
    printf(fails ? "FAILED\n" : "ALL PASS\n");
    return fails ? 1 : 0;
}
