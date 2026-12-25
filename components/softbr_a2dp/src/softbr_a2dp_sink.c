/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The A2DP sink (softbr_a2dp_sink.h) between the Classic host (btc_host_sink.h) and the outputs.
 *
 * Tasks: the host's event task hands over the media packets (on_media); they are decoded there (sink_media.h) and go
 * into the jitter buffer (sink_jbuf.h). The output task reads it a block at a time at the output's pace, which
 * corrects the drift, applies the volume and passes the block to the PCM callback, the USB port and I2S. The event
 * task here turns what the host reports into the application's events.
 *
 * Locks: rx_mtx (the media parser, the decoder, the stream's format) is taken before jb_mtx (the jitter buffer). The
 * output task takes jb_mtx only, for the copy of a block, so decoding a packet never makes it wait long.
 */
#include "softbr_a2dp_sink.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "soc/soc_caps.h"
#include "bt_classic.h"
#include "btc_host_sink.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#if SOC_USB_SERIAL_JTAG_SUPPORTED
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#endif
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sbr_store.h"
#include "sink_jbuf.h"
#include "sink_media.h"
#include "sink_usbpcm.h"
#include "softbr_features.h"
#include "softbr_internal.h"
#include "softbr_port.h"

#if SOFTBR_WITH_SINK /* the whole file: softbr_features.h */

/* Stacks. The output task runs the application's PCM callback and the I2S driver's write; the event task runs the
 * application's event callback (3 KB, as the source's). */
#ifndef SOFTBR_A2DP_SINK_OUT_STACK
#define SOFTBR_A2DP_SINK_OUT_STACK 4096
#endif
#ifndef SOFTBR_A2DP_EVT_STACK
#define SOFTBR_A2DP_EVT_STACK 3072
#endif
/* Below the radio's engine task and its controller, above the host's event task (10): a block is due every 5 ms, the
 * decoding of a packet may take some of that. */
#define OUT_PRIO 18
#define EVT_PRIO 5

/* The I2S buffers: 4 blocks of 240 frames, 20 ms at 48 kHz and 22 ms at 44.1 kHz. The output task must come back
 * within that; what can keep it away is the radio (its interrupts and engine task, a few ms at a time). */
#define I2S_DESC   4u
#define I2S_FRAMES 240u

/* USB: room for 8 blocks (a block is 1040 bytes), about 46 ms at 44.1 kHz, for a computer that reads in bursts. */
#define USB_TX_BUF 8320u

#define VOL_STEP 8 /* of 127, for a volume key from the source */
#define POS_UNKNOWN 0xFFFFFFFFu
#define EVT_QUEUE 12

static const char *TAG = "softbr_a2dp_sink";

typedef struct {
    softbr_a2dp_sink_event_t id;
    uint32_t                 arg;
} evt_t;

typedef struct {
    softbr_a2dp_sink_config_t cfg;

    /* The media path, under rx_mtx */
    SemaphoreHandle_t rx_mtx;
    sink_media_t      media;
    btc_stream_cfg_t  stream;
    bool              configured;
    bool              streaming;

    /* The jitter buffer, under jb_mtx */
    SemaphoreHandle_t jb_mtx;
    sink_jbuf_t       jb;
    int16_t          *jb_mem;

    /* The output task's */
    TaskHandle_t      out_task;
    SemaphoreHandle_t out_sem;    /* a stream started */
    uint8_t           block[SINK_USBPCM_HEADER + SOFTBR_A2DP_SINK_BLOCK * 4u] __attribute__((aligned(4)));
    uint16_t          usb_number;
    atomic_uint       usb_dropped;
    i2s_chan_handle_t i2s;
    uint32_t          i2s_rate;
    bool              i2s_on;
#if SOFTBR_WITH_VOICE
    atomic_uint       calls;      /* odd: the output is a call's (softbr_sink_call); one more at each start and end */
    SemaphoreHandle_t i2s_mtx;    /* the I2S channel: this task's or the call's */
#endif

    /* Events */
    QueueHandle_t     evq;
    TaskHandle_t      evt_task;
    atomic_bool       track_new;

    atomic_uint       volume;     /* 0..127 */
    atomic_int        gain_q15;
    atomic_uint       output_delay_ms;
    atomic_uint       delay_100us; /* as reported */
    bool              discoverable;
    bool              connectable;

    SemaphoreHandle_t track_mtx;
    softbr_a2dp_sink_track_t track;
    uint8_t           peer_battery; /* 0xFF: not told */
} sink_t;

static sink_t *s_sink; /* set once softbr_a2dp_sink_init has succeeded */

/* The outputs in use; constant for one that is not built in (softbr_features.h), so that its code is dropped */
static inline __attribute__((always_inline)) bool has_i2s(const sink_t *s)
{
    return SOFTBR_WITH_I2S != 0 && s->i2s != NULL;
}

static inline __attribute__((always_inline)) bool i2s_runs(const sink_t *s)
{
    return SOFTBR_WITH_I2S != 0 && s->i2s_on;
}

/* sink_t.calls; odd: a call has the output (softbr_sink_call). The lock goes around the use of the I2S channel. */
static inline __attribute__((always_inline)) unsigned calls(sink_t *s)
{
#if SOFTBR_WITH_VOICE
    return atomic_load(&s->calls);
#else
    (void)s;
    return 0u;
#endif
}

static inline __attribute__((always_inline)) bool in_call(sink_t *s)
{
    return (calls(s) & 1u) != 0u;
}

static inline __attribute__((always_inline)) void i2s_lock(sink_t *s)
{
#if SOFTBR_WITH_VOICE
    xSemaphoreTake(s->i2s_mtx, portMAX_DELAY);
#else
    (void)s;
#endif
}

static inline __attribute__((always_inline)) void i2s_unlock(sink_t *s)
{
#if SOFTBR_WITH_VOICE
    xSemaphoreGive(s->i2s_mtx);
#else
    (void)s;
#endif
}

static inline __attribute__((always_inline)) bool wants_i2s(const softbr_a2dp_sink_config_t *c)
{
    return SOFTBR_WITH_I2S != 0 && (c->outputs & SOFTBR_A2DP_SINK_OUT_I2S);
}

static inline __attribute__((always_inline)) bool wants_usb(const softbr_a2dp_sink_config_t *c)
{
    return SOFTBR_WITH_USB_PCM != 0 && (c->outputs & SOFTBR_A2DP_SINK_OUT_USB);
}

/* Callbacks of the application, set before or after init */
static portMUX_TYPE s_cb_mux = portMUX_INITIALIZER_UNLOCKED;
static struct {
    softbr_a2dp_sink_event_cb_t evt;
    void *evt_ctx;
    softbr_a2dp_sink_pcm_cb_t pcm;
    void *pcm_ctx;
    softbr_a2dp_sink_sbc_cb_t sbc;
    void *sbc_ctx;
#if SOFTBR_WITH_COVER_ART
    softbr_a2dp_sink_cover_cb_t cover;
    void *cover_ctx;
    bool covers; /* the sink asks for pictures */
#endif
#if SOFTBR_WITH_BROWSING
    softbr_a2dp_sink_browse_cb_t browse;
    void *browse_ctx;
#endif
} s_cb;
static SemaphoreHandle_t s_evt_cb_mtx; /* held while the event callback runs: set_event_cb waits for it */
static StaticSemaphore_t s_evt_cb_mtx_buf;
/* The same for the PCM and SBC callbacks (set_pcm_cb, set_sbc_cb wait for a call under way), recursive so that a
 * callback may change its own registration. The browsing callback comes from the SBC callback's task and has its mutex. */
static SemaphoreHandle_t s_pcm_cb_mtx, s_sbc_cb_mtx;
static StaticSemaphore_t s_pcm_cb_mtx_buf, s_sbc_cb_mtx_buf;

static uint8_t vol_to_host(uint8_t v)
{
    return v >= 127u ? 255u : (uint8_t)((v * 255u + 63u) / 127u);
}

/* ---- volume ---- */

static void set_gain(sink_t *s, uint8_t v)
{
    int g = 0;
    if (v > 0u) {
        /* 40 dB over the range, as the source's software volume, then the cap. */
        const float db = ((float)v / 127.0f - 1.0f) * 40.0f + (float)s->cfg.volume_cap_db;
        g = (int)lroundf(32767.0f * powf(10.0f, db / 20.0f));
    }
    atomic_store(&s->gain_q15, g > 32767 ? 32767 : g);
}

static void apply_gain(int16_t *pcm, uint32_t samples, int g)
{
    if (g >= 32767) {
        return;
    }
    for (uint32_t i = 0; i < samples; i++) {
        pcm[i] = (int16_t)(((int32_t)pcm[i] * g) >> 15);
    }
}

/* ---- events ---- */

static void post(sink_t *s, softbr_a2dp_sink_event_t id, uint32_t arg)
{
    const evt_t e = { id, arg };
    (void)xQueueSend(s->evq, &e, 0); /* a full queue (the callback is slow) loses the event, not the link */
}

static void deliver(softbr_a2dp_sink_event_t id, uint32_t arg)
{
    xSemaphoreTake(s_evt_cb_mtx, portMAX_DELAY);
    portENTER_CRITICAL(&s_cb_mux);
    const softbr_a2dp_sink_event_cb_t cb = s_cb.evt;
    void *ctx = s_cb.evt_ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    if (cb) {
        cb(id, arg, ctx);
    }
    xSemaphoreGive(s_evt_cb_mtx);
}

static softbr_a2dp_sink_state_t state_now(const sink_t *s, bt_classic_status_t *st)
{
    bt_classic_get_status(st);
    switch (st->state) {
    case BT_CLASSIC_CONNECTING: return SOFTBR_A2DP_SINK_CONNECTING;
    case BT_CLASSIC_PAIRING: return SOFTBR_A2DP_SINK_PAIRING;
    case BT_CLASSIC_CONFIGURING: return SOFTBR_A2DP_SINK_CONFIGURING;
    case BT_CLASSIC_READY: return SOFTBR_A2DP_SINK_CONNECTED;
    case BT_CLASSIC_STREAMING: return SOFTBR_A2DP_SINK_STREAMING;
    default: return s->connectable ? SOFTBR_A2DP_SINK_WAITING : SOFTBR_A2DP_SINK_IDLE;
    }
}

static void evt_task(void *arg)
{
    sink_t *s = (sink_t *)arg;
    bt_classic_status_t st;
    softbr_a2dp_sink_state_t last = SOFTBR_A2DP_SINK_IDLE;
    for (;;) {
        evt_t e;
        if (xQueueReceive(s->evq, &e, pdMS_TO_TICKS(50)) == pdTRUE) {
            deliver(e.id, e.arg);
        }
        if (atomic_exchange(&s->track_new, false)) {
            deliver(SOFTBR_A2DP_SINK_EVT_TRACK, 0u);
        }
        /* The host has no event for its state: looked at here, as the source does. */
        const softbr_a2dp_sink_state_t now = state_now(s, &st);
        if (now != last) {
            last = now;
            deliver(SOFTBR_A2DP_SINK_EVT_STATE, (uint32_t)now);
        }
    }
}

/* ---- the delay reported to the source ---- */

/* What lies between a packet's arrival and the sound: the jitter buffer's target (which the drift correction holds
 * its average at), the I2S buffers (full but for half a block on average) and what the application buffers after the
 * PCM callback. */
static uint16_t delay_for(const sink_t *s, uint32_t rate)
{
    uint32_t d = (uint32_t)s->cfg.buffer_ms * 10u + atomic_load(&s->output_delay_ms) * 10u;
    if (has_i2s(s)) {
        d += (I2S_DESC * I2S_FRAMES - I2S_FRAMES / 2u) * 10000u / (rate ? rate : 44100u);
    }
    return (uint16_t)(d > 65535u ? 65535u : d);
}

static void report_delay(sink_t *s, uint32_t rate)
{
    const uint16_t d = delay_for(s, rate);
    atomic_store(&s->delay_100us, d);
    (void)btc_host_sink_set_delay(d);
}

/* ---- the host's calls (its event task, and the task that ends a link) ---- */

/* Called from sink_media_feed (rx_mtx held): PCM for the jitter buffer, or silence for lost sound. */
static void put_pcm(void *ctx, const int16_t *pcm, uint32_t frames)
{
    sink_t *s = (sink_t *)ctx;
    xSemaphoreTake(s->jb_mtx, portMAX_DELAY);
    if (pcm) {
        (void)sink_jbuf_write(&s->jb, pcm, frames);
    } else {
        (void)sink_jbuf_write_silence(&s->jb, frames);
    }
    xSemaphoreGive(s->jb_mtx);
}

/* Each SBC frame first: to the application's SBC callback when it has one. */
static bool raw_frame(void *ctx, const uint8_t *frame, uint16_t len, uint32_t ts)
{
    (void)ctx;
    xSemaphoreTakeRecursive(s_sbc_cb_mtx, portMAX_DELAY);
    portENTER_CRITICAL(&s_cb_mux);
    const softbr_a2dp_sink_sbc_cb_t cb = s_cb.sbc;
    void *cb_ctx = s_cb.sbc_ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    if (cb) {
        cb(frame, len, ts, cb_ctx);
    }
    xSemaphoreGiveRecursive(s_sbc_cb_mtx);
    return cb != NULL;
}

static void on_media(void *ctx, const uint8_t *pkt, uint16_t len)
{
    sink_t *s = (sink_t *)ctx;
    xSemaphoreTake(s->rx_mtx, portMAX_DELAY);
    if (s->streaming) {
        sink_media_feed(&s->media, pkt, len);
    }
    xSemaphoreGive(s->rx_mtx);
}

static bool sbc_only(void)
{
    portENTER_CRITICAL(&s_cb_mux);
    const bool on = s_cb.sbc != NULL;
    portEXIT_CRITICAL(&s_cb_mux);
    return on;
}

/* With rx_mtx held: the stream stops taking packets; what the buffer holds still plays. */
static void stop_locked(sink_t *s)
{
    if (s->streaming) {
        s->streaming = false;
        xSemaphoreTake(s->jb_mtx, portMAX_DELAY);
        sink_jbuf_stop(&s->jb);
        xSemaphoreGive(s->jb_mtx);
    }
}

static void on_streaming(void *ctx, bool on)
{
    sink_t *s = (sink_t *)ctx;
    xSemaphoreTake(s->rx_mtx, portMAX_DELAY);
    if (on && s->configured) {
        xSemaphoreTake(s->jb_mtx, portMAX_DELAY);
        sink_jbuf_start(&s->jb, sbc_sample_rate_hz(s->stream.sbc.freq), s->cfg.buffer_ms);
        const uint32_t target = s->jb.target;
        xSemaphoreGive(s->jb_mtx);
        /* Lost packets become silence up to the buffer's target: with more lost it runs dry and primes again. */
        sink_media_start(&s->media, s->stream.scms_t, target);
        s->streaming = true;
        if (!sbc_only()) {
            xSemaphoreGive(s->out_sem);
        }
    } else if (!on) {
        stop_locked(s);
    }
    xSemaphoreGive(s->rx_mtx);
}

static void on_stream(void *ctx, const btc_stream_cfg_t *cfg)
{
    sink_t *s = (sink_t *)ctx;
    if (!cfg) {
        /* One step under the lock: a start from the event task cannot come between the stop and the end of the
         * configuration (the link can end from the API's task, abort_and_disconnect_sync) */
        xSemaphoreTake(s->rx_mtx, portMAX_DELAY);
        stop_locked(s);
        s->configured = false;
        xSemaphoreGive(s->rx_mtx);
        return;
    }
    xSemaphoreTake(s->rx_mtx, portMAX_DELAY);
    if (!s->configured) {
        /* A new stream: its counters start here. */
        const sink_media_ops_t ops = { .put = put_pcm, .raw = raw_frame, .ctx = s };
        sink_media_init(&s->media, &ops);
        atomic_store(&s->usb_dropped, 0u);
        xSemaphoreTake(s->jb_mtx, portMAX_DELAY);
        sink_jbuf_clear_stats(&s->jb);
        xSemaphoreGive(s->jb_mtx);
    }
    s->stream     = *cfg;
    s->configured = true;
    const uint32_t rate = sbc_sample_rate_hz(cfg->sbc.freq);
    xSemaphoreGive(s->rx_mtx);
    /* The host reports the delay to the source right after this call (btc_upper: "the sink reports its delay once
     * configured"), from the value set here. */
    report_delay(s, rate);
    ESP_LOGI(TAG, "stream: %lu Hz, mode %u, %u blocks, %u subbands, bitpool %u..%u%s", (unsigned long)rate,
             (unsigned)cfg->sbc.mode, (unsigned)cfg->sbc.blocks, (unsigned)cfg->sbc.subbands,
             (unsigned)cfg->bitpool_min, (unsigned)cfg->bitpool_max, cfg->scms_t ? ", SCMS-T" : "");
    post(s, SOFTBR_A2DP_SINK_EVT_STREAM, 0u);
}

static void change_volume(sink_t *s, uint8_t v)
{
    atomic_store(&s->volume, v);
    set_gain(s, v);
}

static void on_volume(void *ctx, uint8_t v)
{
    sink_t *s = (sink_t *)ctx;
    change_volume(s, v > 127u ? 127u : v);
    post(s, SOFTBR_A2DP_SINK_EVT_VOLUME, atomic_load(&s->volume));
}

/* The source's volume keys (a source that does not set an absolute volume): a step of our volume. */
static void on_key(void *ctx, bt_classic_media_cmd_t key)
{
    sink_t *s = (sink_t *)ctx;
    int v = (int)atomic_load(&s->volume);
    v += key == BTC_MEDIA_CMD_VOL_UP ? VOL_STEP : key == BTC_MEDIA_CMD_VOL_DOWN ? -VOL_STEP : 0;
    v = v < 0 ? 0 : (v > 127 ? 127 : v);
    change_volume(s, (uint8_t)v);
    (void)bt_classic_set_volume(vol_to_host((uint8_t)v));
    post(s, SOFTBR_A2DP_SINK_EVT_VOLUME, (uint32_t)v);
}

/* Copies a string, cut to fit at a character (UTF-8): the first byte left out must not be a continuation byte. */
static void copy_utf8(char *dst, size_t cap, const uint8_t *src, size_t len)
{
    size_t n = len < cap - 1u ? len : cap - 1u;
    if (n < len) {
        while (n > 0u && (src[n] & 0xC0u) == 0x80u) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* The player's own state stays. */
static void clear_track(softbr_a2dp_sink_track_t *t)
{
    softbr_a2dp_sink_track_t none = { .play_status = t->play_status, .position_ms = POS_UNKNOWN };
    memcpy(none.mode, t->mode, sizeof(none.mode));
    *t = none;
}

static void on_avrcp(void *ctx, bool up)
{
    sink_t *s = (sink_t *)ctx;
    s->peer_battery = 0xFFu;
    if (!up) {
        xSemaphoreTake(s->track_mtx, portMAX_DELAY);
        s->track.play_status = 0u;
        memset(s->track.mode, 0, sizeof(s->track.mode));
        clear_track(&s->track);
        xSemaphoreGive(s->track_mtx);
    }
}

static void on_avrcp_event(void *ctx, const btc_avrcp_event_t *ev)
{
    sink_t *s = (sink_t *)ctx;
    xSemaphoreTake(s->track_mtx, portMAX_DELAY);
    softbr_a2dp_sink_track_t *t = &s->track;
    switch (ev->id) {
    case BTC_AVRCP_EVT_PLAY_STATUS: /* comes twice: the change, and the answer to the next registration */
        if (t->play_status != (uint8_t)ev->value) {
            t->play_status = (uint8_t)ev->value;
            post(s, SOFTBR_A2DP_SINK_EVT_PLAY_STATUS, t->play_status);
        }
        break;
    case BTC_AVRCP_EVT_TRACK: /* its title and the rest come next: the host asks for them */
        clear_track(t);
        atomic_store(&s->track_new, true);
        break;
    case BTC_AVRCP_EVT_POSITION:
        if (t->position_ms != (uint32_t)ev->value) {
            t->position_ms = (uint32_t)ev->value;
            post(s, SOFTBR_A2DP_SINK_EVT_POSITION, t->position_ms);
        }
        break;
    case BTC_AVRCP_EVT_ATTRIBUTE: {
        char num[16];
        copy_utf8(num, sizeof(num), ev->text, ev->len);
        const uint32_t n = (uint32_t)strtoul(num, NULL, 10);
        switch (ev->attr) {
        case 1u: copy_utf8(t->title, sizeof(t->title), ev->text, ev->len); break;
        case 2u: copy_utf8(t->artist, sizeof(t->artist), ev->text, ev->len); break;
        case 3u: copy_utf8(t->album, sizeof(t->album), ev->text, ev->len); break;
        case 4u: t->track_number = n; break;
        case 5u: t->tracks = n; break;
        case 6u: copy_utf8(t->genre, sizeof(t->genre), ev->text, ev->len); break;
        case 7u: t->duration_ms = n; break;
        default: break;
        }
        atomic_store(&s->track_new, true); /* delivered once for all the attributes of one answer */
        break;
    }
    case BTC_AVRCP_EVT_DURATION:
        if (t->duration_ms != (uint32_t)ev->value) {
            t->duration_ms = (uint32_t)ev->value;
            atomic_store(&s->track_new, true);
        }
        break;
    case BTC_AVRCP_EVT_MODE:
        if (ev->attr >= 1u && ev->attr <= sizeof(t->mode) && t->mode[ev->attr - 1u] != (uint8_t)ev->value) {
            t->mode[ev->attr - 1u] = (uint8_t)ev->value;
            post(s, SOFTBR_A2DP_SINK_EVT_PLAYER_MODE, (ev->attr << 8) | (uint32_t)(uint8_t)ev->value);
        }
        break;
    case BTC_AVRCP_EVT_BATTERY:
        if (s->peer_battery != (uint8_t)ev->value) {
            s->peer_battery = (uint8_t)ev->value;
            post(s, SOFTBR_A2DP_SINK_EVT_BATTERY, s->peer_battery);
        }
        break;
    default:
        break;
    }
    xSemaphoreGive(s->track_mtx);
}

#if SOFTBR_WITH_COVER_ART
static void on_cover(void *ctx, const btc_cover_event_t *ev)
{
    (void)ctx;
    const esp_err_t err = ev->status == BTC_COVER_OK               ? ESP_OK
                          : ev->status == BTC_COVER_ERR_REPLACED   ? ESP_ERR_INVALID_STATE
                          : ev->status == BTC_COVER_ERR_NO_CHANNEL ? ESP_ERR_NOT_FINISHED
                                                                   : ESP_FAIL;
    const softbr_a2dp_cover_event_t e = { .id = (softbr_a2dp_cover_event_id_t)ev->id, /* the same numbering */
                                          .err = err, .status = ev->status, .total = ev->total, .data = ev->data,
                                          .len = ev->len, .picture = ev->item };
    xSemaphoreTakeRecursive(s_sbc_cb_mtx, portMAX_DELAY);
    portENTER_CRITICAL(&s_cb_mux);
    const softbr_a2dp_sink_cover_cb_t cb = s_cb.cover;
    void *cb_ctx = s_cb.cover_ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    if (cb) {
        cb(&e, cb_ctx);
    }
    xSemaphoreGiveRecursive(s_sbc_cb_mtx);
}
#endif

#if SOFTBR_WITH_BROWSING
static esp_err_t browse_err(uint8_t status)
{
    switch (status) {
    case BTC_BROWSE_OK: return ESP_OK;
    case BTC_BROWSE_ERR_NO_CHANNEL:
    case BTC_BROWSE_ERR_NO_COMMAND:
    case BTC_BROWSE_ERR_NO_SEARCH:
    case BTC_BROWSE_ERR_NOT_BROWSABLE: return ESP_ERR_NOT_SUPPORTED;
    case BTC_BROWSE_ERR_NO_RESULTS: return ESP_ERR_INVALID_STATE;
    case BTC_BROWSE_ERR_LIST_FULL: return ESP_ERR_NO_MEM;
    case BTC_BROWSE_ERR_NO_ANSWER: return ESP_ERR_TIMEOUT;
    case BTC_BROWSE_ERR_UIDS_CHANGED: return ESP_ERR_INVALID_VERSION;
    case BTC_BROWSE_ERR_NO_SUCH_ITEM: return ESP_ERR_NOT_FOUND;
    default: return ESP_FAIL;
    }
}

static void on_browse(void *ctx, const btc_browse_event_t *ev)
{
    (void)ctx;
    softbr_a2dp_item_t it;
    if (ev->item) {
        it = (softbr_a2dp_item_t){ .uid = ev->item->uid, .folder = ev->item->folder, .playable = ev->item->playable,
                                   .name = ev->item->name, .artist = ev->item->artist, .album = ev->item->album,
                                   .duration_ms = ev->item->duration_ms, .picture = ev->item->picture };
    }
    const softbr_a2dp_browse_event_t e = { .id = (softbr_a2dp_browse_event_id_t)ev->id, /* the same numbering */
                                           .err = browse_err(ev->status), .status = ev->status, .value = ev->value,
                                           .item = ev->item ? &it : NULL };
    xSemaphoreTakeRecursive(s_sbc_cb_mtx, portMAX_DELAY);
    portENTER_CRITICAL(&s_cb_mux);
    const softbr_a2dp_sink_browse_cb_t cb = s_cb.browse;
    void *cb_ctx = s_cb.browse_ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    if (cb) {
        cb(&e, cb_ctx);
    }
    xSemaphoreGiveRecursive(s_sbc_cb_mtx);
}
#endif

/* ---- outputs ---- */

static void amp(const sink_t *s, bool on)
{
    if (s->cfg.i2s.enable >= 0) {
        gpio_set_level((gpio_num_t)s->cfg.i2s.enable, on != s->cfg.i2s.enable_low ? 1 : 0);
    }
}

static esp_err_t i2s_setup(sink_t *s)
{
    const softbr_a2dp_sink_i2s_t *p = &s->cfg.i2s;
    if (p->enable >= 0) {
        if (!GPIO_IS_VALID_OUTPUT_GPIO(p->enable)) {
            return ESP_ERR_INVALID_ARG;
        }
        /* the off level first: an output that comes up low would switch an active-low amplifier on for a moment */
        amp(s, false);
        const gpio_config_t g = {
            .pin_bit_mask = 1ull << p->enable,
            .mode = GPIO_MODE_OUTPUT,
        };
        esp_err_t err = gpio_config(&g);
        if (err != ESP_OK) {
            return err;
        }
        amp(s, false);
    }
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    cc.dma_desc_num = I2S_DESC;
    cc.dma_frame_num = I2S_FRAMES;
    cc.auto_clear_after_cb = true; /* late: silence, not the last buffer again */
    esp_err_t err = i2s_new_channel(&cc, &s->i2s, NULL);
    if (err != ESP_OK) {
        s->i2s = NULL;
        return err;
    }
    const i2s_std_config_t sc = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = p->mclk >= 0 ? (gpio_num_t)p->mclk : I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)p->bclk,
            .ws = (gpio_num_t)p->ws,
            .dout = (gpio_num_t)p->dout,
            .din = I2S_GPIO_UNUSED,
        },
    };
    s->i2s_rate = 44100u;
    return i2s_channel_init_std_mode(s->i2s, &sc);
}

static void i2s_stop(sink_t *s)
{
    if (i2s_runs(s)) {
        amp(s, false);
        (void)i2s_channel_disable(s->i2s);
        s->i2s_on = false;
    }
}

static void i2s_start(sink_t *s, uint32_t rate)
{
    if (!has_i2s(s)) {
        return;
    }
    i2s_stop(s);
    if (rate != s->i2s_rate) {
        const i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(rate);
        const esp_err_t err = i2s_channel_reconfig_std_clock(s->i2s, &clk);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "I2S at %lu Hz: %s", (unsigned long)rate, esp_err_to_name(err));
            return;
        }
        s->i2s_rate = rate;
    }
    /* the enable first, then the clocks: some boards switch the DAC's supply with it, and a DAC wants its supply
     * before its clocks; the channel starts with silence (auto_clear_after_cb) */
    amp(s, true);
    if (i2s_channel_enable(s->i2s) == ESP_OK) {
        s->i2s_on = true;
    } else {
        amp(s, false);
    }
}

static esp_err_t usb_setup(void)
{
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    if (usb_serial_jtag_is_driver_installed()) {
        return ESP_OK;
    }
    usb_serial_jtag_driver_config_t uc = { .tx_buffer_size = USB_TX_BUF, .rx_buffer_size = 256 };
    const esp_err_t err = usb_serial_jtag_driver_install(&uc);
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
    if (err == ESP_OK) {
        usb_serial_jtag_vfs_use_driver(); /* the log on the same port goes through the driver, between the blocks */
    }
#endif
    return err;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

static void usb_write(sink_t *s, uint32_t rate, uint8_t flags)
{
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    sink_usbpcm_header(s->block, (const int16_t *)&s->block[SINK_USBPCM_HEADER], SOFTBR_A2DP_SINK_BLOCK, 2u, rate,
                       s->usb_number++, flags);
    /* All or nothing, without waiting: the output keeps its own pace, and the number shows the reader a lost block. */
    if (usb_serial_jtag_write_bytes(s->block, sizeof(s->block), 0) != (int)sizeof(s->block)) {
        atomic_fetch_add(&s->usb_dropped, 1u);
    }
#else
    (void)s;
    (void)rate;
    (void)flags;
#endif
}

/* The system timer as the output's clock: waits until the block handed over now is due to end, at `rate`. */
static void pace(int64_t *due_ns, uint32_t *rem, uint32_t rate)
{
    const int64_t now_ns = esp_timer_get_time() * 1000;
    if (*due_ns == 0 || now_ns - *due_ns > 50000000) {
        *due_ns = now_ns; /* the first block, or more than 50 ms behind: from now on */
        *rem = 0u;
    }
    const uint64_t num = (uint64_t)SOFTBR_A2DP_SINK_BLOCK * 1000000000u + *rem;
    *due_ns += (int64_t)(num / rate);
    *rem = (uint32_t)(num % rate);
    const int64_t wait_ms = (*due_ns - now_ns) / 1000000;
    /* Always a real sleep: at this priority a loop that only looked at the clock would keep the tasks below from
     * running, the one that fills the buffer among them. */
    vTaskDelay(pdMS_TO_TICKS(wait_ms > 0 ? (uint32_t)wait_ms : 1u));
}

/* A block to the I2S output, at its pace. False: it does not run, or a call has it. */
static bool i2s_block(sink_t *s, const int16_t *pcm)
{
    i2s_lock(s);
    const bool ours = i2s_runs(s) && !in_call(s);
    if (ours) {
        size_t done_bytes = 0u;
        (void)i2s_channel_write(s->i2s, pcm, SOFTBR_A2DP_SINK_BLOCK * 4u, &done_bytes, 1000);
    }
    i2s_unlock(s);
    return ours;
}

/* Plays a stream from its start until the buffer has run out after its end. During a call its sound is taken from the
 * buffer at the same pace and dropped. */
static void play(sink_t *s)
{
    int16_t *const pcm = (int16_t *)&s->block[SINK_USBPCM_HEADER];
    uint32_t rate = 0u, underruns = 0u, rem = 0u;
    int64_t  due_ns = 0;
    uint8_t  flags = SINK_USBPCM_FLAG_GAP;
    unsigned seen = 0u; /* calls */
    for (;;) {
        xSemaphoreTake(s->jb_mtx, portMAX_DELAY);
        const uint32_t r = s->jb.rate;
        const uint32_t audio = sink_jbuf_read(&s->jb, pcm, SOFTBR_A2DP_SINK_BLOCK);
        const bool done = s->jb.state == SINK_JBUF_IDLE && audio == 0u;
        if (s->jb.st.underruns != underruns) {
            underruns = s->jb.st.underruns;
            flags |= SINK_USBPCM_FLAG_GAP;
        }
        xSemaphoreGive(s->jb_mtx);
        if (done) {
            break;
        }
        const unsigned n_calls = calls(s);
        if (r != rate || n_calls != seen) { /* also after a call shorter than a block */
            rate = r;
            seen = n_calls;
            due_ns = 0;
            i2s_lock(s);
            if (!in_call(s)) {
                i2s_start(s, rate);
            }
            i2s_unlock(s);
        }
        if ((n_calls & 1u) != 0u) {
            flags |= SINK_USBPCM_FLAG_GAP;
            pace(&due_ns, &rem, rate);
            continue;
        }
        apply_gain(pcm, SOFTBR_A2DP_SINK_BLOCK * 2u, atomic_load(&s->gain_q15));
        xSemaphoreTakeRecursive(s_pcm_cb_mtx, portMAX_DELAY);
        portENTER_CRITICAL(&s_cb_mux);
        const softbr_a2dp_sink_pcm_cb_t cb = s_cb.pcm;
        void *ctx = s_cb.pcm_ctx;
        portEXIT_CRITICAL(&s_cb_mux);
        if (cb) {
            cb(pcm, SOFTBR_A2DP_SINK_BLOCK, rate, ctx);
        }
        xSemaphoreGiveRecursive(s_pcm_cb_mtx);
        if (wants_usb(&s->cfg)) {
            usb_write(s, rate, flags);
            flags = 0u;
        }
        if (!i2s_block(s, pcm) && !(cb && s->cfg.pcm_cb_paces)) {
            pace(&due_ns, &rem, rate);
        }
    }
    if (has_i2s(s)) {
        /* The end of the sound is still in the I2S buffers: silence behind it lets it out before the clocks stop. */
        memset(pcm, 0, SOFTBR_A2DP_SINK_BLOCK * 4u);
        for (uint32_t n = 0u; n < I2S_DESC * I2S_FRAMES && i2s_block(s, pcm); n += SOFTBR_A2DP_SINK_BLOCK) {
        }
        i2s_lock(s);
        if (!in_call(s)) {
            i2s_stop(s);
        }
        i2s_unlock(s);
    }
}

#if SOFTBR_WITH_VOICE
/* ---- the output during a call (softbr_voice.c, its audio task) ---- */

bool softbr_sink_shares_i2s(int bclk, int ws, int dout)
{
    const sink_t *s = s_sink;
    const softbr_a2dp_sink_i2s_t *p = s ? &s->cfg.i2s : NULL;
    return s && has_i2s(s) && ((bclk < 0 && ws < 0 && dout < 0) || (bclk == p->bclk && ws == p->ws && dout == p->dout));
}

bool softbr_sink_call(uint32_t rate, bool i2s)
{
    sink_t *s = s_sink;
    if (!s) {
        return false;
    }
    const bool had = in_call(s); /* only the caller's task changes it */
    if (rate != 0u && !had) {
        atomic_fetch_add(&s->calls, 1u); /* before the lock: the output task lets go of the channel */
    }
    i2s_lock(s);
    if (rate != 0u && i2s) {
        i2s_start(s, rate);
    } else if (rate != 0u || had) {
        i2s_stop(s); /* the music's, or the call's that is over: the output task starts it again for its stream */
    }
    const bool runs = rate != 0u && i2s && i2s_runs(s);
    if (rate == 0u && had) {
        atomic_fetch_add(&s->calls, 1u); /* after the stop: the output task starts the channel once, when it sees this */
    }
    i2s_unlock(s);
    return runs;
}

void softbr_sink_call_write(const int16_t *pcm, size_t samples)
{
    sink_t *s = s_sink;
    int16_t both[2u * 64u];
    while (s && i2s_runs(s) && samples != 0u) {
        const size_t n = samples < 64u ? samples : 64u;
        for (size_t i = 0; i < n; i++) {
            both[2u * i] = both[2u * i + 1u] = pcm[i];
        }
        size_t done = 0u;
        (void)i2s_channel_write(s->i2s, both, n * 4u, &done, 0); /* late or early: dropped, the link has the pace */
        pcm += n;
        samples -= n;
    }
}
#endif

static void out_task(void *arg)
{
    sink_t *s = (sink_t *)arg;
    for (;;) {
        xSemaphoreTake(s->out_sem, portMAX_DELAY);
        xSemaphoreTake(s->jb_mtx, portMAX_DELAY);
        const bool idle = s->jb.state == SINK_JBUF_IDLE;
        xSemaphoreGive(s->jb_mtx);
        if (!idle) {
            play(s);
        }
    }
}

/* ---- API ---- */

static void sink_free(sink_t *s)
{
    if (!s) {
        return;
    }
    if (has_i2s(s)) {
        (void)i2s_del_channel(s->i2s);
    }
    if (s->rx_mtx) vSemaphoreDelete(s->rx_mtx);
    if (s->jb_mtx) vSemaphoreDelete(s->jb_mtx);
    if (s->out_sem) vSemaphoreDelete(s->out_sem);
    if (s->track_mtx) vSemaphoreDelete(s->track_mtx);
#if SOFTBR_WITH_VOICE
    if (s->i2s_mtx) vSemaphoreDelete(s->i2s_mtx);
#endif
    if (s->evq) vQueueDelete(s->evq);
    free(s->jb_mem);
    free(s);
}

static sink_t *sink_new(const softbr_a2dp_sink_config_t *cfg, esp_err_t *err)
{
    *err = ESP_ERR_NO_MEM;
    sink_t *s = heap_caps_calloc(1, sizeof(*s), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s) {
        return NULL;
    }
    s->cfg = *cfg;
    softbr_a2dp_sink_config_t *c = &s->cfg;
    c->max_bitpool = c->max_bitpool ? c->max_bitpool : 53u;
    c->buffer_ms = c->buffer_ms ? c->buffer_ms : 150u;
    c->buffer_ms = c->buffer_ms < 40u ? 40u : (c->buffer_ms > 500u ? 500u : c->buffer_ms);
    c->max_correction_ppm = c->max_correction_ppm ? c->max_correction_ppm : 1000u;
    c->volume = c->volume > 127u ? 127u : c->volume;
    c->volume_cap_db = c->volume_cap_db > 0 ? 0 : (c->volume_cap_db < -60 ? -60 : c->volume_cap_db);
    atomic_init(&s->output_delay_ms, c->output_delay_ms);

    /* Sized for 48 kHz, the highest rate a stream can have (sink_jbuf_capacity). */
    const uint32_t frames = sink_jbuf_capacity(c->buffer_ms, 48000u);
    s->jb_mem    = heap_caps_malloc((size_t)frames * 2u * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s->rx_mtx    = xSemaphoreCreateMutex();
    s->jb_mtx    = xSemaphoreCreateMutex();
    s->track_mtx = xSemaphoreCreateMutex();
    s->out_sem   = xSemaphoreCreateBinary();
    s->evq       = xQueueCreate(EVT_QUEUE, sizeof(evt_t));
    if (!s->jb_mem || !s->rx_mtx || !s->jb_mtx || !s->track_mtx || !s->out_sem || !s->evq) {
        ESP_LOGE(TAG, "no memory for the jitter buffer (%lu bytes)", (unsigned long)(frames * 4u));
        sink_free(s);
        return NULL;
    }
#if SOFTBR_WITH_VOICE
    s->i2s_mtx = xSemaphoreCreateMutex();
    if (!s->i2s_mtx) {
        sink_free(s);
        return NULL;
    }
#endif
    sink_jbuf_init(&s->jb, s->jb_mem, frames, c->max_correction_ppm);
    s->track.position_ms = POS_UNKNOWN;
    change_volume(s, c->volume);

    if (wants_i2s(c)) {
        *err = i2s_setup(s);
        if (*err != ESP_OK) {
            ESP_LOGE(TAG, "I2S output: %s", esp_err_to_name(*err));
            sink_free(s);
            return NULL;
        }
    }
    if (wants_usb(c)) {
        *err = usb_setup();
        if (*err != ESP_OK) {
            ESP_LOGE(TAG, "USB output: %s", esp_err_to_name(*err));
            sink_free(s);
            return NULL;
        }
    }
    *err = ESP_OK;
    return s;
}

esp_err_t softbr_a2dp_sink_init(const softbr_a2dp_sink_config_t *cfg)
{
    static sink_t *pending; /* made by an init that failed after it: the next one goes on with it */
    static bool host_up;
    if (s_sink || softbr_role == SOFTBR_ROLE_SOURCE || softbr_role == SOFTBR_ROLE_VOICE) {
        return ESP_ERR_INVALID_STATE;
    }
    const softbr_a2dp_sink_config_t def = SOFTBR_A2DP_SINK_CONFIG_DEFAULT();
    if (!cfg) {
        cfg = &def;
    }
    if (((cfg->outputs & SOFTBR_A2DP_SINK_OUT_I2S) && !SOFTBR_WITH_I2S) ||
        ((cfg->outputs & SOFTBR_A2DP_SINK_OUT_USB) && !SOFTBR_WITH_USB_PCM)) {
        ESP_LOGE(TAG, "an output that is not built in (SOFTBR_WITH_I2S, SOFTBR_WITH_USB_PCM)");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (wants_i2s(cfg) && (cfg->i2s.bclk < 0 || cfg->i2s.ws < 0 || cfg->i2s.dout < 0)) {
        ESP_LOGE(TAG, "I2S output: set the bclk, ws and dout pins");
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_pcm_cb_mtx) {
        s_pcm_cb_mtx = xSemaphoreCreateRecursiveMutexStatic(&s_pcm_cb_mtx_buf);
        s_sbc_cb_mtx = xSemaphoreCreateRecursiveMutexStatic(&s_sbc_cb_mtx_buf);
    }
    if (!s_evt_cb_mtx) {
        s_evt_cb_mtx = xSemaphoreCreateMutexStatic(&s_evt_cb_mtx_buf);
    }
    bool bonds = false;
    esp_err_t err = softbr_lower_start(cfg->store_bonds, &bonds);
    if (err != ESP_OK) {
        return err;
    }

    sink_t *s = pending ? pending : sink_new(cfg, &err);
    if (!s) {
        return err;
    }
    pending = s;

    const btc_host_sink_cfg_t hc = {
        .ops = {
            .ctx            = s,
            .on_stream      = on_stream,
            .on_streaming   = on_streaming,
            .on_media       = on_media,
            .on_volume      = on_volume,
            .on_key         = SOFTBR_WITH_AVRCP ? on_key : NULL,
            .on_avrcp       = SOFTBR_WITH_AVRCP ? on_avrcp : NULL,
            .on_avrcp_event = SOFTBR_WITH_AVRCP ? on_avrcp_event : NULL,
#if SOFTBR_WITH_BROWSING
            .on_browse      = on_browse,
#endif
#if SOFTBR_WITH_COVER_ART
            .on_cover       = s_cb.cover ? on_cover : NULL,
#endif
        },
        .max_bitpool = s->cfg.max_bitpool,
        .scms_t      = s->cfg.scms_t,
        .delay_100us = delay_for(s, 44100u),
    };
    softbr_role = SOFTBR_ROLE_SINK;
    if (!host_up) {
        err = btc_host_sink_setup(&hc);
        if (err != ESP_OK) {
            return err;
        }
#if SOFTBR_WITH_COVER_ART
        s_cb.covers = hc.ops.on_cover != NULL;
#endif
        atomic_store(&s->delay_100us, hc.delay_100us);
        bt_classic_config_t bc = BT_CLASSIC_CONFIG_DEFAULT();
        bc.device_name = s->cfg.device_name ? s->cfg.device_name : "softbr-a2dp sink";
        bc.legacy_pin = s->cfg.legacy_pin ? s->cfg.legacy_pin : "0000";
        if (SOFTBR_WITH_BONDS != 0 && bonds) {
            bc.kv = sbr_store_kv();
        }
        err = bt_classic_init(&bc);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Classic host did not start: %s", esp_err_to_name(err));
            return err;
        }
        host_up = true;
        SOFTBR_HEAP("host");
    }
    if (!bt_classic_c6_supported()) {
        ESP_LOGE(TAG, "Soft-BR did not answer the host's ping (port %s)", softbr_port_name());
        return ESP_ERR_NOT_SUPPORTED;
    }
    (void)bt_classic_set_volume(vol_to_host(s->cfg.volume));

    if (xTaskCreate(out_task, "softbr_sink", SOFTBR_A2DP_SINK_OUT_STACK, s, OUT_PRIO, &s->out_task) != pdPASS ||
        xTaskCreate(evt_task, "softbr_snk_ev", SOFTBR_A2DP_EVT_STACK, s, EVT_PRIO, &s->evt_task) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the tasks");
        if (s->out_task) {
            vTaskDelete(s->out_task);
            s->out_task = NULL;
        }
        return ESP_ERR_NO_MEM;
    }
    pending = NULL;
    s_sink = s;
    softbr_role_up = true;
    ESP_LOGI(TAG, "up: port %s, jitter buffer %u ms (%lu frames)", softbr_port_name(), (unsigned)s->cfg.buffer_ms,
             (unsigned long)s->jb.cap);
    return ESP_OK;
}

void softbr_a2dp_sink_set_event_cb(softbr_a2dp_sink_event_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s_cb_mux);
    s_cb.evt = cb;
    s_cb.evt_ctx = ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    sink_t *s = s_sink;
    if (s && s_evt_cb_mtx && xTaskGetCurrentTaskHandle() != s->evt_task) {
        xSemaphoreTake(s_evt_cb_mtx, portMAX_DELAY); /* a callback under way has finished after this */
        xSemaphoreGive(s_evt_cb_mtx);
    }
}

void softbr_a2dp_sink_set_pcm_cb(softbr_a2dp_sink_pcm_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s_cb_mux);
    s_cb.pcm = cb;
    s_cb.pcm_ctx = ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    if (s_pcm_cb_mtx) {
        xSemaphoreTakeRecursive(s_pcm_cb_mtx, portMAX_DELAY); /* a call under way has finished after this */
        xSemaphoreGiveRecursive(s_pcm_cb_mtx);
    }
}

void softbr_a2dp_sink_set_sbc_cb(softbr_a2dp_sink_sbc_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s_cb_mux);
    s_cb.sbc = cb;
    s_cb.sbc_ctx = ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    if (s_sbc_cb_mtx) {
        xSemaphoreTakeRecursive(s_sbc_cb_mtx, portMAX_DELAY); /* a call under way has finished after this */
        xSemaphoreGiveRecursive(s_sbc_cb_mtx);
    }
}

#if SOFTBR_WITH_INCOMING
esp_err_t softbr_a2dp_sink_set_scan(bool discoverable, bool connectable)
{
    sink_t *s = s_sink;
    if (!s) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t cod = s->cfg.class_of_device;
    if (SOFTBR_WITH_VOICE != 0 && cod == 0u) {
        cod = softbr_voice_class(); /* with calls: a headset */
    }
    cod = cod ? cod : 0x240414u;
    const esp_err_t err = bt_classic_set_scan(discoverable, connectable, cod);
    if (err == ESP_OK) {
        s->discoverable = discoverable;
        s->connectable = connectable;
    }
    return err;
}
#endif

esp_err_t softbr_a2dp_sink_connect_addr(const uint8_t addr[6])
{
    if (!s_sink) {
        return ESP_ERR_INVALID_STATE;
    }
    return addr ? bt_classic_connect_addr(addr, 0, 1) : ESP_ERR_INVALID_ARG;
}

esp_err_t softbr_a2dp_sink_connect_last(void)
{
    return s_sink ? bt_classic_connect_bonded() : ESP_ERR_INVALID_STATE;
}

esp_err_t softbr_a2dp_sink_disconnect(void)
{
    return s_sink ? bt_classic_disconnect() : ESP_ERR_INVALID_STATE;
}

#if SOFTBR_WITH_AVRCP
esp_err_t softbr_a2dp_sink_key(softbr_a2dp_key_t key)
{
    if (!s_sink) {
        return ESP_ERR_INVALID_STATE;
    }
    const bool released = ((unsigned)key & SOFTBR_A2DP_KEY_RELEASED) != 0u;
    const unsigned k = (unsigned)key & ~(unsigned)SOFTBR_A2DP_KEY_RELEASED;
    if (k < SOFTBR_A2DP_KEY_PLAY || k > SOFTBR_A2DP_KEY_MUTE ||
        (released && k != SOFTBR_A2DP_KEY_FAST_FORWARD && k != SOFTBR_A2DP_KEY_REWIND)) {
        return ESP_ERR_INVALID_ARG;
    }
    return btc_host_sink_key((bt_classic_media_cmd_t)key); /* the same numbering */
}
#endif

#if SOFTBR_WITH_TRACK_INFO
esp_err_t softbr_a2dp_sink_set_player_mode(softbr_a2dp_mode_t mode, uint8_t value)
{
    if (!s_sink) {
        return ESP_ERR_INVALID_STATE;
    }
    if (mode < SOFTBR_A2DP_MODE_EQUALIZER || mode > SOFTBR_A2DP_MODE_SCAN || value > 7u ||
        !(btc_player_mode_values((unsigned)mode) & (1u << value))) {
        return ESP_ERR_INVALID_ARG;
    }
    return btc_host_sink_key(BTC_MEDIA_CMD_MODE((unsigned)mode, value));
}

esp_err_t softbr_a2dp_sink_set_battery(softbr_a2dp_battery_t level)
{
    return s_sink ? btc_host_sink_battery((unsigned)level) : ESP_ERR_INVALID_STATE;
}
#endif

esp_err_t softbr_a2dp_sink_set_volume(uint8_t volume)
{
    sink_t *s = s_sink;
    if (!s) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t v = volume > 127u ? 127u : volume;
    change_volume(s, v);
    return bt_classic_set_volume(vol_to_host(v)); /* a source that follows it is told */
}

uint8_t softbr_a2dp_sink_get_volume(void)
{
    return s_sink ? (uint8_t)atomic_load(&s_sink->volume) : 0u;
}

esp_err_t softbr_a2dp_sink_set_output_delay(uint16_t delay_ms)
{
    sink_t *s = s_sink;
    if (!s) {
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store(&s->output_delay_ms, delay_ms);
    xSemaphoreTake(s->rx_mtx, portMAX_DELAY);
    const uint32_t rate = s->configured ? sbc_sample_rate_hz(s->stream.sbc.freq) : 44100u;
    xSemaphoreGive(s->rx_mtx);
    report_delay(s, rate);
    return ESP_OK;
}

esp_err_t softbr_a2dp_sink_start(void)
{
    return s_sink ? bt_classic_start() : ESP_ERR_INVALID_STATE;
}

esp_err_t softbr_a2dp_sink_suspend(void)
{
    return s_sink ? bt_classic_stop() : ESP_ERR_INVALID_STATE;
}

#if SOFTBR_WITH_TRACK_INFO
esp_err_t softbr_a2dp_sink_get_track(softbr_a2dp_sink_track_t *out)
{
    sink_t *s = s_sink;
    if (!s) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s->track_mtx, portMAX_DELAY);
    *out = s->track;
    xSemaphoreGive(s->track_mtx);
    return ESP_OK;
}
#endif

#if SOFTBR_WITH_COVER_ART
esp_err_t softbr_a2dp_sink_set_cover_cb(softbr_a2dp_sink_cover_cb_t cb, void *ctx)
{
    if (s_sink && !s_cb.covers) {
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&s_cb_mux);
    s_cb.cover = cb;
    s_cb.cover_ctx = ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    if (s_sbc_cb_mtx) {
        xSemaphoreTakeRecursive(s_sbc_cb_mtx, portMAX_DELAY); /* a call under way has finished after this */
        xSemaphoreGiveRecursive(s_sbc_cb_mtx);
    }
    return ESP_OK;
}
#endif

#if SOFTBR_WITH_BROWSING
void softbr_a2dp_sink_set_browse_cb(softbr_a2dp_sink_browse_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s_cb_mux);
    s_cb.browse = cb;
    s_cb.browse_ctx = ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    if (s_sbc_cb_mtx) {
        xSemaphoreTakeRecursive(s_sbc_cb_mtx, portMAX_DELAY); /* a call under way has finished after this */
        xSemaphoreGiveRecursive(s_sbc_cb_mtx);
    }
}

static esp_err_t browse(btc_browse_request_t r)
{
    return s_sink ? btc_host_sink_browse(&r) : ESP_ERR_INVALID_STATE;
}

esp_err_t softbr_a2dp_sink_browse_open(void)
{
    return browse((btc_browse_request_t){ .op = BTC_BROWSE_OPEN });
}

/* A request about items in one of the three lists; the public numbering of `in` is the module's own. */
static esp_err_t browse_in(softbr_a2dp_browse_in_t in, btc_browse_request_t r)
{
    if ((unsigned)in > (unsigned)SOFTBR_A2DP_IN_RESULTS) {
        return ESP_ERR_INVALID_ARG;
    }
    r.in = (btc_browse_in_t)in;
    return browse(r);
}

esp_err_t softbr_a2dp_sink_browse_list(softbr_a2dp_browse_in_t in, uint32_t first, uint32_t count)
{
    return browse_in(in, (btc_browse_request_t){ .op = BTC_BROWSE_LIST, .first = first, .count = count });
}

esp_err_t softbr_a2dp_sink_browse_enter(uint64_t folder)
{
    return browse((btc_browse_request_t){ .op = BTC_BROWSE_ENTER, .uid = folder });
}

esp_err_t softbr_a2dp_sink_browse_leave(void)
{
    return browse((btc_browse_request_t){ .op = BTC_BROWSE_LEAVE });
}

esp_err_t softbr_a2dp_sink_browse_play(softbr_a2dp_browse_in_t in, uint64_t uid)
{
    return browse_in(in, (btc_browse_request_t){ .op = BTC_BROWSE_PLAY, .uid = uid });
}

esp_err_t softbr_a2dp_sink_browse_search(const char *text)
{
    return text ? browse((btc_browse_request_t){ .op = BTC_BROWSE_SEARCH, .text = text }) : ESP_ERR_INVALID_ARG;
}

esp_err_t softbr_a2dp_sink_browse_add(softbr_a2dp_browse_in_t in, uint64_t uid)
{
    return browse_in(in, (btc_browse_request_t){ .op = BTC_BROWSE_ADD, .uid = uid });
}

#if SOFTBR_WITH_COVER_ART
esp_err_t softbr_a2dp_sink_browse_picture(uint32_t picture)
{
    return s_sink ? btc_host_sink_picture(picture) : ESP_ERR_INVALID_STATE;
}
#endif
#endif

void softbr_a2dp_sink_get_status(softbr_a2dp_sink_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    sink_t *s = s_sink;
    if (!s) {
        return;
    }
    bt_classic_status_t st;
    out->state = state_now(s, &st);
    out->discoverable = s->discoverable;
    out->connectable = s->connectable;
    out->bonded = st.bonded;
    out->encrypted = st.encrypted;
    out->secure = st.secure;
    out->avrcp = st.avrcp_connected;
    memcpy(out->peer_addr, st.peer_addr, sizeof(out->peer_addr));
    memcpy(out->peer_name, st.peer_name, sizeof(out->peer_name));
    out->peer_name[sizeof(out->peer_name) - 1] = '\0';
    out->last_disconnect_reason = st.last_disconnect_reason;
    out->volume = (uint8_t)atomic_load(&s->volume);
    out->delay_ms = (uint16_t)(atomic_load(&s->delay_100us) / 10u);
    out->usb_dropped = atomic_load(&s->usb_dropped);

    xSemaphoreTake(s->rx_mtx, portMAX_DELAY);
    if (s->configured) {
        const btc_stream_cfg_t *c = &s->stream;
        out->stream.sample_rate = sbc_sample_rate_hz(c->sbc.freq);
        out->stream.channels = c->sbc.mode == SBC_MODE_MONO ? 1u : 2u;
        out->stream.channel_mode = (uint8_t)c->sbc.mode;
        out->stream.blocks = c->sbc.blocks;
        out->stream.subbands = c->sbc.subbands;
        out->stream.bitpool_min = c->bitpool_min;
        out->stream.bitpool_max = c->bitpool_max;
        out->stream.scms_t = c->scms_t;
        out->stream.delay_reporting = c->delay_reporting;
    }
    out->packets = s->media.rx.st.packets;
    out->packets_lost = s->media.rx.st.lost;
    out->frames = s->media.frames;
    out->frames_bad = s->media.frames_bad + s->media.rx.st.bad + s->media.rx.st.frag_dropped;
    out->concealed = s->media.concealed;
    xSemaphoreGive(s->rx_mtx);

    xSemaphoreTake(s->jb_mtx, portMAX_DELAY);
    out->underruns = s->jb.st.underruns;
    out->overruns = s->jb.st.overruns;
    out->drift_removed = s->jb.st.removed;
    out->drift_inserted = s->jb.st.inserted;
    out->drift_ppm = (int16_t)s->jb.ppm;
    out->buffer_ms = (uint16_t)((uint64_t)sink_jbuf_avg(&s->jb) * 1000u / (s->jb.rate ? s->jb.rate : 44100u));
    xSemaphoreGive(s->jb_mtx);
}

#endif /* SOFTBR_WITH_SINK */
