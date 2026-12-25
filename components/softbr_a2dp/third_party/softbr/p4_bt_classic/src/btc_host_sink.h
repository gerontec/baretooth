/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Local change (new file): the A2DP sink role of the Classic host's runtime (btc_host.cpp).
 *
 * btc_host_sink_setup before bt_classic_init makes the host a sink (btc_upper's sink role): it then has no PCM ring,
 * no media queue and no stream task, and hands the stream's configuration, the media packets and the AVRCP
 * controller's events to the calls below. Everything else of bt_classic.h works as for a source: connect, start (the
 * sink asks for the stream), stop (suspend), disconnect, volume (the sink's own; a source that follows it is told),
 * bonds, status. bt_classic_write_pcm and bt_classic_write_sbc are a source's: they take nothing.
 *
 * Without the sink (SOFTBR_WITH_SINK 0, CONFIG_SOFTBR_A2DP_SINK=n) btc_host_sink_setup returns ESP_ERR_NOT_SUPPORTED and the
 * protocol layer is a source only.
 */
#pragma once

#include "bt_classic.h"
#include "btc_l2cap_avdtp.h"
#include "softbr_features.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Called by the host's event task, which also runs the link's protocols: copy and return. on_stream(NULL) and
 * on_streaming(false) also come when the link ends, then possibly from the task that ended it (and then twice). Any
 * may be NULL. */
typedef struct {
    void *ctx;
    void (*on_stream)(void *ctx, const btc_stream_cfg_t *cfg);      /* configured, reconfigured, or none (NULL) */
    void (*on_streaming)(void *ctx, bool on);                       /* started, suspended */
    void (*on_media)(void *ctx, const uint8_t *pkt, uint16_t len);  /* a media packet, from its RTP header on */
    void (*on_volume)(void *ctx, uint8_t volume);                   /* the source set our volume, 0..127 */
    void (*on_key)(void *ctx, bt_classic_media_cmd_t key);          /* the source pressed VOL_UP or VOL_DOWN */
    void (*on_avrcp)(void *ctx, bool up);                           /* remote control channel up or down */
    void (*on_avrcp_event)(void *ctx, const btc_avrcp_event_t *ev); /* the source's player (btc_avrcp_event_t) */
#if SOFTBR_WITH_BROWSING
    void (*on_browse)(void *ctx, const btc_browse_event_t *ev);     /* its folders and tracks (btc_host_sink_browse) */
#endif
#if SOFTBR_WITH_COVER_ART
    void (*on_cover)(void *ctx, const btc_cover_event_t *ev);       /* the pictures of its tracks; NULL: not asked for */
#endif
} btc_sink_ops_t;

typedef struct {
    btc_sink_ops_t ops;
    uint8_t        max_bitpool; /* the largest SBC bitpool offered, 53..250 */
    bool           scms_t;      /* offer SCMS-T content protection */
    uint16_t       delay_100us; /* reported to a source that asks, in 1/10 ms (btc_host_sink_set_delay) */
} btc_host_sink_cfg_t;

/* Before bt_classic_init. ESP_ERR_INVALID_STATE once the host runs. */
esp_err_t btc_host_sink_setup(const btc_host_sink_cfg_t *cfg);
bool      btc_host_is_sink(void);

/* A key for the source's player, a held key's release or a mode of the player (BTC_MEDIA_CMD_MODE), and the playing
 * track's title and the rest (on_avrcp_event, BTC_AVRCP_EVT_ATTRIBUTE; the host also asks by itself whenever the track
 * changes). Done by the event task. ESP_ERR_INVALID_STATE: no remote control channel; ESP_ERR_NO_MEM: four wait. */
esp_err_t btc_host_sink_key(bt_classic_media_cmd_t key);
esp_err_t btc_host_sink_get_track(void);
/* Our battery (0..BTC_BATTERY_MAX) for this source and those to come. */
esp_err_t btc_host_sink_battery(unsigned level);
#if SOFTBR_WITH_BROWSING
/* A request to the source's player (btc_browse.h), one at a time: its answer comes to on_browse, always, and there the
 * next request may be made. ESP_ERR_INVALID_STATE: no remote control channel, or one is under way. */
esp_err_t btc_host_sink_browse(const btc_browse_request_t *r);
#endif
#if SOFTBR_WITH_BROWSING && SOFTBR_WITH_COVER_ART
/* The picture of an item (btc_item_t.picture), one at a time: on_cover has the answer, always. ESP_ERR_INVALID_STATE: no
 * remote control channel, no on_cover, or one is under way. */
esp_err_t btc_host_sink_picture(uint32_t picture);
#endif
/* The delay to report from now on: at once when a stream is configured with delay reporting, else with the next. */
esp_err_t btc_host_sink_set_delay(uint16_t delay_100us);

#ifdef __cplusplus
}
#endif
