/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The sink's jitter buffer: decoded stereo PCM between the media packets, which come in bursts on the source's clock,
 * and the output, which takes it in blocks on its own clock (an I2S DAC, or the system timer).
 *
 * - Priming: the output gets silence until the buffer holds its target (the latency), then plays from there, with a
 *   fade-in over SINK_JBUF_FADE frames.
 * - Underrun: the buffer ran dry while playing. The rest of the block is silence and the buffer primes again.
 * - Overrun: a write that does not fit drops the oldest frames, down to the target.
 * - Drift: the source's clock and the output's differ (crystals are good to 20 to 100 ppm, a cheap one or a phone's
 *   audio clock to a few hundred), so the buffer would slowly fill up or run dry. The fill averaged over
 *   SINK_JBUF_AVG_MS steers a correction of up to max_ppm: a frame is taken out or added over a window of
 *   SINK_JBUF_SLEW output frames by linear interpolation (a small resampling step, so the waveform has no step), as
 *   often as the average's distance from the target asks for. The correction is at its largest SINK_JBUF_BAND_MS away
 *   from the target, so a clock difference below max_ppm holds the average within that band.
 * - Draining: when the stream is suspended what the buffer holds plays out, without counting an underrun.
 *
 * Plain C, no locks, no heap: the caller owns the memory and serializes the calls (on the device the writer and the
 * reader are different tasks).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The most audio one media packet carries: the SBC payload header counts frames in 4 bits (A2DP 1.3, 4.3.4: up to 15)
 * and a frame has at most 16 blocks of 8 subbands (128 samples per channel). 40 ms at 48 kHz, 120 ms at 16 kHz. */
#define SINK_JBUF_PACKET_MAX  (15u * 128u)
#define SINK_JBUF_SLEW        64u   /* output frames over which one frame is added or taken out (a power of two) */
#define SINK_JBUF_BAND_MS     20u   /* the average's distance from the target at which the correction is at max_ppm */
#define SINK_JBUF_DEADBAND_MS 1u    /* no correction this close to the target */
#define SINK_JBUF_AVG_MS      2000u /* time constant of the average fill: far longer than the bursts of packets */
#define SINK_JBUF_FADE        64u   /* fade-in after priming, against a click */
#define SINK_JBUF_PPM_MAX     10000u

typedef enum {
    SINK_JBUF_IDLE = 0, /* no stream: silence */
    SINK_JBUF_PRIMING,  /* filling up to the target: silence */
    SINK_JBUF_RUNNING,
    SINK_JBUF_DRAINING, /* the stream stopped: plays out what it holds, then idle */
} sink_jbuf_state_t;

typedef struct {
    uint32_t underruns;      /* ran dry while playing */
    uint32_t overruns;       /* writes that did not fit */
    uint32_t overrun_frames; /* frames dropped for them */
    uint32_t removed;        /* corrections that took a frame out (the source's clock is faster) */
    uint32_t inserted;       /* corrections that added one (it is slower) */
    uint32_t concealed;      /* frames of silence written in place of lost packets */
    uint32_t fill_min;       /* lowest and highest fill while playing, in frames (since sink_jbuf_clear_stats) */
    uint32_t fill_max;
} sink_jbuf_stats_t;

typedef struct {
    int16_t *buf;      /* cap stereo frames, interleaved */
    uint32_t cap;
    uint32_t r;        /* the oldest frame */
    uint32_t fill;
    uint32_t rate;
    uint32_t target;   /* frames */
    uint32_t band;
    uint32_t deadband;
    uint32_t tau;
    uint32_t max_ppm;
    uint8_t  state;    /* sink_jbuf_state_t */
    uint16_t fade;     /* frames of the fade-in still to go */
    int64_t  avg_q16;  /* average fill, frames << 16 */
    int64_t  acc;      /* correction owed, in ppm x frames: one frame at +-1000000 */
    int32_t  ppm;      /* the correction asked for now: > 0 takes frames out */
    uint32_t slew_left;
    uint32_t slew_inc; /* Q16 read step during a correction */
    uint32_t frac;     /* Q16 read position between frames r and r + 1 */
    sink_jbuf_stats_t st;
} sink_jbuf_t;

/* Frames of buffer for a target latency at the highest sample rate a stream may have: the target, the band the drift
 * correction holds the average in, two packets landing at once on top of it (SINK_JBUF_PACKET_MAX each, the largest
 * a single delivery can add), and two frames the interpolation reads ahead. */
uint32_t sink_jbuf_capacity(uint32_t target_ms, uint32_t max_rate);

/* `buf` holds `cap` stereo frames (cap * 2 int16_t). max_ppm: the largest correction, 1..SINK_JBUF_PPM_MAX (0 turns
 * the drift correction off). */
void sink_jbuf_init(sink_jbuf_t *jb, int16_t *buf, uint32_t cap, uint32_t max_ppm);
/* A stream starts (or starts again): empty, priming to `target_ms` at `rate`. The target is cut down when the buffer
 * is too small for it at this rate (sink_jbuf_capacity). */
void sink_jbuf_start(sink_jbuf_t *jb, uint32_t rate, uint32_t target_ms);
/* The stream stopped: what is left plays out (DRAINING), then the buffer is idle. */
void sink_jbuf_stop(sink_jbuf_t *jb);
/* Empty and idle at once (the stream or the link is gone). */
void sink_jbuf_flush(sink_jbuf_t *jb);
void sink_jbuf_clear_stats(sink_jbuf_t *jb);

/* Stereo frames in, interleaved. A write while idle starts priming (at the last rate and target). Returns the frames
 * that had to be dropped to make room (overrun). */
uint32_t sink_jbuf_write(sink_jbuf_t *jb, const int16_t *pcm, uint32_t frames);
/* Silence in place of `frames` lost ones (counted as concealed). */
uint32_t sink_jbuf_write_silence(sink_jbuf_t *jb, uint32_t frames);

/* Always fills `frames` stereo frames at `out`: audio, or silence while idle, priming or after an underrun. Returns
 * the frames of audio among them. */
uint32_t sink_jbuf_read(sink_jbuf_t *jb, int16_t *out, uint32_t frames);

/* The average fill in frames while playing (the latency the buffer adds), else the fill. */
uint32_t sink_jbuf_avg(const sink_jbuf_t *jb);

/* Frames of silence to write in place of lost media: the RTP timestamp `ts` of a frame against the one expected after
 * the frame before, when packets were lost in between (`lost`, from the sequence numbers). Gaps without lost packets
 * (a source whose timestamps do not count samples) and gaps over `max` are not filled. */
uint32_t sink_jbuf_gap(uint32_t expected_ts, uint32_t ts, bool lost, uint32_t max);

#ifdef __cplusplus
}
#endif
