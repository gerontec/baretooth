/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * softbr_voice example: a voice bench. The board is an Audio Gateway (-DVOICE_BENCH_AG=1) or a Hands-Free unit, sends
 * a test tone as its microphone and measures the tone it receives: every 5 s the signal to noise ratio of the
 * received tone, fitted in 20 ms blocks, and the blocks that are broken (below 20 dB) or silent. Two boards, one of
 * each side, check both directions at once; with a headset or a phone only the direction towards the board is
 * measured.
 *
 * Without -DVOICE_BENCH_MANUAL=1 it runs a call by itself: once the service level connection is up the AG rings, the
 * HF answers, and the AG sets the audio up (again 2 s after it went down). The USB console takes one-letter commands
 * too ("?" lists them).
 *
 * With -DVOICE_BENCH_MUSIC=1 there is music on the same link: the AG is an A2DP source too and plays a 440 Hz tone, the
 * HF is a sink too and measures it. A call interrupts it.
 *
 * The tones: the AG sends 1000 Hz, the HF 440 Hz with CVSD (8 kHz) and 5000 Hz with mSBC (16 kHz), at -12 dBFS.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "softbr_a2dp.h"
#include "softbr_a2dp_sink.h"
#include "softbr_voice.h"

static const char *TAG = "voice_bench";

#ifdef VOICE_BENCH_AG
#define AG 1
#else
#define AG 0
#endif
#ifndef VOICE_BENCH_WB
#define VOICE_BENCH_WB 1
#endif

#define TONE_AMP   8192    /* -12 dBFS: CVSD follows 1 kHz at this level without slope overload */
#define BLOCK_MS   20u
#define BLOCK_MAX  320u    /* 20 ms at 16 kHz */
#define SINE_BITS  10u

static int16_t s_sine[(1u << SINE_BITS) + 1u];

static uint32_t tone_hz(bool ag, uint32_t rate)
{
    if (ag) {
        return 1000u;
    }
    return rate >= 16000u ? 5000u : 440u;
}

/* ==== the tone sent (the audio task) ==== */

static uint32_t s_phase;
static volatile uint32_t s_tx_hz_override; /* console "t": another tone, 0: the default */

static void mic(int16_t *pcm, size_t n, uint32_t rate, void *ctx)
{
    (void)ctx;
    const uint32_t hz = s_tx_hz_override ? s_tx_hz_override : tone_hz(AG, rate);
    const uint32_t step = (uint32_t)(((uint64_t)hz << 32) / rate);
    for (size_t i = 0; i < n; i++) {
        const uint32_t idx = s_phase >> (32u - SINE_BITS);
        const int32_t frac = (int32_t)((s_phase >> (32u - SINE_BITS - 15u)) & 0x7FFFu);
        const int32_t a = s_sine[idx], b = s_sine[idx + 1u];
        const int32_t v = a + (((b - a) * frac) >> 15);
        pcm[i] = (int16_t)((v * TONE_AMP) >> 15);
        s_phase += step;
    }
}

/* ==== the tone received (the audio task): a least squares fit of sine, cosine and offset at the peer's tone, per
 * block of 20 ms; signal = the fitted sine's energy, noise = what is left ==== */

typedef struct {
    uint32_t rate, hz, n;          /* block length */
    int16_t s[BLOCK_MAX], c[BLOCK_MAX];
    double ginv[3][3];             /* inverse of the basis' Gram matrix */
    int16_t blk[BLOCK_MAX];
    uint32_t fill;
} fit_t;

typedef struct {
    uint32_t blocks, broken, silent;
    double sig, noise;             /* sums over the blocks that are not silent */
    double min_db;
    double amp_sum;
} tally_t;

static fit_t s_fit;
static portMUX_TYPE s_tally_mux = portMUX_INITIALIZER_UNLOCKED;
static tally_t s_win, s_all;       /* the last 5 s, and since the audio came up */

static void tally_reset(tally_t *t)
{
    memset(t, 0, sizeof(*t));
    t->min_db = 200.0;
}

static bool inv3(double m[3][3], double out[3][3])
{
    const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                       m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                       m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    if (fabs(det) < 1e-9) {
        return false;
    }
    out[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / det;
    out[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det;
    out[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
    out[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) / det;
    out[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det;
    out[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
    out[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / det;
    out[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det;
    out[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;
    return true;
}

static void fit_setup(fit_t *f, uint32_t rate, uint32_t hz)
{
    f->rate = rate;
    f->hz = hz;
    f->n = rate * BLOCK_MS / 1000u;
    f->fill = 0;
    double g[3][3] = {{0}};
    for (uint32_t i = 0; i < f->n; i++) {
        const double ph = 2.0 * M_PI * (double)hz * (double)i / (double)rate;
        f->s[i] = (int16_t)lrint(16384.0 * sin(ph));
        f->c[i] = (int16_t)lrint(16384.0 * cos(ph));
        const double b[3] = { f->s[i], f->c[i], 16384.0 };
        for (int r = 0; r < 3; r++) {
            for (int k = 0; k < 3; k++) {
                g[r][k] += b[r] * b[k];
            }
        }
    }
    (void)inv3(g, f->ginv);
}

static void fit_block(fit_t *f)
{
    int64_t bs = 0, bc = 0, bd = 0, xx = 0;
    for (uint32_t i = 0; i < f->n; i++) {
        const int32_t x = f->blk[i];
        bs += (int64_t)x * f->s[i];
        bc += (int64_t)x * f->c[i];
        bd += (int64_t)x * 16384;
        xx += (int64_t)x * x;
    }
    const double b[3] = { (double)bs, (double)bc, (double)bd };
    double cf[3];
    for (int r = 0; r < 3; r++) {
        cf[r] = f->ginv[r][0] * b[0] + f->ginv[r][1] * b[1] + f->ginv[r][2] * b[2];
    }
    /* the sine part's energy alone (the offset is not signal), and the residual */
    const double amp = 16384.0 * sqrt(cf[0] * cf[0] + cf[1] * cf[1]); /* peak, in samples */
    const double sig = 0.5 * amp * amp * (double)f->n;
    double proj = cf[0] * b[0] + cf[1] * b[1] + cf[2] * b[2];
    double noise = (double)xx - proj;
    if (noise < 1e-3) {
        noise = 1e-3;
    }
    const double db = 10.0 * log10(sig / noise);
    const bool silent = amp < 0.25 * TONE_AMP;
    portENTER_CRITICAL(&s_tally_mux);
    tally_t *const t2[2] = { &s_win, &s_all };
    for (int k = 0; k < 2; k++) {
        tally_t *t = t2[k];
        t->blocks++;
        if (silent) {
            t->silent++;
            continue;
        }
        t->sig += sig;
        t->noise += noise;
        t->amp_sum += amp;
        if (db < 20.0) {
            t->broken++;
        }
        if (db < t->min_db) {
            t->min_db = db;
        }
    }
    portEXIT_CRITICAL(&s_tally_mux);
}

static void speaker(const int16_t *pcm, size_t n, uint32_t rate, void *ctx)
{
    (void)ctx;
#ifdef VOICE_BENCH_BURN_US
    esp_rom_delay_us(VOICE_BENCH_BURN_US); /* a test: an application that takes this much of every packet */
#endif
    fit_t *f = &s_fit;
    const uint32_t hz = tone_hz(!AG, rate);
    if (rate != f->rate || hz != f->hz) {
        fit_setup(f, rate, hz);
    }
    for (size_t i = 0; i < n; i++) {
        f->blk[f->fill++] = pcm[i];
        if (f->fill == f->n) {
            fit_block(f);
            f->fill = 0;
        }
    }
}

static void tally_text(const tally_t *t, char *out, size_t size)
{
    const uint32_t good = t->blocks - t->silent;
    if (good == 0u) {
        snprintf(out, size, "%lu blocks, all silent", (unsigned long)t->blocks);
        return;
    }
    snprintf(out, size, "SNR %.1f dB (worst block %.1f), level %.0f, %lu blocks: %lu broken, %lu silent",
             10.0 * log10(t->sig / (t->noise > 1e-3 ? t->noise : 1e-3)), t->min_db, t->amp_sum / good,
             (unsigned long)t->blocks, (unsigned long)t->broken, (unsigned long)t->silent);
}

/* ==== music next to the calls ==== */

#ifdef VOICE_BENCH_MUSIC
#define MUSIC_HZ 440u
static volatile bool s_music = true; /* the source plays, or wants to: console "m" */
static softbr_a2dp_state_t s_music_state;

static void on_music(softbr_a2dp_event_t ev, uint32_t arg, void *ctx)
{
    (void)ctx;
    if (ev == SOFTBR_A2DP_EVT_STATE) {
        ESP_LOGI(TAG, "music: %s", arg == SOFTBR_A2DP_STREAMING ? "plays" : arg == SOFTBR_A2DP_CONNECTED ?
                 "ready, or paused" : "none");
        s_music_state = (softbr_a2dp_state_t)arg;
    }
}

/* The source: the tone goes on with the sample after the last one that was taken. */
static void music_task(void *arg)
{
    (void)arg;
    static int16_t pcm[2 * 441];
    uint32_t at = 0;
    softbr_a2dp_state_t was = SOFTBR_A2DP_IDLE;
    for (;;) {
        const softbr_a2dp_state_t now = s_music_state;
        if (now == SOFTBR_A2DP_CONNECTED && was != SOFTBR_A2DP_CONNECTED && was != SOFTBR_A2DP_STREAMING && s_music) {
            ESP_LOGI(TAG, "music: start: %s", esp_err_to_name(softbr_a2dp_start()));
        }
        was = now;
        if (!s_music || (now != SOFTBR_A2DP_CONNECTED && now != SOFTBR_A2DP_STREAMING)) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        const uint32_t step = (uint32_t)(((uint64_t)MUSIC_HZ << 32) / 44100u);
        for (uint32_t i = 0; i < 441u; i++) {
            pcm[2u * i] = pcm[2u * i + 1u] =
                (int16_t)(((int32_t)s_sine[((at + i) * step) >> (32u - SINE_BITS)] * TONE_AMP) >> 15);
        }
        at += (uint32_t)softbr_a2dp_write(pcm, 441, 44100, 2, 100);
    }
}

/* The sink: a sine's next sample follows from the two before it; where it does not, the sound has a break. Sound that
 * begins after silence is none: a gap counts once, where it begins, and so does the end of the sound. */
static volatile uint32_t s_heard, s_breaks, s_music_rate, s_music_peak;
static uint32_t s_break_at[4], s_break_ms[4]; /* each of the last ones: ms of sound before it, ms since the start */

static void music_in(const int16_t *pcm, size_t frames, uint32_t rate, void *ctx)
{
    (void)ctx;
    static float x1, x2, k;
    static uint32_t skip;
    if (rate != s_music_rate) {
        s_music_rate = rate;
        k = 2.0f * cosf(2.0f * (float)M_PI * (float)MUSIC_HZ / (float)rate);
        skip = 2u;
    }
    for (size_t i = 0; i < frames; i++) {
        const float x = pcm[2u * i];
        if (skip != 0u) {
            skip--;
        } else if ((x1 != 0.0f || x2 != 0.0f) && fabsf(x - (k * x1 - x2)) > 1500.0f) {
            s_break_at[s_breaks % 4u] = (uint32_t)((uint64_t)(s_heard + i) * 1000u / rate);
            s_break_ms[s_breaks % 4u] = (uint32_t)(esp_timer_get_time() / 1000);
            s_breaks++;
            skip = 2u;
        }
        x2 = x1;
        x1 = x;
        if ((uint32_t)abs(pcm[2u * i]) > s_music_peak) {
            s_music_peak = (uint32_t)abs(pcm[2u * i]);
        }
    }
    s_heard += (uint32_t)frames;
}

static void music_status(void)
{
    if (AG) {
        softbr_a2dp_status_t st;
        softbr_a2dp_get_status(&st);
        ESP_LOGI(TAG, "music out: %s, bitpool %u, packets dropped %lu, buffer empty %lu times",
                 st.state == SOFTBR_A2DP_STREAMING ? "plays" : "stands", (unsigned)st.bitpool,
                 (unsigned long)st.packets_dropped, (unsigned long)st.pcm_underruns);
        return;
    }
    static uint32_t heard, breaks;
    softbr_a2dp_sink_status_t st;
    softbr_a2dp_sink_get_status(&st);
    ESP_LOGI(TAG, "music in: %s, %lu ms more, peak %lu, breaks %lu (all %lu), packets %lu lost %lu, underruns %lu",
             st.state == SOFTBR_A2DP_SINK_STREAMING ? "plays" : "stands",
             (unsigned long)(s_music_rate ? (s_heard - heard) * 1000u / s_music_rate : 0u), (unsigned long)s_music_peak,
             (unsigned long)(s_breaks - breaks), (unsigned long)s_breaks, (unsigned long)st.packets,
             (unsigned long)st.packets_lost, (unsigned long)st.underruns);
    for (uint32_t i = s_breaks - breaks < 4u ? breaks : s_breaks - 4u; i != s_breaks; i++) {
        ESP_LOGI(TAG, "music in: a break after %lu ms of sound, at %lu", (unsigned long)s_break_at[i % 4u],
                 (unsigned long)s_break_ms[i % 4u]);
    }
    heard = s_heard;
    breaks = s_breaks;
    s_music_peak = 0;
}

static esp_err_t music_init(void)
{
    if (AG) {
        softbr_a2dp_config_t c = SOFTBR_A2DP_CONFIG_DEFAULT();
        c.device_name = "softbr phone";
        c.prefer_44k1 = true;
        const esp_err_t err = softbr_a2dp_init(&c);
        softbr_a2dp_set_event_cb(on_music, NULL);
        return err;
    }
    softbr_a2dp_sink_config_t c = SOFTBR_A2DP_SINK_CONFIG_DEFAULT();
    c.device_name = "softbr headset";
    c.volume = 127;
#ifdef VOICE_BENCH_MUSIC_MS
    c.buffer_ms = VOICE_BENCH_MUSIC_MS;
#endif
    softbr_a2dp_sink_set_pcm_cb(music_in, NULL);
    return softbr_a2dp_sink_init(&c);
}

static esp_err_t music(bool on)
{
    s_music = on;
    if (AG) {
        return on ? softbr_a2dp_start() : softbr_a2dp_stop();
    }
    return on ? softbr_a2dp_sink_start() : softbr_a2dp_sink_suspend();
}
#endif

/* ==== events and the automatic call (main task: requests, the library's tasks: events) ==== */

static volatile bool s_slc, s_audio, s_call_active;
static volatile int64_t s_slc_at, s_audio_down_at, s_rang_at;
static volatile uint8_t s_codec;
static volatile uint32_t s_audio_ups;

#if CONFIG_SOFTBR_VOICE_CALL_OPTIONS
static const char *const kCalls[] = { "end the other", "end this one and take the other", "swap", "join",
                                      "connect the two", "end this one", "hold the other", "hold this one" };
#endif

static void on_event(softbr_voice_event_t ev, int value, const char *text, void *ctx)
{
    (void)ctx;
    switch (ev) {
    case SOFTBR_VOICE_EVT_LINK:
        ESP_LOGI(TAG, "link %s", value ? "up" : "down");
        if (!value) {
            s_slc = false;
            s_audio = false;
            s_call_active = false;
        }
        break;
    case SOFTBR_VOICE_EVT_CONNECTED:
        ESP_LOGI(TAG, "service level connection %s", value ? "up" : "down");
        s_slc = value != 0;
        s_slc_at = esp_timer_get_time();
        s_rang_at = 0;
        break;
    case SOFTBR_VOICE_EVT_CODEC:
        ESP_LOGI(TAG, "codec for the next audio: %s", value == 2 ? "mSBC" : "CVSD");
        break;
    case SOFTBR_VOICE_EVT_AUDIO:
        ESP_LOGI(TAG, "audio %s%s", value ? "up: " : "down", value ? (value == 2 ? "mSBC 16 kHz" : "CVSD 8 kHz") : "");
        s_audio = value != 0;
        s_codec = (uint8_t)value;
        if (value) {
            s_audio_ups++;
            portENTER_CRITICAL(&s_tally_mux);
            tally_reset(&s_win);
            tally_reset(&s_all);
            portEXIT_CRITICAL(&s_tally_mux);
        } else {
            s_audio_down_at = esp_timer_get_time();
        }
        break;
    case SOFTBR_VOICE_EVT_CALL:
        ESP_LOGI(TAG, "call: %s", value == 0 ? "none" : value == 1 ? "incoming" : value == 2 ? "dialing" :
                 value == 3 ? "alerting" : value == 4 ? "active" : "on hold, not answered");
        s_call_active = value == 4;
        break;
    case SOFTBR_VOICE_EVT_RING:
        ESP_LOGI(TAG, "RING%s", value ? " (its tone comes over the audio connection)" : "");
#ifndef VOICE_BENCH_MANUAL
        (void)softbr_voice_answer();
#endif
        break;
    case SOFTBR_VOICE_EVT_CLIP:
        ESP_LOGI(TAG, "caller %s", text ? text : "");
        break;
    case SOFTBR_VOICE_EVT_DIAL:
        ESP_LOGI(TAG, "the HF dials \"%s\"", text ? text : "");
        break;
    case SOFTBR_VOICE_EVT_BUTTON:
        ESP_LOGI(TAG, "headset button");
        break;
    case SOFTBR_VOICE_EVT_SPEAKER:
        ESP_LOGI(TAG, "speaker gain %d", value);
        break;
    case SOFTBR_VOICE_EVT_MIC:
        ESP_LOGI(TAG, "microphone gain %d", value);
        break;
#if CONFIG_SOFTBR_VOICE_CALL_OPTIONS
    case SOFTBR_VOICE_EVT_OTHER_CALL:
        ESP_LOGI(TAG, "other call: %s %s", value == 0 ? "none" : value == 1 ? "waiting" : value == 2 ? "held" : "joined",
                 text ? text : "");
        break;
    case SOFTBR_VOICE_EVT_CALLS:
        ESP_LOGI(TAG, "the HF asks for %d (%s)", value,
                 (unsigned)value < sizeof(kCalls) / sizeof(kCalls[0]) ? kCalls[value] : "?");
        break;
    case SOFTBR_VOICE_EVT_TONE:
        ESP_LOGI(TAG, "tone %c", value);
        break;
    case SOFTBR_VOICE_EVT_ASSISTANT:
        ESP_LOGI(TAG, "voice recognition %s", value == 2 ? "on, the headset is ready" : value ? "on" : "off");
        break;
    case SOFTBR_VOICE_EVT_ASSISTANT_STATE:
        ESP_LOGI(TAG, "the assistant:%s%s%s", (value & SOFTBR_VOICE_ASSISTANT_LISTENS) ? " listens" : "",
                 (value & SOFTBR_VOICE_ASSISTANT_SPEAKS) ? " speaks" : "",
                 (value & SOFTBR_VOICE_ASSISTANT_THINKS) ? " thinks" : "");
        break;
    case SOFTBR_VOICE_EVT_ASSISTANT_TEXT:
        ESP_LOGI(TAG, "text %u, kind %u, op %u: \"%s\"", (unsigned)SOFTBR_VOICE_TEXT_ID(value),
                 (unsigned)SOFTBR_VOICE_TEXT_KIND(value), (unsigned)SOFTBR_VOICE_TEXT_OP(value), text ? text : "");
        break;
    case SOFTBR_VOICE_EVT_VOICE_TAG:
#ifdef VOICE_BENCH_AG
        ESP_LOGI(TAG, "the headset wants a number for a voice tag");
        (void)softbr_voice_tag_number("5551234");
#else
        ESP_LOGI(TAG, "a voice tag's number: %s", text && text[0] ? text : "none");
#endif
        break;
    case SOFTBR_VOICE_EVT_SAFETY:
        ESP_LOGI(TAG, "the headset's safety mode %s", value ? "on" : "off");
        break;
    case SOFTBR_VOICE_EVT_BATTERY:
        ESP_LOGI(TAG, "the headset's battery %d %%", value);
        break;
    case SOFTBR_VOICE_EVT_INDICATOR:
        ESP_LOGI(TAG, "the phone's indicator %d: %d", value >> 8, value & 0xFF);
        break;
    case SOFTBR_VOICE_EVT_ECHO:
        ESP_LOGI(TAG, "the headset wants our echo cancelling: %s", value ? "yes" : "no");
        break;
    case SOFTBR_VOICE_EVT_NETWORK:
        ESP_LOGI(TAG, "network \"%s\"", text ? text : "");
        break;
#endif
    default:
        break;
    }
}

static void auto_call(void)
{
#ifndef VOICE_BENCH_MANUAL
    const int64_t now = esp_timer_get_time();
    if (!AG || !s_slc || s_audio) {
        return;
    }
    if (!s_call_active && s_rang_at == 0 && now - s_slc_at > 1000000) {
        s_rang_at = now;
        ESP_LOGI(TAG, "auto: ring");
        (void)softbr_voice_ring("5551234");
        return;
    }
    /* once the call is active, or 5 s after the ring without an answer (a headset that does not answer by itself) */
    const bool due = s_call_active || (s_rang_at != 0 && now - s_rang_at > 5000000);
    if (due && now - s_audio_down_at > 2000000 && now - s_slc_at > 1500000) {
        s_audio_down_at = now; /* the next attempt 2 s later if this one fails */
        ESP_LOGI(TAG, "auto: audio on");
        (void)softbr_voice_audio(true);
    }
#endif
}

/* ==== the console ==== */

static void help(void)
{
    printf("commands: c [AA:BB:CC:DD:EE:FF] connect (the last device without an address), d disconnect,\n"
           "  a audio on, o audio off, r ring (AG), y answer, h hang up, g S M gains 0..15, t HZ tone sent (0 the\n"
           "  default), s status, n [NUMBER] dial (HF: the number, or the last one again), z AFTER INTERVAL ms: ask for\n"
           "  Sniff mode when nothing was said for that long (0: do not)\n");
#ifdef VOICE_BENCH_MUSIC
    printf("  m 0|1 music\n");
#endif
#if CONFIG_SOFTBR_VOICE_CALL_OPTIONS
    printf("  R NUMBER ring from a number (AG), k TONES (HF),\n"
           "  x 0..7 two calls: end the other, end this one and take the other, swap, join, connect them with each\n"
           "  other, and of joined ones: end this one, hold the other, hold this one\n"
           "  v 0|1 voice recognition, b PERCENT our battery (HF), i WHICH LEVEL the phone's indicator (AG)\n"
           "  V BITS what the assistant does (1 listens, 2 speaks, 4 thinks), T ID KIND OP TEXT what it heard or says\n"
           "  (AG), f 0|1 our safety mode (HF), q the ringing call on hold, w a number for a voice tag (HF)\n");
#endif
}

static bool parse_addr(const char *s, uint8_t out[6])
{
    unsigned b[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        out[i] = (uint8_t)b[i];
    }
    return true;
}

#if defined(VOICE_BENCH_DIAG) && CONFIG_IDF_TARGET_ESP32C6
size_t br_c6_peripheral_text(char *out, size_t size); /* the C6 radio port's counters of the peripheral role */
#endif

static void status_line(void)
{
#if defined(VOICE_BENCH_DIAG) && CONFIG_IDF_TARGET_ESP32C6
    static char text[3000];
    br_c6_peripheral_text(text, sizeof text);
    ESP_LOGI(TAG, "%s", text);
#endif
#if defined(VOICE_BENCH_DIAG) && CONFIG_SOFTBR_DIAG
    static char diag[1024];
    softbr_a2dp_diag_text(diag, sizeof diag);
    printf("%s\n", diag);
#endif
#ifdef VOICE_BENCH_MUSIC
    music_status();
#endif
    softbr_voice_status_t st;
    softbr_voice_get_status(&st);
    char tw[160], ta[160];
    portENTER_CRITICAL(&s_tally_mux);
    const tally_t w = s_win, a = s_all;
    tally_reset(&s_win);
    portEXIT_CRITICAL(&s_tally_mux);
    tally_text(&w, tw, sizeof tw);
    tally_text(&a, ta, sizeof ta);
    const uint32_t lost_pm = st.packets_rx ? (uint32_t)((uint64_t)st.packets_lost * 1000u / st.packets_rx) : 0u;
    ESP_LOGI(TAG, "link %d%s slc %d audio %s %s call %u other %u | rx %lu lost %lu (%lu.%lu%%) concealed %lu over %lu | tx %lu "
             "dropped %lu | usb dropped %lu", st.link, st.secure ? " (AES-CCM)" : "", st.slc, st.audio ? (st.codec == 2 ? "mSBC" : "CVSD") : "off",
             st.audio ? (st.esco ? "eSCO" : "SCO") : "", st.call, st.other_call, (unsigned long)st.packets_rx,
             (unsigned long)st.packets_lost, (unsigned long)(lost_pm / 10u), (unsigned long)(lost_pm % 10u),
             (unsigned long)st.frames_concealed, (unsigned long)st.rx_overflow, (unsigned long)st.packets_tx,
             (unsigned long)st.tx_dropped, (unsigned long)st.usb_dropped);
    if (st.audio || st.air.instances) {
        ESP_LOGI(TAG, "air: instances %lu, rx ok %lu (in the window %lu) bad %lu none %lu, tx %lu retx %lu acked %lu, "
                 "missed %lu (late %lu, taken %lu, refused %lu), yielded %lu, lead %lu us, underruns %lu overruns %lu",
                 (unsigned long)st.air.instances, (unsigned long)st.air.rx_ok, (unsigned long)st.air.rx_window,
                 (unsigned long)st.air.rx_bad, (unsigned long)st.air.rx_none, (unsigned long)st.air.tx,
                 (unsigned long)st.air.tx_retx, (unsigned long)st.air.tx_acked, (unsigned long)st.air.missed,
                 (unsigned long)st.air.miss_late, (unsigned long)st.air.miss_busy,
                 (unsigned long)st.air.miss_refused, (unsigned long)st.air.yielded, (unsigned long)st.air.lead_us,
                 (unsigned long)st.air.underruns, (unsigned long)st.air.overruns);
    }
    /* the ACL next to voice, the tests (softbr_voice_set_test) and LMP's fallbacks */
    static uint32_t s_echo_bytes;
    const uint32_t echo_bps = (st.test.echo_bytes - s_echo_bytes) / 5u;
    s_echo_bytes = st.test.echo_bytes;
    if (st.audio || st.air.instances) {
        ESP_LOGI(TAG, "acl: first free slot %lu (heard %lu), second %lu (heard %lu) | echo tx %lu rx %lu, %lu bytes/s "
                 "| hop maps %lu | SCO fallbacks %u, refused adds %u%s", (unsigned long)st.air.acl_first,
                 (unsigned long)st.air.acl_heard_first, (unsigned long)st.air.acl_second,
                 (unsigned long)st.air.acl_heard_second, (unsigned long)st.test.echo_tx, (unsigned long)st.test.echo_rx,
                 (unsigned long)echo_bps, (unsigned long)st.test.hop_maps, (unsigned)st.test.sco_fallbacks,
                 (unsigned)st.test.add_fails, st.test.acl_second ? ", ACL in the second slot (test)" : "");
    }
    /* the share of the time since the last line spent in the codecs (and concealment) and in the idle task */
    static int64_t s_cpu_at;
    static uint32_t s_codec_us, s_idle;
    const int64_t now = esp_timer_get_time();
    const uint32_t span = s_cpu_at ? (uint32_t)(now - s_cpu_at) : 0u;
    const uint32_t codec_pm = span ? (uint32_t)((uint64_t)(st.codec_us - s_codec_us) * 1000u / span) : 0u;
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    const uint32_t idle = (uint32_t)ulTaskGetIdleRunTimeCounterForCore(0);
    const uint32_t idle_pm = span ? (uint32_t)((uint64_t)(idle - s_idle) * 1000u / span) : 0u;
#else
    const uint32_t idle = 0u, idle_pm = 0u;
#endif
    s_cpu_at = now;
    s_codec_us = st.codec_us;
    s_idle = idle;
    if (st.audio && span) {
        ESP_LOGI(TAG, "cpu: codec %lu.%lu%% (a packet each way: %lu us at least), idle (core 0) %lu.%lu%%, "
                 "dropped late %lu", (unsigned long)(codec_pm / 10u), (unsigned long)(codec_pm % 10u),
                 (unsigned long)st.codec_min_us, (unsigned long)(idle_pm / 10u), (unsigned long)(idle_pm % 10u),
                 (unsigned long)st.rx_late);
    }
    if (st.audio) {
        const uint32_t rate = st.codec == 2 ? 16000u : 8000u;
        ESP_LOGI(TAG, "tone %lu Hz in, last 5 s: %s", (unsigned long)tone_hz(!AG, rate), tw);
        ESP_LOGI(TAG, "tone %lu Hz in, audio up %lu: %s", (unsigned long)tone_hz(!AG, rate),
                 (unsigned long)s_audio_ups, ta);
    }
}

static void command(char *line)
{
    while (*line == ' ') {
        line++;
    }
    const char c = line[0];
    char *arg = line + 1;
    while (*arg == ' ') {
        arg++;
    }
    esp_err_t err = ESP_OK;
    uint8_t addr[6];
    unsigned g1, g2, hz;
    switch (c) {
    case 'c':
        err = parse_addr(arg, addr) ? softbr_voice_connect_addr(addr) : softbr_voice_connect_last();
        break;
    case 'd':
        err = softbr_voice_disconnect();
        break;
    case 'a':
        err = softbr_voice_audio(true);
        break;
    case 'o':
        err = softbr_voice_audio(false);
        break;
    case 'r':
        err = softbr_voice_ring(NULL);
        break;
    case 'R':
        err = softbr_voice_ring(arg);
        break;
    case 'n':
        err = AG ? softbr_voice_dial() : softbr_voice_dial_number(*arg ? arg : NULL);
        break;
#if CONFIG_SOFTBR_VOICE_CALL_OPTIONS
    case 'x':
        err = softbr_voice_calls((softbr_voice_calls_t)atoi(arg));
        break;
    case 'k':
        err = softbr_voice_tones(arg);
        break;
    case 'v':
        err = softbr_voice_assistant(atoi(arg) != 0);
        break;
    case 'V':
        err = softbr_voice_assistant_state((unsigned)atoi(arg));
        break;
    case 'T': {
        unsigned id;
        int at = 0;
        err = sscanf(arg, "%u %u %u %n", &id, &g1, &g2, &at) == 3 && at > 0 ?
              softbr_voice_assistant_text((uint16_t)id, (softbr_voice_text_t)g1, (softbr_voice_text_op_t)g2, &arg[at]) :
              ESP_ERR_INVALID_ARG;
        break;
    }
    case 'f':
        err = softbr_voice_set_safety(atoi(arg) != 0);
        break;
    case 'q':
        err = softbr_voice_hold_ringing();
        break;
    case 'w':
        err = softbr_voice_ask_tag_number();
        break;
    case 'b':
        err = softbr_voice_set_battery((uint8_t)atoi(arg));
        break;
    case 'i':
        err = sscanf(arg, "%u %u", &g1, &g2) == 2 ?
              softbr_voice_set_indicator((softbr_voice_indicator_t)g1, (uint8_t)g2) : ESP_ERR_INVALID_ARG;
        break;
#endif
#ifdef VOICE_BENCH_MUSIC
    case 'm':
        err = music(atoi(arg) != 0);
        break;
#endif
    case 'y':
        err = softbr_voice_answer();
        break;
    case 'h':
        err = softbr_voice_hangup();
        break;
    case 'g':
        err = sscanf(arg, "%u %u", &g1, &g2) == 2 ? softbr_voice_set_gains((uint8_t)g1, (uint8_t)g2) :
              ESP_ERR_INVALID_ARG;
        break;
    case 't':
        if (sscanf(arg, "%u", &hz) == 1) {
            s_tx_hz_override = hz;
        }
        break;
    case 'z':
        err = sscanf(arg, "%u %u", &g1, &g2) == 2 ? softbr_a2dp_set_sniff(g1, (uint16_t)g2) : ESP_ERR_INVALID_ARG;
        break;
    case 's':
        printf("sniff %u ms\n", (unsigned)softbr_a2dp_sniff_interval());
        status_line();
        break;
    case '\0':
        return;
    default:
        help();
        return;
    }
    if (err != ESP_OK) {
        printf("%c: %s\n", c, esp_err_to_name(err));
    }
}

static void console_task(void *arg)
{
    (void)arg;
    char line[240];
    size_t n = 0;
    for (;;) {
        uint8_t ch;
        if (usb_serial_jtag_read_bytes(&ch, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            line[n] = '\0';
            command(line);
            n = 0;
        } else if (n + 1u < sizeof line) {
            line[n++] = (char)ch;
        }
    }
}

void app_main(void)
{
    for (uint32_t i = 0; i <= (1u << SINE_BITS); i++) {
        s_sine[i] = (int16_t)lrintf(32767.0f * sinf(2.0f * (float)M_PI * (float)i / (float)(1u << SINE_BITS)));
    }
    tally_reset(&s_win);
    tally_reset(&s_all);
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t uc = { .tx_buffer_size = 8192, .rx_buffer_size = 256 };
        if (usb_serial_jtag_driver_install(&uc) == ESP_OK) {
            usb_serial_jtag_vfs_use_driver();
        }
    }

    softbr_voice_config_t cfg = SOFTBR_VOICE_CONFIG_DEFAULT();
    cfg.device_name = AG ? "softbr-voice AG" : "softbr-voice HF";
    cfg.side = AG ? SOFTBR_VOICE_AG : SOFTBR_VOICE_HF;
    cfg.wide_band = VOICE_BENCH_WB != 0;
#ifdef VOICE_BENCH_SCO
    cfg.sco = true;
#endif
#ifdef VOICE_BENCH_HSP
    cfg.hsp_only = true;
#endif
#if CONFIG_SOFTBR_VOICE_CALL_OPTIONS
    cfg.assistant = AG;
    cfg.assistant_status = AG;
    cfg.voice_tags = AG;
    cfg.network = AG ? "softbr" : NULL;
#ifdef VOICE_BENCH_ECHO_CANCELLING
    cfg.echo_cancelling = true; /* says so only: the bench has none */
#endif
#ifdef VOICE_BENCH_RING_TONE
    cfg.in_band_ring = AG;
#endif
#endif
    cfg.outputs = SOFTBR_VOICE_OUT_CB;
#ifdef VOICE_BENCH_USB
    cfg.outputs |= SOFTBR_VOICE_OUT_USB;
#endif
    softbr_voice_set_event_cb(on_event, NULL);
    softbr_voice_set_mic_cb(mic, NULL);
    softbr_voice_set_speaker_cb(speaker, NULL);
#ifdef VOICE_BENCH_MUSIC
    ESP_ERROR_CHECK(music_init());
#endif
    const esp_err_t err = softbr_voice_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "softbr_voice_init: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "%s, %s%s%s", cfg.device_name, cfg.wide_band ? "CVSD and mSBC" : "CVSD only",
             cfg.sco ? ", SCO for CVSD" : "", cfg.hsp_only ? ", HSP only" : "");
#if defined(VOICE_BENCH_HOP_FLIP) || defined(VOICE_BENCH_ACL_SECOND) || defined(VOICE_BENCH_ECHO)
    softbr_voice_test_t test = { 0 };
#ifdef VOICE_BENCH_HOP_FLIP
    test.hop_flip_s = VOICE_BENCH_HOP_FLIP;
#endif
#ifdef VOICE_BENCH_ACL_SECOND
    test.acl_second = true;
#endif
#ifdef VOICE_BENCH_ECHO
    test.echo_bytes = VOICE_BENCH_ECHO;
    test.echo_in_flight = 2;
#endif
    ESP_LOGI(TAG, "test: hop map every %u s, ACL in the second free slot %d, echo %u bytes",
             (unsigned)test.hop_flip_s, test.acl_second, (unsigned)test.echo_bytes);
    ESP_ERROR_CHECK(softbr_voice_set_test(&test));
#endif
#if CONFIG_SOFTBR_INCOMING
    const esp_err_t scan = softbr_voice_set_scan(true, true);
    if (scan != ESP_OK) {
        ESP_LOGW(TAG, "not discoverable or connectable: %s", esp_err_to_name(scan));
    }
#endif
    xTaskCreate(console_task, "console", 4096, NULL, 3, NULL);
#ifdef VOICE_BENCH_MUSIC
    if (AG) {
        xTaskCreate(music_task, "music", 3072, NULL, 5, NULL);
    }
#endif
    ESP_LOGI(TAG, "heap: %lu bytes free", (unsigned long)esp_get_free_heap_size());

#ifdef VOICE_BENCH_PEER
    uint8_t peer[6];
    const bool have_peer = parse_addr(VOICE_BENCH_PEER, peer);
    int64_t next_page = esp_timer_get_time() + 1000000;
#endif
    int64_t next_status = esp_timer_get_time() + 5000000;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));
        const int64_t now = esp_timer_get_time();
        softbr_voice_status_t st;
        softbr_voice_get_status(&st);
#ifdef VOICE_BENCH_PEER
        if (have_peer && !st.link && now >= next_page) {
            ESP_LOGI(TAG, "connect %s", VOICE_BENCH_PEER);
            const esp_err_t ce = softbr_voice_connect_addr(peer);
            ESP_LOGI(TAG, "connect: %s", esp_err_to_name(ce));
            next_page = esp_timer_get_time() + 5000000;
        }
#endif
        auto_call();
        if (now >= next_status) {
            next_status += 5000000;
            status_line();
        }
    }
}
