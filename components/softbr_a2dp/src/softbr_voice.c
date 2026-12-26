/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Voice (softbr_voice.h) between the Classic host's voice role (btc_host_voice.h) and the outputs.
 *
 * The host's event task runs the voice link (voice_link.c: SDP, RFCOMM, HFP or HSP) and the synchronous link's
 * setup (LMP). The packets of the synchronous link come in the transport's receive thread, one per instance (3.75
 * ms), and go to the audio task through a small queue: it decodes them (voice_audio.c, with concealment), hands the
 * PCM to the outputs and sends one packet back for each, made from the microphone's PCM. Nothing else paces the
 * audio: the link's clock is the only one.
 */
#include "softbr_voice.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "soc/soc_caps.h"
#include "bt_classic.h"
#include "btc_host_voice.h"
#include "btc_l2cap_avdtp.h"
#include "driver/i2s_std.h"
#if SOC_USB_SERIAL_JTAG_SUPPORTED
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#endif
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sbr_store.h"
#include "sink_usbpcm.h"
#include "softbr_a2dp_sink.h"
#include "softbr_features.h"
#include "softbr_internal.h"
#include "softbr_port.h"
#include "voice_audio.h"
#include "voice_link.h"

#if SOFTBR_WITH_VOICE /* the whole file: softbr_features.h */

static const char *TAG = "softbr_voice";

#define RXQ          16u   /* packets waiting for the audio task: 60 ms */
#define AUDIO_PRIO   12    /* above the host's event task (10), below the radio */
#ifndef SOFTBR_VOICE_STACK
#define SOFTBR_VOICE_STACK 6144 /* the audio task: the codec and the callbacks of the application */
#endif
#define PRIME_PKTS   2u    /* sent when the link starts, so that the controller's queue is never empty */
#define BACKLOG_MAX  6u    /* more waiting (22.5 ms) and the task is behind: the oldest are dropped */
#define BUSY_MAX_US  10000 /* the longest the task works without blocking: then it sleeps a tick */
#define MUSIC_WAIT   8u    /* ticks (4 s) our own link has for its music before the calls are set up without it */
#define SLC_WAIT     4u    /* ticks (2 s) a link the peer opened waits for the peer's service level connection */
#define USB_FRAMES   240u  /* samples per USB block: 30 ms of CVSD, 15 ms of mSBC (whole blocks: a lost one is known) */
#define USB_BLOCK    (SINK_USBPCM_HEADER + 2u * USB_FRAMES)

enum {
    REQ_AUDIO_ON  = 1u << 0,
    REQ_AUDIO_OFF = 1u << 1,
    REQ_RING      = 1u << 2,
    REQ_DIAL      = 1u << 3,
    REQ_ANSWER    = 1u << 4,
    REQ_HANGUP    = 1u << 5,
    REQ_GAINS     = 1u << 6,
    REQ_NUMBER    = 1u << 7, /* HF: dial v->number, none: the last one again */
    REQ_STATE     = 1u << 9, /* battery and indicators */
    REQ_TAG       = 1u << 10, /* AG: v->tag is the voice tag's number */
};

/* What waits in voice_t.todo: a tone as it is, else one of these with a value */
#define TODO_N         16u
#define TODO_CALLS     0x80u
#define TODO_ASSISTANT 0x90u
#define TODO_STATE     0xA0u /* what the assistant does */
#define TODO_TEXT      0xA8u /* voice_t.text */
#define TODO_HOLD      0xA9u /* the call that rings */
#define TODO_TAG       0xAAu /* HF: ask for a voice tag's number */

typedef struct {
    uint8_t d[VOICE_PKT_BYTES];
    uint8_t status;
} pkt_t;

typedef struct {
    softbr_voice_config_t cfg;
    voice_link_t vl;
    /* event task */
    bool link, ours, slc;
    uint8_t slc_wait;
    uint8_t want_codec;  /* of the request under way */
    /* other tasks' requests, done by the event task */
    atomic_uint req;
    portMUX_TYPE number_mux;
    char number[HFP_NUMBER_MAX];
    atomic_uchar gain_spk, gain_mic;
#if SOFTBR_WITH_CALL_OPTIONS
    char tag[HFP_NUMBER_MAX]; /* number_mux */
    portMUX_TYPE todo_mux;   /* todo: done in order, one AT command each */
    uint8_t todo[TODO_N];
    uint8_t todo_rd, todo_n;
    struct {                 /* a text of the assistant: whoever sets `used` fills it; free again when it went out */
        bool used;
        uint8_t kind, op;
        uint16_t id;
        char s[SOFTBR_VOICE_TEXT_MAX + 1u];
    } text;
    atomic_uchar battery, safety; /* ours, 0xFF: not told */
    atomic_uchar inds[HFP_INDS];
#endif
    /* the synchronous link: written by the event task, read by the audio task */
    atomic_bool audio;
    atomic_uchar codec;
    atomic_bool esco;
    atomic_uint gen;     /* one more for every link that starts: the audio task starts the codec again */
    /* receive thread -> audio task */
    portMUX_TYPE q_mux;
    pkt_t q[RXQ];
    uint32_t q_wr, q_rd;
    atomic_uint q_over;
    TaskHandle_t audio_task;
    voice_audio_t *va;   /* audio task */
    uint8_t *usb_block;
    uint16_t usb_number;
    uint16_t usb_fill;
    uint32_t usb_rate;
    bool usb_gap;
    bool shares;         /* the I2S output is the sink's */
    bool in_sink;        /* ... and runs for us (audio task) */
    i2s_chan_handle_t i2s;
    uint32_t i2s_rate;
    bool i2s_on;
    /* counters */
    atomic_uint pkts_tx, tx_dropped, samples_out, usb_dropped;
    atomic_uint rx_late, codec_us, codec_min_us;
    uint8_t peer[6];
} voice_t;

static voice_t *s_v;

/* What is in use; constant for what is not built in (softbr_features.h), so that its code is dropped */
static inline __attribute__((always_inline)) bool wide_band(const softbr_voice_config_t *c)
{
    return SOFTBR_WITH_MSBC != 0 && c->wide_band;
}

static inline __attribute__((always_inline)) bool is_ag(const softbr_voice_config_t *c)
{
    return SOFTBR_WITH_HANDS_FREE == 0 || (SOFTBR_WITH_GATEWAY != 0 && c->side == SOFTBR_VOICE_AG);
}

static inline __attribute__((always_inline)) bool wants_i2s(const softbr_voice_config_t *c)
{
    return SOFTBR_WITH_I2S != 0 && (c->outputs & SOFTBR_VOICE_OUT_I2S);
}

static inline __attribute__((always_inline)) bool wants_usb(const softbr_voice_config_t *c)
{
    return SOFTBR_WITH_USB_PCM != 0 && (c->outputs & SOFTBR_VOICE_OUT_USB);
}

static portMUX_TYPE s_cb_mux = portMUX_INITIALIZER_UNLOCKED;
static struct {
    softbr_voice_event_cb_t ev;
    void *ev_ctx;
    softbr_voice_mic_cb_t mic;
    void *mic_ctx;
    softbr_voice_speaker_cb_t spk;
    void *spk_ctx;
} s_cb;

/* Next to a sink: its output is ours while the audio is up */
static inline __attribute__((always_inline)) bool with_sink(void)
{
    return SOFTBR_WITH_SINK != 0 && softbr_role == SOFTBR_ROLE_SINK;
}

static void post(softbr_voice_event_t ev, int value, const char *text)
{
    portENTER_CRITICAL(&s_cb_mux);
    const softbr_voice_event_cb_t cb = s_cb.ev;
    void *ctx = s_cb.ev_ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    if (cb) {
        cb(ev, value, text, ctx);
    }
}

/* ==== The voice link's parts (event task) ==== */

static bool op_sdp(void *ctx, uint16_t uuid)
{
    (void)ctx;
    return btc_host_voice_sdp_query(uuid);
}

static bool op_l2cap_open(void *ctx)
{
    (void)ctx;
    return btc_host_voice_rfcomm_open();
}

static bool op_l2cap_send(void *ctx, const uint8_t *p, uint16_t len)
{
    (void)ctx;
    return btc_host_voice_rfcomm_send(p, len);
}

static void op_l2cap_close(void *ctx)
{
    (void)ctx;
    btc_host_voice_rfcomm_close();
}

static void sync_failed(voice_t *v, uint8_t codec, uint8_t status);

/* The audio connection: eSCO with EV3 (mSBC always: transparent data needs the CRC); CVSD on eSCO with SCO HV3 when
 * that fails (LMP tries it next: HFP's D1), or on SCO only (cfg.sco). */
static void open_sync(voice_t *v, uint8_t codec)
{
    v->want_codec = codec;
    const bool msbc = codec == HFP_CODEC_MSBC;
    const uint8_t types = msbc ? BTC_SYNC_EV3 : v->cfg.sco ? BTC_SYNC_HV3 : (BTC_SYNC_EV3 | BTC_SYNC_HV3);
    if (!btc_host_voice_sync_open2(types, msbc ? 3u : 2u)) {
        if (msbc && !btc_host_voice_peer_esco()) {
            sync_failed(v, codec, 0x1Au); /* no eSCO in the peer's features: no mSBC */
            return;
        }
        ESP_LOGW(TAG, "audio: the link could not be asked for (one is up or being set up)");
        (void)hfp_ag_codec_failed(&v->vl.hfp, HFP_CODEC_CVSD); /* nothing is on its way */
    }
}

/* The audio connection failed with this codec. HFP (AG): mSBC needs eSCO; codec negotiation again with CVSD, which
 * goes on eSCO or SCO. CVSD has nothing after it: the call goes on without audio until it is asked for again. */
static void sync_failed(voice_t *v, uint8_t codec, uint8_t status)
{
    ESP_LOGW(TAG, "audio link refused (0x%02X, %s)", status, codec == HFP_CODEC_MSBC ? "mSBC" : "CVSD");
    if (v->link && hfp_ag_codec_failed(&v->vl.hfp, codec)) {
        ESP_LOGI(TAG, "audio: CVSD next");
    }
}

static void op_audio(void *ctx, bool up, uint8_t codec)
{
    voice_t *v = ctx;
    if (up) {
        open_sync(v, codec ? codec : HFP_CODEC_CVSD);
    } else {
        (void)btc_host_voice_sync_close(0x13u);
    }
}

static void op_event(void *ctx, hfp_event_t ev, int value, const char *text)
{
    voice_t *v = ctx;
    switch (ev) {
    case HFP_EV_CONNECTED:
        v->slc = value >= 0;
        btc_host_voice_up(v->slc);
        ESP_LOGI(TAG, "service level connection %s (%s)", v->slc ? "up" : "down",
                 v->vl.profile == HFP_ROLE_HSP_AG || v->vl.profile == HFP_ROLE_HSP_HS ? "HSP" : "HFP");
        post(SOFTBR_VOICE_EVT_CONNECTED, v->slc ? 1 : 0, NULL);
        break;
    case HFP_EV_CODEC:
        ESP_LOGI(TAG, "codec %s", value == HFP_CODEC_MSBC ? "mSBC" : "CVSD");
        post(SOFTBR_VOICE_EVT_CODEC, value, NULL);
        break;
    case HFP_EV_CALL:
        post(SOFTBR_VOICE_EVT_CALL, value, NULL);
        break;
    case HFP_EV_RING:
        post(SOFTBR_VOICE_EVT_RING, value, NULL);
        break;
    case HFP_EV_CLIP:
        post(SOFTBR_VOICE_EVT_CLIP, 0, text);
        break;
    case HFP_EV_DIAL:
        post(SOFTBR_VOICE_EVT_DIAL, 0, text);
        break;
    case HFP_EV_BUTTON:
        post(SOFTBR_VOICE_EVT_BUTTON, 0, NULL);
        break;
    case HFP_EV_SPK_GAIN:
        post(SOFTBR_VOICE_EVT_SPEAKER, value, NULL);
        break;
    case HFP_EV_MIC_GAIN:
        post(SOFTBR_VOICE_EVT_MIC, value, NULL);
        break;
#if SOFTBR_WITH_CALL_OPTIONS
    case HFP_EV_OTHER:
        post(SOFTBR_VOICE_EVT_OTHER_CALL, value, text);
        break;
    case HFP_EV_CHLD:
        post(SOFTBR_VOICE_EVT_CALLS, value, NULL);
        break;
    case HFP_EV_DTMF:
        post(SOFTBR_VOICE_EVT_TONE, value, NULL);
        break;
    case HFP_EV_VR:
        post(SOFTBR_VOICE_EVT_ASSISTANT, value, NULL);
        break;
    case HFP_EV_VR_STATE:
        post(SOFTBR_VOICE_EVT_ASSISTANT_STATE, value, NULL);
        break;
    case HFP_EV_VR_TEXT:
        post(SOFTBR_VOICE_EVT_ASSISTANT_TEXT, value, text);
        break;
    case HFP_EV_BATTERY:
        post(SOFTBR_VOICE_EVT_BATTERY, value, NULL);
        break;
    case HFP_EV_SAFETY:
        post(SOFTBR_VOICE_EVT_SAFETY, value, NULL);
        break;
    case HFP_EV_IND:
        post(SOFTBR_VOICE_EVT_INDICATOR, value, NULL);
        break;
    case HFP_EV_ECHO:
        post(SOFTBR_VOICE_EVT_ECHO, value, NULL);
        break;
    case HFP_EV_VOICE_TAG:
        post(SOFTBR_VOICE_EVT_VOICE_TAG, 0, text);
        break;
    case HFP_EV_NETWORK:
        post(SOFTBR_VOICE_EVT_NETWORK, 0, text);
        break;
#endif
    default:
        break; /* HFP_EV_ANSWER, HANGUP, AUDIO_REQ: done by the profile already, the call's event follows */
    }
}

#if SOFTBR_WITH_CALL_OPTIONS
static void tell_state(voice_t *v, hfp_t *h)
{
    if (hfp_is_ag(h)) {
        for (unsigned i = 0; i < HFP_INDS; i++) {
            (void)hfp_ag_indicator(h, (hfp_ind_t)i, atomic_load(&v->inds[i]));
        }
    } else {
        const uint8_t safety = atomic_load(&v->safety);
        (void)hfp_hf_battery(h, atomic_load(&v->battery));
        if (safety != 0xFFu) {
            (void)hfp_hf_safety(h, safety != 0u);
        }
    }
}

static void op_prepare(void *ctx, hfp_t *h)
{
    voice_t *v = ctx;
    const hfp_options_t o = { .voice_recognition = v->cfg.assistant, .vr_status = v->cfg.assistant_status,
                              .in_band_ring = v->cfg.in_band_ring, .echo_cancelling = v->cfg.echo_cancelling, .network = v->cfg.network,
                              .voice_tags = v->cfg.voice_tags };
    hfp_set_options(h, &o);
    tell_state(v, h);
}

static void text_done(voice_t *v)
{
    portENTER_CRITICAL(&v->todo_mux);
    v->text.used = false;
    portEXIT_CRITICAL(&v->todo_mux);
}

/* What waits, as far as the profile takes it now: a hands-free unit has one command under way and a few queued; a
 * gateway's text wants a whole line. */
static void do_todo(voice_t *v)
{
    hfp_t *h = &v->vl.hfp;
    while (hfp_is_ag(h) || hfp_hf_room(h)) {
        const bool line = !hfp_is_ag(h) || !v->slc || voice_link_room(&v->vl) >= HFP_LINE_MAX + 4u;
        portENTER_CRITICAL(&v->todo_mux);
        const uint8_t t = v->todo[v->todo_rd];
        const bool any = v->todo_n != 0u && (line || t != TODO_TEXT);
        if (any) {
            v->todo_rd = (uint8_t)((v->todo_rd + 1u) % TODO_N);
            v->todo_n--;
        }
        portEXIT_CRITICAL(&v->todo_mux);
        if (!any) {
            return;
        }
        if (t < TODO_CALLS) {
            (void)hfp_hf_dtmf(h, (char)t);
        } else if (t < TODO_ASSISTANT) {
            (void)hfp_chld(h, (hfp_chld_t)(t - TODO_CALLS));
        } else if (t < TODO_STATE) {
            (void)hfp_voice_recognition(h, t != TODO_ASSISTANT);
        } else if (t < TODO_TEXT) {
            (void)hfp_ag_vr_state(h, (uint8_t)(t - TODO_STATE));
        } else if (t == TODO_HOLD) {
            (void)hfp_hold_incoming(h);
        } else if (t == TODO_TAG) {
            (void)hfp_hf_voice_tag(h);
        } else {
            (void)hfp_ag_vr_text(h, v->text.id, v->text.kind, v->text.op, v->text.s);
            text_done(v);
        }
    }
}

static void drop_todo(voice_t *v)
{
    portENTER_CRITICAL(&v->todo_mux);
    for (; v->todo_n != 0u; v->todo_n--) {
        if (v->todo[v->todo_rd] == TODO_TEXT) {
            v->text.used = false;
        }
        v->todo_rd = (uint8_t)((v->todo_rd + 1u) % TODO_N);
    }
    portEXIT_CRITICAL(&v->todo_mux);
}
#else
static inline void do_todo(voice_t *v)
{
    (void)v;
}
static inline void drop_todo(voice_t *v)
{
    (void)v;
}
#endif

/* ==== The host's voice role (event task, but on_sco) ==== */

static void h_link(void *ctx, bool up, bool ours)
{
    voice_t *v = ctx;
    if (up == v->link) {
        return;
    }
    v->link = up;
    v->ours = ours;
    v->slc = false;
    if (up) {
        bt_classic_status_t st;
        bt_classic_get_status(&st);
        memcpy(v->peer, st.peer_addr, 6u);
        ESP_LOGI(TAG, "link up (%s)", ours ? "we paged" : "the peer paged");
        /* the music first, which asks the peer's SDP server too: h_tick goes on when it is ready */
        const bool later = btc_host_voice_next_to_music();
        v->slc_wait = !ours ? SLC_WAIT : later ? MUSIC_WAIT : 0u;
        if (ours && !later) {
            (void)voice_link_connect(&v->vl);
        }
    } else {
        ESP_LOGI(TAG, "link down");
        voice_link_down(&v->vl);
        if (atomic_exchange(&v->audio, false)) {
            post(SOFTBR_VOICE_EVT_AUDIO, 0, NULL);
        }
        drop_todo(v);
    }
    post(SOFTBR_VOICE_EVT_LINK, up ? 1 : 0, NULL);
}

static void h_rfcomm_chan(void *ctx, bool open, bool ours, uint16_t mtu)
{
    voice_t *v = ctx;
    voice_link_on_l2cap(&v->vl, open, ours, mtu);
}

static void h_rfcomm_pdu(void *ctx, const uint8_t *p, uint16_t len)
{
    voice_t *v = ctx;
    voice_link_on_pdu(&v->vl, p, len);
    do_todo(v); /* it may have been the answer the next command waited for */
}

static void h_sdp(void *ctx, uint16_t uuid, const uint8_t *lists, uint16_t len)
{
    voice_t *v = ctx;
    voice_link_on_sdp(&v->vl, uuid, lists, len);
}

static bool h_sync_request(void *ctx, const btc_lmp_sync_t *p)
{
    voice_t *v = ctx;
    /* transparent data is mSBC; we take it only when we offer it */
    if (p->air_mode == 3u && !wide_band(&v->cfg)) {
        return false;
    }
    return p->air_mode == 2u || p->air_mode == 3u;
}

static void h_sync(void *ctx, uint8_t status, const btc_lmp_sync_t *p)
{
    voice_t *v = ctx;
    if (status != 0u) {
        /* LMP tried SCO after eSCO for CVSD already (btc_lmp_sync_open2) */
        sync_failed(v, p && p->air_mode == 3u ? HFP_CODEC_MSBC : HFP_CODEC_CVSD, status);
        return;
    }
    const uint8_t codec = p->air_mode == 3u ? HFP_CODEC_MSBC : HFP_CODEC_CVSD;
    atomic_store(&v->codec, codec);
    atomic_store(&v->esco, p->esco);
    atomic_fetch_add(&v->gen, 1u);
    portENTER_CRITICAL(&v->q_mux);
    v->q_rd = v->q_wr;
    portEXIT_CRITICAL(&v->q_mux);
    atomic_store(&v->audio, true);
    if (v->audio_task) {
        xTaskNotifyGive(v->audio_task);
    }
    ESP_LOGI(TAG, "audio up: %s, %s, T %u W %u", codec == HFP_CODEC_MSBC ? "mSBC" : "CVSD", p->esco ? "eSCO EV3" :
             "SCO HV3", p->t_slots, p->w_slots);
    voice_link_audio_state(&v->vl, true);
    post(SOFTBR_VOICE_EVT_AUDIO, codec, NULL);
}

static void h_sync_removed(void *ctx, uint8_t reason)
{
    voice_t *v = ctx;
    if (!atomic_exchange(&v->audio, false)) {
        return;
    }
    ESP_LOGI(TAG, "audio down (0x%02X)", reason);
    voice_link_audio_state(&v->vl, false);
    post(SOFTBR_VOICE_EVT_AUDIO, 0, NULL);
}

static void h_work(void *ctx)
{
    voice_t *v = ctx;
    const unsigned req = atomic_exchange(&v->req, 0u);
    if (!v->link) {
        drop_todo(v); /* what another task asked for while the link went down */
        return;
    }
    do_todo(v);
    if (!req) {
        return;
    }
    hfp_t *h = &v->vl.hfp;
    char number[HFP_NUMBER_MAX];
    portENTER_CRITICAL(&v->number_mux);
    memcpy(number, v->number, sizeof(number));
    portEXIT_CRITICAL(&v->number_mux);
    if (req & REQ_AUDIO_OFF) {
        (void)hfp_audio_disconnect(h);
        if (!is_ag(&v->cfg) && atomic_load(&v->audio)) { /* (h has no role yet before its channel is up) */
            (void)btc_host_voice_sync_close(0x13u); /* HF/HS: release the link ourselves */
        }
    }
    if (req & REQ_AUDIO_ON) {
        (void)hfp_audio_connect(h);
    }
    if (req & REQ_RING) {
        (void)hfp_ag_incoming(h, number[0] ? number : NULL);
    }
    if (req & REQ_DIAL) {
        (void)hfp_ag_outgoing(h);
    }
    if (req & REQ_ANSWER) {
        if (hfp_is_ag(h)) {
            (void)hfp_ag_answered(h);
        } else if (h->role == HFP_ROLE_HSP_HS) {
            (void)hfp_hs_button(h);
        } else {
            (void)hfp_hf_answer(h);
        }
    }
    if (req & REQ_HANGUP) {
        if (hfp_is_ag(h)) {
            (void)hfp_ag_ended(h);
        } else {
            (void)hfp_hf_hangup(h);
        }
    }
    if (req & REQ_GAINS) {
        (void)hfp_set_speaker(h, atomic_load(&v->gain_spk));
        (void)hfp_set_mic(h, atomic_load(&v->gain_mic));
    }
    if (SOFTBR_WITH_HANDS_FREE != 0 && (req & REQ_NUMBER)) {
        (void)hfp_hf_dial(h, number[0] ? number : NULL);
    }
#if SOFTBR_WITH_CALL_OPTIONS
    if (req & REQ_STATE) {
        tell_state(v, h);
    }
    if (req & REQ_TAG) {
        portENTER_CRITICAL(&v->number_mux);
        memcpy(number, v->tag, sizeof(number));
        portEXIT_CRITICAL(&v->number_mux);
        (void)hfp_ag_voice_tag(h, number);
    }
#endif
}

static void h_tick(void *ctx)
{
    voice_t *v = ctx;
    if (v->link && v->slc_wait > 0u) {
        v->slc_wait--;
        if ((v->slc_wait == 0u || (v->ours && btc_host_voice_music_ready())) && v->vl.state == VOICE_LINK_IDLE) {
            const bool started = voice_link_connect(&v->vl);
            /* next to music its question may be under way on the one channel to the SDP server: again */
            v->slc_wait = !started && btc_host_voice_next_to_music() ? 1u : 0u;
            if (started && !v->ours) {
                ESP_LOGI(TAG, "the peer did not start the service level connection: we do");
            }
        }
    }
    voice_link_tick(&v->vl);
    do_todo(v);
}

/* Receive thread: copy and return. */
static void h_sco(void *ctx, const uint8_t *p, uint8_t len, uint8_t status)
{
    voice_t *v = ctx;
    if (!atomic_load(&v->audio)) {
        return;
    }
    bool woke = false;
    portENTER_CRITICAL(&v->q_mux);
    if (v->q_wr - v->q_rd < RXQ) {
        pkt_t *k = &v->q[v->q_wr % RXQ];
        const uint8_t n = len < VOICE_PKT_BYTES ? len : VOICE_PKT_BYTES;
        memcpy(k->d, p, n);
        memset(&k->d[n], 0, VOICE_PKT_BYTES - n);
        k->status = (n == VOICE_PKT_BYTES) ? status : 2u;
        v->q_wr++;
        woke = true;
    } else {
        atomic_fetch_add(&v->q_over, 1u);
    }
    portEXIT_CRITICAL(&v->q_mux);
    if (woke && v->audio_task) {
        xTaskNotifyGive(v->audio_task);
    }
}

/* ==== Outputs (audio task) ==== */

static void i2s_rate(voice_t *v, uint32_t rate)
{
    if (SOFTBR_WITH_I2S == 0 || !v->i2s) {
        return;
    }
    if (v->i2s_on) {
        (void)i2s_channel_disable(v->i2s);
        v->i2s_on = false;
    }
    if (rate != v->i2s_rate) {
        const i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(rate);
        if (i2s_channel_reconfig_std_clock(v->i2s, &clk) != ESP_OK) {
            return;
        }
        v->i2s_rate = rate;
    }
    v->i2s_on = i2s_channel_enable(v->i2s) == ESP_OK;
}

static void output(voice_t *v, const int16_t *pcm, size_t n, uint32_t rate, bool gap)
{
    if (n == 0u) {
        return;
    }
    atomic_fetch_add(&v->samples_out, (unsigned)n);
    if (v->cfg.outputs & SOFTBR_VOICE_OUT_CB) {
        portENTER_CRITICAL(&s_cb_mux);
        const softbr_voice_speaker_cb_t cb = s_cb.spk;
        void *ctx = s_cb.spk_ctx;
        portEXIT_CRITICAL(&s_cb_mux);
        if (cb) {
            cb(pcm, n, rate, ctx);
        }
    }
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    if (wants_usb(&v->cfg) && v->usb_block) {
        int16_t *const blk = (int16_t *)&v->usb_block[SINK_USBPCM_HEADER];
        if (rate != v->usb_rate || gap) {
            v->usb_fill = 0u; /* a new stream: the part block before it is dropped */
            v->usb_rate = rate;
            v->usb_gap = true;
        }
        for (size_t i = 0; i < n;) {
            const size_t k = n - i < USB_FRAMES - v->usb_fill ? n - i : USB_FRAMES - v->usb_fill;
            memcpy(&blk[v->usb_fill], &pcm[i], k * sizeof(int16_t));
            v->usb_fill = (uint16_t)(v->usb_fill + k);
            i += k;
            if (v->usb_fill == USB_FRAMES) {
                sink_usbpcm_header(v->usb_block, blk, USB_FRAMES, 1u, rate, v->usb_number++,
                                   v->usb_gap ? SINK_USBPCM_FLAG_GAP : 0u);
                if (usb_serial_jtag_write_bytes(v->usb_block, USB_BLOCK, 0) != (int)USB_BLOCK) {
                    atomic_fetch_add(&v->usb_dropped, 1u);
                }
                v->usb_fill = 0u;
                v->usb_gap = false;
            }
        }
    }
#else
    (void)gap;
#endif
    if (SOFTBR_WITH_I2S != 0 && SOFTBR_WITH_SINK != 0 && v->in_sink) {
        softbr_sink_call_write(pcm, n);
    } else if (SOFTBR_WITH_I2S != 0 && v->i2s_on) {
        size_t done = 0;
        (void)i2s_channel_write(v->i2s, pcm, n * sizeof(int16_t), &done, 0);
    }
}

/* Returns the time the encoder took, us. */
static uint32_t send_one(voice_t *v)
{
    int16_t pcm[VOICE_MSBC_SAMPLES];
    uint8_t pkt[VOICE_PKT_BYTES];
    const size_t need = voice_audio_tx_need(v->va);
    if (need) {
        portENTER_CRITICAL(&s_cb_mux);
        const softbr_voice_mic_cb_t cb = s_cb.mic;
        void *ctx = s_cb.mic_ctx;
        portEXIT_CRITICAL(&s_cb_mux);
        if (cb) {
            cb(pcm, need, voice_audio_rate(v->va), ctx);
        } else {
            memset(pcm, 0, need * sizeof(int16_t));
        }
    }
    const int64_t t0 = esp_timer_get_time();
    voice_audio_tx(v->va, need ? pcm : NULL, pkt);
    const uint32_t took = (uint32_t)(esp_timer_get_time() - t0);
    if (btc_host_voice_sco_send(pkt, VOICE_PKT_BYTES)) {
        atomic_fetch_add(&v->pkts_tx, 1u);
    } else {
        atomic_fetch_add(&v->tx_dropped, 1u);
    }
    return took;
}

static void audio_task(void *arg)
{
    voice_t *v = arg;
    unsigned gen = 0u;
    bool gap = true;
    uint32_t least = UINT32_MAX, timed = 0u;
    bool called = false; /* the sink's output is ours */
    static int16_t pcm[VOICE_AUDIO_RX_MAX];
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        int64_t busy_from = esp_timer_get_time();
        if (!atomic_load(&v->audio)) {
            gap = true;
            if (SOFTBR_WITH_SINK != 0 && called) {
                called = false;
                v->in_sink = false;
                (void)softbr_sink_call(0u, false);
            }
            continue;
        }
        const unsigned g = atomic_load(&v->gen);
        if (g != gen) {
            gen = g;
            const uint8_t codec = atomic_load(&v->codec);
            voice_audio_init(v->va, codec == HFP_CODEC_MSBC ? VOICE_AUDIO_MSBC : VOICE_AUDIO_CVSD);
            if (with_sink()) {
                called = true;
                v->in_sink = softbr_sink_call(voice_audio_rate(v->va), v->shares);
            }
            i2s_rate(v, voice_audio_rate(v->va));
            gap = true;
            for (unsigned k = 0; k < PRIME_PKTS; k++) {
                (void)send_one(v);
            }
        }
        for (;;) {
            pkt_t k;
            bool got = false;
            unsigned late = 0u;
            portENTER_CRITICAL(&v->q_mux);
            if (v->q_wr - v->q_rd > BACKLOG_MAX) {
                /* Short of time (the codec, the application, the radio and the host need more than the chip has):
                 * drop all but the newest rather than fall further behind. The controller sends its idle byte for
                 * what is not sent back. */
                late = v->q_wr - v->q_rd - 1u;
                v->q_rd += late;
            }
            if (v->q_rd != v->q_wr) {
                k = v->q[v->q_rd % RXQ];
                v->q_rd++;
                got = true;
            }
            portEXIT_CRITICAL(&v->q_mux);
            if (late) {
                atomic_fetch_add(&v->rx_late, late);
                gap = true;
            }
            if (!got || atomic_load(&v->gen) != gen) {
                break;
            }
            const int64_t t0 = esp_timer_get_time();
            const size_t n = voice_audio_rx(v->va, k.status == 2u ? NULL : k.d, k.status, pcm);
            uint32_t took = (uint32_t)(esp_timer_get_time() - t0);
            output(v, pcm, n, voice_audio_rate(v->va), gap);
            gap = gap && n == 0u;
            took += send_one(v); /* one back for each that came */
            atomic_fetch_add(&v->codec_us, took);
            /* the shortest of 256: the cost of a packet without interruptions */
            least = took < least ? took : least;
            if (++timed == 256u) {
                atomic_store(&v->codec_min_us, least);
                least = UINT32_MAX;
                timed = 0u;
            }
            /* Never the whole chip: a task that keeps up only just would never block, and the tasks below (the
             * host's, the C6's transport to the host, the idle task) would not run. */
            const int64_t now = esp_timer_get_time();
            if (now - busy_from > BUSY_MAX_US) {
                vTaskDelay(1);
                busy_from = esp_timer_get_time();
            }
        }
    }
}

/* ==== Public API ==== */

static esp_err_t outputs_setup(voice_t *v)
{
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    if (wants_usb(&v->cfg)) {
        v->usb_block = calloc(1, USB_BLOCK);
        if (!v->usb_block) {
            return ESP_ERR_NO_MEM;
        }
        if (!usb_serial_jtag_is_driver_installed()) {
            usb_serial_jtag_driver_config_t uc = { .tx_buffer_size = 4096, .rx_buffer_size = 256 };
            const esp_err_t err = usb_serial_jtag_driver_install(&uc);
            if (err != ESP_OK) {
                return err;
            }
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
            usb_serial_jtag_vfs_use_driver(); /* the log goes between the blocks */
#endif
        }
    }
#endif
    if (wants_i2s(&v->cfg) && with_sink() && softbr_sink_shares_i2s(v->cfg.i2s.bclk, v->cfg.i2s.ws, v->cfg.i2s.dout)) {
        v->shares = true;
    } else if (wants_i2s(&v->cfg)) {
        if (v->cfg.i2s.bclk < 0 || v->cfg.i2s.ws < 0 || v->cfg.i2s.dout < 0) {
            return ESP_ERR_INVALID_ARG;
        }
        i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
        cc.auto_clear_after_cb = true;
        esp_err_t err = i2s_new_channel(&cc, &v->i2s, NULL);
        if (err != ESP_OK) {
            v->i2s = NULL;
            return err;
        }
        const i2s_std_config_t sc = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(8000),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
            .gpio_cfg = {
                .mclk = I2S_GPIO_UNUSED,
                .bclk = (gpio_num_t)v->cfg.i2s.bclk,
                .ws = (gpio_num_t)v->cfg.i2s.ws,
                .dout = (gpio_num_t)v->cfg.i2s.dout,
                .din = I2S_GPIO_UNUSED,
            },
        };
        v->i2s_rate = 8000u;
        err = i2s_channel_init_std_mode(v->i2s, &sc);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

/* What an init that fails had made. The audio task has nothing of it in use: there was no audio yet. */
static void voice_free(voice_t *v)
{
    if (v->audio_task) {
        vTaskDelete(v->audio_task);
    }
    if (SOFTBR_WITH_I2S != 0 && v->i2s) {
        (void)i2s_del_channel(v->i2s);
    }
    free(v->usb_block);
    free(v->va);
    free(v);
}

/* The voice side and its place in the host */
static esp_err_t voice_new(const softbr_voice_config_t *cfg, bool music, voice_t **out)
{
    voice_t *v = heap_caps_calloc(1, sizeof(voice_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!v) {
        return ESP_ERR_NO_MEM;
    }
    v->va = heap_caps_calloc(1, sizeof(voice_audio_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!v->va) {
        voice_free(v);
        return ESP_ERR_NO_MEM;
    }
    v->cfg = *cfg;
    v->q_mux = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    v->number_mux = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    atomic_store(&v->gain_spk, 8u);
    atomic_store(&v->gain_mic, 8u);
#if SOFTBR_WITH_CALL_OPTIONS
    v->todo_mux = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    atomic_store(&v->battery, 0xFFu);
    atomic_store(&v->safety, 0xFFu);
    atomic_store(&v->inds[HFP_IND_SERVICE], 1u);
    atomic_store(&v->inds[HFP_IND_SIGNAL], 5u);
    atomic_store(&v->inds[HFP_IND_BATTERY], 5u);
#endif
    esp_err_t err = outputs_setup(v);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "outputs: %s", esp_err_to_name(err));
        voice_free(v);
        return err;
    }

    const voice_link_ops_t lo = {
        .ctx = v,
        .sdp_query = op_sdp,
        .l2cap_open = op_l2cap_open,
        .l2cap_send = op_l2cap_send,
        .l2cap_close = op_l2cap_close,
        .audio = op_audio,
        .event = op_event,
#if SOFTBR_WITH_CALL_OPTIONS
        .prepare = op_prepare,
#endif
    };
    const bool ag = is_ag(cfg);
    voice_link_init(&v->vl, ag ? VOICE_SIDE_AG : VOICE_SIDE_HF, &lo);
    voice_link_set_codecs(&v->vl, (uint8_t)((1u << HFP_CODEC_CVSD) | (wide_band(cfg) ? (1u << HFP_CODEC_MSBC) : 0u)));
    voice_link_set_hsp_only(&v->vl, cfg->hsp_only);
    uint16_t recs = ag ? BTC_VOICE_REC_HSP_AG : BTC_VOICE_REC_HSP_HS;
    if (!cfg->hsp_only) {
        recs |= ag ? BTC_VOICE_REC_HFP_AG : BTC_VOICE_REC_HFP_HF;
        recs |= (ag && cfg->assistant) ? BTC_VOICE_AG_RECOGNITION : 0u;
        recs |= (ag && cfg->assistant && cfg->assistant_status) ? BTC_VOICE_AG_STATUS : 0u;
        recs |= (ag && cfg->in_band_ring) ? BTC_VOICE_AG_RING_TONE : 0u;
        recs |= (ag && cfg->voice_tags) ? BTC_VOICE_AG_TAGS : 0u;
        recs |= cfg->echo_cancelling ? BTC_VOICE_ECHO_CANCELLING : 0u;
        recs |= wide_band(cfg) ? BTC_VOICE_WIDE_BAND : 0u;
    }
    const btc_voice_ops_t ho = {
        .ctx = v,
        .on_link = h_link,
        .on_rfcomm_chan = h_rfcomm_chan,
        .on_rfcomm_pdu = h_rfcomm_pdu,
        .on_sdp_result = h_sdp,
        .sync_request = h_sync_request,
        .on_sync = h_sync,
        .on_sync_removed = h_sync_removed,
        .work = h_work,
        .tick = h_tick,
        .on_sco = h_sco,
    };
    if (xTaskCreate(audio_task, "softbr_voice", SOFTBR_VOICE_STACK, v, AUDIO_PRIO, &v->audio_task) != pdPASS) {
        v->audio_task = NULL;
        voice_free(v);
        return ESP_ERR_NO_MEM;
    }
    err = btc_host_voice_setup(&ho, recs);
    if (err != ESP_OK) {
        if (music) {
            ESP_LOGE(TAG, "calls next to music: before there is a link, and not from a callback");
        }
        voice_free(v);
        return err;
    }
    *out = v;
    return ESP_OK;
}

esp_err_t softbr_voice_init(const softbr_voice_config_t *cfg)
{
    static voice_t *pending; /* alone: made by an init that failed after it; the next one goes on with it */
    static bool host_up;
    /* alone, or next to the source or the sink that runs */
    const bool music = softbr_role == SOFTBR_ROLE_SOURCE || softbr_role == SOFTBR_ROLE_SINK;
    if (s_v || (softbr_role == SOFTBR_ROLE_VOICE && !pending) || (music && !softbr_host_up())) {
        return ESP_ERR_INVALID_STATE;
    }
    const softbr_voice_config_t def = SOFTBR_VOICE_CONFIG_DEFAULT();
    if (!cfg) {
        cfg = &def;
    }
    if ((cfg->side == SOFTBR_VOICE_AG) != is_ag(cfg) ||
        ((cfg->in_band_ring || cfg->assistant || cfg->assistant_status || cfg->echo_cancelling || cfg->network ||
          cfg->voice_tags) &&
         !SOFTBR_WITH_CALL_OPTIONS) ||
        ((cfg->outputs & SOFTBR_VOICE_OUT_I2S) && !SOFTBR_WITH_I2S) ||
        ((cfg->outputs & SOFTBR_VOICE_OUT_USB) && !SOFTBR_WITH_USB_PCM)) {
        ESP_LOGE(TAG, "a side, an output or a call option that is not built in (softbr_features.h)");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (music && is_ag(cfg) != (softbr_role == SOFTBR_ROLE_SOURCE)) {
        ESP_LOGE(TAG, "next to a source: SOFTBR_VOICE_AG; next to a sink: SOFTBR_VOICE_HF");
        return ESP_ERR_INVALID_ARG;
    }
    bool bonds = false;
    esp_err_t err = music ? ESP_OK : softbr_lower_start(cfg->store_bonds, &bonds);
    if (err != ESP_OK) {
        return err;
    }
    voice_t *v = pending;
    if (!v) {
        err = voice_new(cfg, music, &v);
        if (err != ESP_OK) {
            return err;
        }
    }
    const bool ag = is_ag(&v->cfg);
    if (music) {
        s_v = v;
        ESP_LOGI(TAG, "up next to the %s: %s%s", softbr_role == SOFTBR_ROLE_SINK ? "sink" : "source", ag ?
                 "Audio Gateway" : "Hands-Free/Headset", v->cfg.hsp_only ? " (HSP only)" : "");
        return ESP_OK;
    }
    pending = v;
    softbr_role = SOFTBR_ROLE_VOICE;
    if (!host_up) {
        bt_classic_config_t bc = BT_CLASSIC_CONFIG_DEFAULT();
        bc.device_name = v->cfg.device_name ? v->cfg.device_name : "BareTooth voice";
        bc.legacy_pin = v->cfg.legacy_pin ? v->cfg.legacy_pin : "0000";
        if (SOFTBR_WITH_BONDS != 0 && bonds) {
            bc.kv = sbr_store_kv();
        }
        err = bt_classic_init(&bc);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Classic host did not start: %s", esp_err_to_name(err));
            return err;
        }
        host_up = true;
    }
    if (!bt_classic_c6_supported()) {
        ESP_LOGE(TAG, "Soft-BR did not answer the host's ping (port %s)", softbr_port_name());
        return ESP_ERR_NOT_SUPPORTED;
    }
    pending = NULL;
    uint8_t a[6];
    btc_host_voice_local_addr(a);
    ESP_LOGI(TAG, "up: %s%s, port %s, address %02X:%02X:%02X:%02X:%02X:%02X", ag ? "Audio Gateway" :
             "Hands-Free/Headset", v->cfg.hsp_only ? " (HSP only)" : "", softbr_port_name(), a[5], a[4], a[3], a[2], a[1],
             a[0]);
    s_v = v; /* from here the other functions work */
    softbr_role_up = true;
    return ESP_OK;
}

void softbr_voice_set_event_cb(softbr_voice_event_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s_cb_mux);
    s_cb.ev = cb;
    s_cb.ev_ctx = ctx;
    portEXIT_CRITICAL(&s_cb_mux);
}

void softbr_voice_set_mic_cb(softbr_voice_mic_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s_cb_mux);
    s_cb.mic = cb;
    s_cb.mic_ctx = ctx;
    portEXIT_CRITICAL(&s_cb_mux);
}

void softbr_voice_set_speaker_cb(softbr_voice_speaker_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s_cb_mux);
    s_cb.spk = cb;
    s_cb.spk_ctx = ctx;
    portEXIT_CRITICAL(&s_cb_mux);
}

uint32_t softbr_voice_class(void)
{
    const voice_t *v = s_v;
    if (!v) {
        return 0u;
    }
    return v->cfg.class_of_device ? v->cfg.class_of_device : is_ag(&v->cfg) ? 0x5A020Cu : 0x240404u;
}

#if SOFTBR_WITH_INCOMING
esp_err_t softbr_voice_set_scan(bool discoverable, bool connectable)
{
    voice_t *v = s_v;
    if (!v) {
        return ESP_ERR_INVALID_STATE;
    }
#if SOFTBR_WITH_SINK
    if (softbr_role == SOFTBR_ROLE_SINK) {
        return softbr_a2dp_sink_set_scan(discoverable, connectable);
    }
#endif
    if (softbr_role == SOFTBR_ROLE_SOURCE) {
        return bt_classic_set_scan(discoverable, connectable, softbr_voice_class());
    }
    uint32_t cod = v->cfg.class_of_device;
    if (cod == 0u) {
        cod = is_ag(&v->cfg) ? 0x5A020Cu : 0x200404u;
    }
    return bt_classic_set_scan(discoverable, connectable, cod);
}
#endif

esp_err_t softbr_voice_connect_addr(const uint8_t addr[6])
{
    if (!s_v) {
        return ESP_ERR_INVALID_STATE;
    }
    return addr ? bt_classic_connect_addr(addr, 0, 1) : ESP_ERR_INVALID_ARG;
}

esp_err_t softbr_voice_connect_last(void)
{
    return s_v ? bt_classic_connect_bonded() : ESP_ERR_INVALID_STATE;
}

esp_err_t softbr_voice_disconnect(void)
{
    return s_v ? bt_classic_disconnect() : ESP_ERR_INVALID_STATE;
}

esp_err_t softbr_voice_cancel(void)
{
    return s_v ? bt_classic_cancel() : ESP_ERR_INVALID_STATE;
}

static esp_err_t request(unsigned what)
{
    voice_t *v = s_v;
    if (!v) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!btc_host_voice_link_up()) {
        return ESP_ERR_INVALID_STATE;
    }
    atomic_fetch_or(&v->req, what);
    btc_host_voice_wake();
    return ESP_OK;
}

/* With a number, for one of these requests at a time: the last one counts. */
static esp_err_t request_number(unsigned what, const char *number)
{
    voice_t *v = s_v;
    if (!btc_host_voice_link_up()) {
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&v->number_mux);
    size_t n = 0u;
    for (; number && number[n] && n + 1u < sizeof(v->number); n++) {
        v->number[n] = number[n];
    }
    v->number[n] = '\0';
    portEXIT_CRITICAL(&v->number_mux);
    return request(what);
}

esp_err_t softbr_voice_audio(bool on)
{
    return request(on ? REQ_AUDIO_ON : REQ_AUDIO_OFF);
}

#if SOFTBR_WITH_GATEWAY
esp_err_t softbr_voice_ring(const char *number)
{
    voice_t *v = s_v;
    if (!v || !is_ag(&v->cfg)) {
        return ESP_ERR_INVALID_STATE;
    }
    return request_number(REQ_RING, number);
}

esp_err_t softbr_voice_dial(void)
{
    if (!s_v || !is_ag(&s_v->cfg)) {
        return ESP_ERR_INVALID_STATE;
    }
    return request(REQ_DIAL);
}
#endif

esp_err_t softbr_voice_answer(void)
{
    return request(REQ_ANSWER);
}

esp_err_t softbr_voice_hangup(void)
{
    return request(REQ_HANGUP);
}

#if SOFTBR_WITH_HANDS_FREE
esp_err_t softbr_voice_dial_number(const char *number)
{
    voice_t *v = s_v;
    if (!v || is_ag(&v->cfg)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!number) {
        return request_number(REQ_NUMBER, NULL); /* the last one again */
    }
    const size_t n = strlen(number);
    if (n == 0u || n >= sizeof(v->number) || strspn(number, "0123456789*#+ABCDabcd") != n) {
        return ESP_ERR_INVALID_ARG;
    }
    return request_number(REQ_NUMBER, number);
}
#endif

#if SOFTBR_WITH_CALL_OPTIONS
static esp_err_t todo(const uint8_t *what, size_t n)
{
    voice_t *v = s_v;
    if (!v || !btc_host_voice_link_up()) {
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&v->todo_mux);
    const bool fits = n <= TODO_N - v->todo_n;
    for (size_t i = 0; fits && i < n; i++) {
        v->todo[(v->todo_rd + v->todo_n) % TODO_N] = what[i];
        v->todo_n++;
    }
    portEXIT_CRITICAL(&v->todo_mux);
    if (!fits) {
        return ESP_ERR_NO_MEM;
    }
    btc_host_voice_wake();
    return ESP_OK;
}

esp_err_t softbr_voice_calls(softbr_voice_calls_t what)
{
    if ((unsigned)what > SOFTBR_VOICE_CALLS_PRIVATE_OTHER) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t t = (uint8_t)(TODO_CALLS + (unsigned)what);
    return todo(&t, 1u);
}

esp_err_t softbr_voice_tones(const char *tones)
{
    const size_t n = tones ? strlen(tones) : 0u;
    if (n == 0u || n > TODO_N || strspn(tones, "0123456789*#ABCDabcd") != n) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_v && is_ag(&s_v->cfg)) {
        return ESP_ERR_INVALID_STATE;
    }
    return todo((const uint8_t *)tones, n);
}

esp_err_t softbr_voice_assistant(bool on)
{
    if (s_v && is_ag(&s_v->cfg) && !s_v->cfg.assistant) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t t = (uint8_t)(TODO_ASSISTANT + (on ? 1u : 0u));
    return todo(&t, 1u);
}

esp_err_t softbr_voice_hold_ringing(void)
{
    const uint8_t t = TODO_HOLD;
    return todo(&t, 1u);
}

esp_err_t softbr_voice_ask_tag_number(void)
{
    if (s_v && is_ag(&s_v->cfg)) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t t = TODO_TAG;
    return todo(&t, 1u);
}

esp_err_t softbr_voice_tag_number(const char *number)
{
    voice_t *v = s_v;
    if (!v || !is_ag(&v->cfg) || !v->cfg.voice_tags) {
        return ESP_ERR_INVALID_STATE;
    }
    const size_t n = number ? strlen(number) : 0u;
    if (n >= sizeof(v->tag) || (n != 0u && strspn(number, "0123456789*#+ABCDabcd") != n)) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&v->number_mux);
    memset(v->tag, 0, sizeof(v->tag));
    memcpy(v->tag, number ? number : "", n);
    portEXIT_CRITICAL(&v->number_mux);
    return request(REQ_TAG);
}

static bool tells_status(void)
{
    return s_v && is_ag(&s_v->cfg) && s_v->cfg.assistant && s_v->cfg.assistant_status;
}

esp_err_t softbr_voice_assistant_state(unsigned state)
{
    if (!tells_status()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (state > (SOFTBR_VOICE_ASSISTANT_LISTENS | SOFTBR_VOICE_ASSISTANT_SPEAKS | SOFTBR_VOICE_ASSISTANT_THINKS)) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t t = (uint8_t)(TODO_STATE + state);
    return todo(&t, 1u);
}

esp_err_t softbr_voice_assistant_text(uint16_t id, softbr_voice_text_t kind, softbr_voice_text_op_t op, const char *text)
{
    voice_t *v = s_v;
    if (!tells_status()) {
        return ESP_ERR_INVALID_STATE;
    }
    const size_t n = text ? strlen(text) : SIZE_MAX;
    if ((unsigned)kind > SOFTBR_VOICE_TEXT_PROBLEM || op < SOFTBR_VOICE_TEXT_NEW || op > SOFTBR_VOICE_TEXT_APPEND ||
        n > SOFTBR_VOICE_TEXT_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&v->todo_mux);
    const bool mine = !v->text.used;
    v->text.used = true;
    portEXIT_CRITICAL(&v->todo_mux);
    if (!mine) {
        return ESP_ERR_NO_MEM;
    }
    v->text.id   = id;
    v->text.kind = (uint8_t)kind;
    v->text.op   = (uint8_t)op;
    memcpy(v->text.s, text, n);
    v->text.s[n] = '\0';
    const uint8_t t = TODO_TEXT;
    const esp_err_t err = todo(&t, 1u);
    if (err != ESP_OK) {
        text_done(v);
    }
    return err;
}
_Static_assert(SOFTBR_VOICE_TEXT_MAX == HFP_VR_TEXT_MAX && SOFTBR_VOICE_ASSISTANT_LISTENS == HFP_VR_LISTENS &&
                   SOFTBR_VOICE_ASSISTANT_SPEAKS == HFP_VR_SPEAKS && SOFTBR_VOICE_ASSISTANT_THINKS == HFP_VR_THINKS,
               "the API's numbers are the profile's");

esp_err_t softbr_voice_set_safety(bool on)
{
    voice_t *v = s_v;
    if (!v || is_ag(&v->cfg)) {
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store(&v->safety, on ? 1u : 0u);
    (void)request(REQ_STATE); /* no link: with the next one */
    return ESP_OK;
}

esp_err_t softbr_voice_set_battery(uint8_t percent)
{
    voice_t *v = s_v;
    if (!v || is_ag(&v->cfg)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (percent > 100u) {
        return ESP_ERR_INVALID_ARG;
    }
    atomic_store(&v->battery, percent);
    (void)request(REQ_STATE); /* no link: with the next one */
    return ESP_OK;
}

esp_err_t softbr_voice_set_indicator(softbr_voice_indicator_t which, uint8_t level)
{
    static const uint8_t most[HFP_INDS] = { 1u, 5u, 1u, 5u };
    voice_t *v = s_v;
    if (!v || !is_ag(&v->cfg)) {
        return ESP_ERR_INVALID_STATE;
    }
    if ((unsigned)which >= HFP_INDS || level > most[which]) {
        return ESP_ERR_INVALID_ARG;
    }
    atomic_store(&v->inds[which], level);
    (void)request(REQ_STATE);
    return ESP_OK;
}
_Static_assert((int)SOFTBR_VOICE_IND_BATTERY == (int)HFP_IND_BATTERY && (int)SOFTBR_VOICE_IND_ROAMING == (int)HFP_IND_ROAM &&
                   (int)SOFTBR_VOICE_CALLS_JOIN == (int)HFP_CHLD_JOIN &&
                   (int)SOFTBR_VOICE_CALLS_PRIVATE_OTHER == (int)HFP_CHLD_PRIVATE_OTHER,
               "the API's numbers are the profile's");
#endif

esp_err_t softbr_voice_set_gains(uint8_t speaker, uint8_t mic)
{
    voice_t *v = s_v;
    if (!v || speaker > 15u || mic > 15u) {
        return v ? ESP_ERR_INVALID_ARG : ESP_ERR_INVALID_STATE;
    }
    atomic_store(&v->gain_spk, speaker);
    atomic_store(&v->gain_mic, mic);
    return request(REQ_GAINS);
}

void softbr_voice_get_status(softbr_voice_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    voice_t *v = s_v;
    if (!v) {
        return;
    }
    out->link = v->link;
    out->slc = v->slc;
    bt_classic_status_t st;
    bt_classic_get_status(&st);
    out->secure = v->link && st.secure;
    out->audio = atomic_load(&v->audio);
    out->codec = out->audio ? atomic_load(&v->codec) : 0u;
    out->esco = atomic_load(&v->esco);
    out->call = v->vl.hfp.call;
#if SOFTBR_WITH_CALL_OPTIONS
    out->other_call = v->vl.hfp.other;
#endif
    memcpy(out->peer_addr, v->peer, 6u);
    btc_host_voice_local_addr(out->local_addr);
    out->packets_rx = v->va->pkts_rx;
    out->packets_lost = v->va->pkts_lost;
    out->packets_tx = atomic_load(&v->pkts_tx);
    out->tx_dropped = atomic_load(&v->tx_dropped);
    out->frames_concealed = v->va->frames_lost + v->va->frames_bad; /* CVSD: packets */
    out->samples_out = atomic_load(&v->samples_out);
    out->usb_dropped = atomic_load(&v->usb_dropped);
    out->rx_late = atomic_load(&v->rx_late);
    out->codec_us = atomic_load(&v->codec_us);
    out->codec_min_us = atomic_load(&v->codec_min_us);
    out->rx_overflow = atomic_load(&v->q_over);
    br_sco_diag_t d;
    btc_host_voice_sco_diag(&d);
    out->air.instances = d.instances;
    out->air.rx_ok = d.rx_ok;
    out->air.rx_window = d.rx_window;
    out->air.rx_bad = d.rx_bad;
    out->air.rx_none = d.rx_none;
    out->air.tx = d.tx;
    out->air.tx_retx = d.tx_retx;
    out->air.tx_acked = d.tx_acked;
    out->air.missed = d.missed;
    out->air.underruns = d.underruns;
    out->air.overruns = d.overruns;
    out->air.miss_late = d.miss_late;
    out->air.miss_busy = d.miss_busy;
    out->air.miss_refused = d.miss_refused;
    out->air.yielded = d.yielded;
    out->air.lead_us = d.lead_us;
    out->air.acl_first = d.acl_first;
    out->air.acl_second = d.acl_second;
    out->air.acl_heard_first = d.acl_heard_first;
    out->air.acl_heard_second = d.acl_heard_second;
    btc_voice_test_counts_t t;
    btc_host_voice_test_counts(&t);
    out->test.echo_tx = t.echo_tx;
    out->test.echo_rx = t.echo_rx;
    out->test.echo_bytes = t.echo_bytes;
    out->test.hop_maps = t.hop_maps;
    out->test.sco_fallbacks = t.lmp_sco_fallbacks;
    out->test.add_fails = t.lmp_add_fails;
    out->test.acl_second = d.test_acl_second != 0u;
}

#if SOFTBR_WITH_DIAG
esp_err_t softbr_voice_set_test(const softbr_voice_test_t *t)
{
    if (!s_v) {
        return ESP_ERR_INVALID_STATE;
    }
    if (t && (t->echo_bytes > 120u || (t->echo_bytes && !t->echo_in_flight))) {
        return ESP_ERR_INVALID_ARG;
    }
    btc_voice_test_t b = { 0 };
    if (t) {
        b.acl_second = t->acl_second;
        b.echo_bytes = t->echo_bytes;
        b.echo_in_flight = t->echo_in_flight;
        b.hop_flip_s = t->hop_flip_s;
    }
    btc_host_voice_set_test(&b);
    return ESP_OK;
}
#endif

#endif /* SOFTBR_WITH_VOICE */
