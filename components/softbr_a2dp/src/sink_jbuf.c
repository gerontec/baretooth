/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The sink's jitter buffer and drift correction (see sink_jbuf.h).
 */
#include "sink_jbuf.h"

#include <string.h>

#define CORR_UNIT 1000000 /* ppm x frames for one frame of correction */
#define LOOKAHEAD 2u

uint32_t sink_jbuf_capacity(uint32_t target_ms, uint32_t max_rate)
{
    const uint64_t ms = (uint64_t)target_ms + SINK_JBUF_BAND_MS;
    return (uint32_t)((ms * max_rate + 999u) / 1000u) + 2u * SINK_JBUF_PACKET_MAX + LOOKAHEAD;
}

static uint32_t ms_frames(uint32_t ms, uint32_t rate)
{
    return (uint32_t)(((uint64_t)ms * rate + 999u) / 1000u);
}

void sink_jbuf_init(sink_jbuf_t *jb, int16_t *buf, uint32_t cap, uint32_t max_ppm)
{
    memset(jb, 0, sizeof(*jb));
    jb->buf     = buf;
    jb->cap     = cap;
    jb->max_ppm = max_ppm > SINK_JBUF_PPM_MAX ? SINK_JBUF_PPM_MAX : max_ppm;
    jb->rate    = 44100u;
    jb->st.fill_min = UINT32_MAX;
}

void sink_jbuf_clear_stats(sink_jbuf_t *jb)
{
    memset(&jb->st, 0, sizeof(jb->st));
    jb->st.fill_min = UINT32_MAX;
}

static void empty(sink_jbuf_t *jb)
{
    jb->r         = 0u;
    jb->fill      = 0u;
    jb->slew_left = 0u;
    jb->frac      = 0u;
    jb->acc       = 0;
    jb->ppm       = 0;
}

void sink_jbuf_start(sink_jbuf_t *jb, uint32_t rate, uint32_t target_ms)
{
    empty(jb);
    jb->rate     = rate ? rate : 44100u;
    jb->band     = ms_frames(SINK_JBUF_BAND_MS, jb->rate);
    jb->deadband = ms_frames(SINK_JBUF_DEADBAND_MS, jb->rate);
    jb->tau      = ms_frames(SINK_JBUF_AVG_MS, jb->rate);
    /* What the buffer needs on top of the target: as in sink_jbuf_capacity. */
    const uint32_t extra = jb->band + 2u * SINK_JBUF_PACKET_MAX + LOOKAHEAD;
    uint32_t target = ms_frames(target_ms, jb->rate);
    if (target + extra > jb->cap) {
        target = jb->cap > extra ? jb->cap - extra : jb->cap / 2u;
    }
    jb->target = target ? target : 1u;
    jb->state  = SINK_JBUF_PRIMING;
}

void sink_jbuf_stop(sink_jbuf_t *jb)
{
    if (jb->state == SINK_JBUF_RUNNING || jb->state == SINK_JBUF_PRIMING) {
        jb->state = jb->fill ? SINK_JBUF_DRAINING : SINK_JBUF_IDLE;
    }
}

void sink_jbuf_flush(sink_jbuf_t *jb)
{
    empty(jb);
    jb->state = SINK_JBUF_IDLE;
}

static void start_running(sink_jbuf_t *jb)
{
    jb->state   = SINK_JBUF_RUNNING;
    jb->avg_q16 = (int64_t)jb->fill << 16;
    jb->acc     = 0;
    jb->ppm     = 0;
    jb->fade    = SINK_JBUF_FADE;
}

static void track(sink_jbuf_t *jb)
{
    if (jb->state != SINK_JBUF_RUNNING) {
        return;
    }
    if (jb->fill < jb->st.fill_min) {
        jb->st.fill_min = jb->fill;
    }
    if (jb->fill > jb->st.fill_max) {
        jb->st.fill_max = jb->fill;
    }
}

/* `frames` frames at the write end: from `pcm`, or silence when it is NULL. */
static uint32_t put(sink_jbuf_t *jb, const int16_t *pcm, uint32_t frames)
{
    if (jb->cap == 0u || frames == 0u) {
        return 0u;
    }
    if (jb->state == SINK_JBUF_IDLE) {
        empty(jb);
        jb->state = SINK_JBUF_PRIMING;
    } else if (jb->state == SINK_JBUF_DRAINING) {
        jb->state = SINK_JBUF_RUNNING; /* the stream came back before the buffer ran out */
    }
    if (frames > jb->cap) {
        if (pcm) {
            pcm += (size_t)(frames - jb->cap) * 2u;
        }
        frames = jb->cap;
    }
    uint32_t dropped = 0u;
    if (jb->fill + frames > jb->cap) {
        /* Overrun: the oldest go, so that the buffer holds its target after this write. */
        uint32_t keep = jb->target > frames ? jb->target - frames : 0u;
        if (keep > jb->fill) {
            keep = jb->fill;
        }
        if (keep + frames > jb->cap) {
            keep = jb->cap - frames;
        }
        dropped = jb->fill - keep;
        jb->r = (jb->r + dropped) % jb->cap;
        jb->fill = keep;
        jb->slew_left = 0u;
        jb->frac = 0u;
        jb->st.overruns++;
        jb->st.overrun_frames += dropped;
        if (jb->state == SINK_JBUF_RUNNING) {
            jb->avg_q16 = (int64_t)(keep + frames) << 16;
            jb->acc = 0;
        }
    }
    uint32_t w = (jb->r + jb->fill) % jb->cap;
    uint32_t left = frames;
    while (left > 0u) {
        const uint32_t n = left < jb->cap - w ? left : jb->cap - w;
        if (pcm) {
            memcpy(&jb->buf[(size_t)w * 2u], pcm, (size_t)n * 2u * sizeof(int16_t));
            pcm += (size_t)n * 2u;
        } else {
            memset(&jb->buf[(size_t)w * 2u], 0, (size_t)n * 2u * sizeof(int16_t));
        }
        w = (w + n) % jb->cap;
        left -= n;
    }
    jb->fill += frames;
    if (jb->state == SINK_JBUF_PRIMING && jb->fill >= jb->target) {
        start_running(jb);
    }
    track(jb);
    return dropped;
}

uint32_t sink_jbuf_write(sink_jbuf_t *jb, const int16_t *pcm, uint32_t frames)
{
    return pcm ? put(jb, pcm, frames) : 0u;
}

uint32_t sink_jbuf_write_silence(sink_jbuf_t *jb, uint32_t frames)
{
    jb->st.concealed += frames;
    return put(jb, NULL, frames);
}

/* Once per read: the average fill and the correction it asks for. */
static void steer(sink_jbuf_t *jb, uint32_t frames)
{
    const int64_t now = (int64_t)jb->fill << 16;
    jb->avg_q16 += (now - jb->avg_q16) * (int64_t)frames / (int64_t)(jb->tau ? jb->tau : 1u);
    if (jb->max_ppm == 0u || jb->band == 0u) {
        jb->ppm = 0;
        return;
    }
    const int64_t err_q16 = jb->avg_q16 - ((int64_t)jb->target << 16);
    const int64_t dead    = (int64_t)jb->deadband << 16;
    if (err_q16 > -dead && err_q16 < dead) {
        jb->ppm = 0;
        return;
    }
    int64_t ppm = err_q16 * (int64_t)jb->max_ppm / ((int64_t)jb->band << 16);
    if (ppm > (int64_t)jb->max_ppm) {
        ppm = jb->max_ppm;
    } else if (ppm < -(int64_t)jb->max_ppm) {
        ppm = -(int64_t)jb->max_ppm;
    }
    jb->ppm = (int32_t)ppm;
}

static inline void advance(sink_jbuf_t *jb)
{
    jb->r = jb->r + 1u == jb->cap ? 0u : jb->r + 1u;
    jb->fill--;
}

/* No correction and no fade under way: how many frames can go as they are, in one piece, before the next correction, the
 * end of the ring or the last frame. The drift is counted on for them. */
static uint32_t plain_frames(sink_jbuf_t *jb, uint32_t most)
{
    uint32_t n = most < jb->fill ? most : jb->fill;
    n = n < jb->cap - jb->r ? n : jb->cap - jb->r;
    if (jb->state == SINK_JBUF_RUNNING && jb->ppm != 0) {
        const int32_t owed = (int32_t)(jb->ppm > 0 ? jb->acc : -jb->acc);
        const uint32_t per = (uint32_t)(jb->ppm > 0 ? jb->ppm : -jb->ppm);
        const uint32_t k   = owed >= CORR_UNIT ? 0u : (uint32_t)(CORR_UNIT - 1 - owed) / per;
        n = n < k ? n : k;
        jb->acc += (int32_t)n * jb->ppm;
    }
    return n;
}

uint32_t sink_jbuf_read(sink_jbuf_t *jb, int16_t *out, uint32_t frames)
{
    if (jb->state == SINK_JBUF_PRIMING && jb->fill >= jb->target) {
        start_running(jb);
    }
    if (jb->state == SINK_JBUF_RUNNING) {
        steer(jb, frames);
    }
    uint32_t audio = 0u;
    uint32_t i     = 0u;
    for (; i < frames; i++) {
        const bool playing = jb->state == SINK_JBUF_RUNNING || jb->state == SINK_JBUF_DRAINING;
        if (!playing) {
            break;
        }
        if (jb->fill == 0u) {
            if (jb->state == SINK_JBUF_RUNNING) {
                jb->st.underruns++;
                jb->state = SINK_JBUF_PRIMING;
            } else {
                jb->state = SINK_JBUF_IDLE;
            }
            jb->slew_left = 0u;
            jb->frac      = 0u;
            break;
        }
        if (jb->slew_left == 0u && jb->fade == 0u) {
            const uint32_t n = plain_frames(jb, frames - i);
            if (n != 0u) {
                memcpy(&out[2u * i], &jb->buf[(size_t)jb->r * 2u], (size_t)n * 2u * sizeof(int16_t));
                jb->r     = jb->r + n == jb->cap ? 0u : jb->r + n;
                jb->fill -= n;
                audio    += n;
                i        += n - 1u;
                continue;
            }
        }
        if (jb->state == SINK_JBUF_RUNNING && jb->ppm != 0) {
            /* the drift is counted on every frame, also while a correction is under way (else the rate falls short
             * of ppm by SLEW frames per correction); the next correction starts when this one is done */
            jb->acc += jb->ppm;
            if (jb->slew_left == 0u && jb->acc >= CORR_UNIT && jb->fill >= SINK_JBUF_SLEW + LOOKAHEAD) {
                jb->acc -= CORR_UNIT;
                jb->slew_left = SINK_JBUF_SLEW;
                jb->slew_inc  = 65536u + 65536u / SINK_JBUF_SLEW; /* SLEW + 1 frames in SLEW */
                jb->st.removed++;
            } else if (jb->slew_left == 0u && jb->acc <= -CORR_UNIT && jb->fill >= LOOKAHEAD) {
                jb->acc += CORR_UNIT;
                jb->slew_left = SINK_JBUF_SLEW;
                jb->slew_inc  = 65536u - 65536u / SINK_JBUF_SLEW; /* SLEW - 1 frames in SLEW */
                jb->st.inserted++;
            }
            if (jb->acc > CORR_UNIT || jb->acc < -CORR_UNIT) {
                jb->acc = jb->acc > 0 ? CORR_UNIT : -CORR_UNIT; /* at most one owed: busy, or too little in the buffer */
            }
        }
        if (jb->slew_left != 0u && jb->fill < LOOKAHEAD) {
            jb->slew_left = 0u; /* about to run dry: the correction is given up */
            jb->frac      = 0u;
        }
        const int16_t *a = &jb->buf[(size_t)jb->r * 2u];
        int32_t l = a[0], rr = a[1];
        if (jb->slew_left != 0u) {
            const uint32_t nx = jb->r + 1u == jb->cap ? 0u : jb->r + 1u;
            const int16_t *b  = &jb->buf[(size_t)nx * 2u];
            const int32_t  f  = (int32_t)(jb->frac >> 1); /* Q15, so that the product fits 32 bits */
            l  += ((b[0] - a[0]) * f) >> 15;
            rr += ((b[1] - a[1]) * f) >> 15;
            jb->frac += jb->slew_inc;
            while (jb->frac >= 65536u && jb->fill > 0u) {
                jb->frac -= 65536u;
                advance(jb);
            }
            if (--jb->slew_left == 0u) {
                jb->frac = 0u;
            }
        } else {
            advance(jb);
        }
        if (jb->fade != 0u) {
            const int32_t k = (int32_t)(SINK_JBUF_FADE - jb->fade);
            l  = l * k / (int32_t)SINK_JBUF_FADE;
            rr = rr * k / (int32_t)SINK_JBUF_FADE;
            jb->fade--;
        }
        out[2u * i]      = (int16_t)l;
        out[2u * i + 1u] = (int16_t)rr;
        audio++;
    }
    if (i < frames) {
        memset(&out[2u * i], 0, (size_t)(frames - i) * 2u * sizeof(int16_t));
    }
    if (jb->state == SINK_JBUF_RUNNING) {
        track(jb);
    }
    return audio;
}

uint32_t sink_jbuf_avg(const sink_jbuf_t *jb)
{
    if (jb->state == SINK_JBUF_RUNNING) {
        return (uint32_t)((jb->avg_q16 + 32768) >> 16);
    }
    return jb->fill;
}

uint32_t sink_jbuf_gap(uint32_t expected_ts, uint32_t ts, bool lost, uint32_t max)
{
    const int32_t gap = (int32_t)(ts - expected_ts);
    if (!lost || gap <= 0 || (uint32_t)gap > max) {
        return 0u;
    }
    return (uint32_t)gap;
}
