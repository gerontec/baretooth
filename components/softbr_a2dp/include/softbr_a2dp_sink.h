/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * softbr_a2dp_sink: Bluetooth Classic A2DP audio sink (SBC) on the same chips as softbr_a2dp.h (ESP32-C3, ESP32-S3,
 * ESP32-C6): a phone, a computer or another board streams to this one, which plays it on an I2S DAC, hands it to a
 * callback or sends it to a computer over USB.
 *
 * A speaker on an I2S DAC:
 *
 *   softbr_a2dp_sink_config_t cfg = SOFTBR_A2DP_SINK_CONFIG_DEFAULT();
 *   cfg.device_name = "my speaker";
 *   cfg.outputs     = SOFTBR_A2DP_SINK_OUT_I2S;
 *   cfg.i2s.bclk = 4; cfg.i2s.ws = 5; cfg.i2s.dout = 6;
 *   ESP_ERROR_CHECK(softbr_a2dp_sink_init(&cfg));
 *   softbr_a2dp_sink_set_scan(true, true);      // a phone finds us, pairs and connects
 *   softbr_a2dp_sink_connect_last();            // or page the source used last (it may also come back by itself)
 *
 * The library is a source (softbr_a2dp_init) or a sink (softbr_a2dp_sink_init) for a boot, with one link at a time.
 * Calls on the same link, as a headset has them: softbr_voice_init after softbr_a2dp_sink_init (softbr_voice.h).
 * Devices are remembered in the same list as a source's: softbr_a2dp_bonds, softbr_a2dp_forget,
 * softbr_a2dp_forget_all and softbr_a2dp_diag_text (softbr_a2dp.h) work in both roles.
 *
 * Needs the menuconfig option SOFTBR_A2DP_SINK; "Needs SOFTBR_..." at a function names a further one (README,
 * "Features"). Without it an application that calls the function does not link.
 *
 * Audio path: media packets -> SBC decoder -> jitter buffer (buffer_ms) -> drift correction -> volume -> the PCM
 * callback and the outputs. The output has the clock: the I2S DAC's, else the PCM callback's when it blocks
 * (pcm_cb_paces), else the system timer's. The source's clock differs from it, usually by less than 100 ppm and by up
 * to a few hundred: the buffer is held at its target by taking out or adding single samples (each spread over 64
 * samples, at most max_correction_ppm), so it neither runs dry nor fills up however long the stream lasts.
 *
 * All calls are thread-safe. Callbacks come from the library's own tasks, never from an interrupt: keep them short
 * and do not call functions that block (connect, disconnect, set_scan, start) from them; from the SBC callback connect,
 * disconnect and set_scan return ESP_ERR_INVALID_STATE.
 *
 * CONFIG_SOFTBR_A2DP_SINK=n leaves the sink out of a source-only build: these functions are then not there.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "softbr_a2dp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Outputs, besides the PCM callback (softbr_a2dp_sink_set_pcm_cb): any of them. */
#define SOFTBR_A2DP_SINK_OUT_I2S 0x01u /* an I2S DAC or amplifier: softbr_a2dp_sink_i2s_t */
#define SOFTBR_A2DP_SINK_OUT_USB 0x02u /* the PCM over the board's USB serial port, for a computer to record with
                                        * tools/sink_capture.py (format: src/sink_usbpcm.h). The library installs the
                                        * USB serial driver unless the application has (with a tx buffer of 4 KB or
                                        * more), and the log then goes through it too. Blocks the computer does not
                                        * read in time are dropped (usb_dropped) */

/* The I2S output: 16-bit stereo, Philips format, the chip is the master. */
typedef struct {
    int  bclk;       /* bit clock GPIO */
    int  ws;         /* word select (LRCK) GPIO */
    int  dout;       /* data GPIO */
    int  mclk;       /* master clock GPIO, -1: none (most DACs and amplifiers make their own) */
    int  enable;     /* GPIO of an amplifier's enable input, -1: none. On before I2S starts, off before it stops */
    bool enable_low; /* the enable input is active low */
} softbr_a2dp_sink_i2s_t;

typedef struct {
    const char *device_name;     /* our Classic name, NULL: "softbr-a2dp sink" */
    const char *legacy_pin;      /* PIN for pre-2.1 devices, NULL: "0000" */
    uint32_t    class_of_device; /* 0: 0x240414 (audio; rendering; loudspeaker), with calls 0x240404 (a headset) */
    bool        store_bonds;     /* keep pairing keys in NVS (namespace "softbr_a2dp"), as the source does */

    uint8_t  max_bitpool;        /* the largest SBC bitpool offered, 53..250; 0: 53 */
    bool     scms_t;             /* offer SCMS-T content protection (some sources send only with it) */

    uint16_t buffer_ms;          /* the jitter buffer's target, 40..500 ms; 0: 150. The latency it adds against the
                                  * radio's retransmissions and the bursts packets come in. RAM: 4 bytes for each
                                  * frame of (buffer_ms + 20 ms) at 48 kHz and of two packets (15 SBC frames of 128
                                  * samples each), 47 KB at 150 ms */
    uint16_t max_correction_ppm; /* the drift correction's limit, up to 10000; 0: 1000 */
    uint16_t output_delay_ms;    /* what is still buffered after the PCM callback (the application's own output):
                                  * added to the delay reported to the source */

    uint8_t  volume;             /* at the start, 0..127: a source that follows absolute volume sets it */
    int8_t   volume_cap_db;      /* the level at full volume, 0 (full scale) down to -60 dB: for a small speaker or
                                  * an amplifier that clips */

    uint8_t  outputs;            /* SOFTBR_A2DP_SINK_OUT_*; 0: the PCM callback only */
    softbr_a2dp_sink_i2s_t i2s;  /* with SOFTBR_A2DP_SINK_OUT_I2S */
    bool     pcm_cb_paces;       /* without I2S: the PCM callback blocks until its output has room, as a blocking
                                  * write to the application's own I2S channel does. It is then the output's clock;
                                  * otherwise the system timer is, and the callback must return in time */
} softbr_a2dp_sink_config_t;

#define SOFTBR_A2DP_SINK_CONFIG_DEFAULT() {                                                                    \
    .device_name        = "softbr-a2dp sink",                                                                  \
    .legacy_pin         = "0000",                                                                              \
    .class_of_device    = 0,                                                                                   \
    .store_bonds        = true,                                                                                \
    .max_bitpool        = 53,                                                                                  \
    .scms_t             = false,                                                                               \
    .buffer_ms          = 150,                                                                                 \
    .max_correction_ppm = 1000,                                                                                \
    .output_delay_ms    = 0,                                                                                   \
    .volume             = 100,                                                                                 \
    .volume_cap_db      = 0,                                                                                   \
    .outputs            = 0,                                                                                   \
    .i2s                = { .bclk = -1, .ws = -1, .dout = -1, .mclk = -1, .enable = -1, .enable_low = false }, \
    .pcm_cb_paces       = false,                                                                               \
}

typedef enum {
    SOFTBR_A2DP_SINK_IDLE = 0,    /* no link, not connectable */
    SOFTBR_A2DP_SINK_WAITING,     /* no link, connectable: a source may open one (softbr_a2dp_sink_set_scan) */
    SOFTBR_A2DP_SINK_CONNECTING,  /* paging a source (softbr_a2dp_sink_connect_*), or a source's link coming up */
    SOFTBR_A2DP_SINK_PAIRING,
    SOFTBR_A2DP_SINK_CONFIGURING, /* SDP, AVDTP */
    SOFTBR_A2DP_SINK_CONNECTED,   /* the stream is configured and open, not playing */
    SOFTBR_A2DP_SINK_STREAMING,
} softbr_a2dp_sink_state_t;

/* The stream as configured with the source. */
typedef struct {
    uint32_t sample_rate;     /* 16000, 32000, 44100 or 48000; 0: no stream configured */
    uint8_t  channels;        /* of the source: 1 or 2 (the output is stereo always, mono copied to both) */
    uint8_t  channel_mode;    /* 0 mono, 1 dual channel, 2 stereo, 3 joint stereo */
    uint8_t  blocks;          /* 4, 8, 12, 16 */
    uint8_t  subbands;        /* 4, 8 */
    uint8_t  bitpool_min, bitpool_max;
    bool     scms_t;
    bool     delay_reporting; /* the source takes our delay reports */
} softbr_a2dp_sink_stream_t;

typedef struct {
    softbr_a2dp_sink_state_t  state;
    bool                      discoverable, connectable; /* softbr_a2dp_sink_set_scan */
    bool                      bonded;
    bool                      encrypted;
    bool                      secure;         /* encrypted with AES-CCM (Secure Connections) */
    bool                      avrcp;          /* remote control channel up */
    softbr_a2dp_sink_stream_t stream;
    uint8_t                   volume;         /* 0..127 */
    uint8_t                   peer_addr[6];   /* little-endian, as in softbr_a2dp.h */
    char                      peer_name[64];
    /* Since the stream was configured: */
    uint32_t                  packets;        /* media packets received */
    uint32_t                  packets_lost;   /* missing by their sequence numbers */
    uint32_t                  frames;         /* SBC frames decoded */
    uint32_t                  frames_bad;     /* frames that did not decode: silence of their length */
    uint32_t                  concealed;      /* samples of silence in place of lost packets and bad frames */
    uint32_t                  underruns;      /* times the jitter buffer ran dry while playing */
    uint32_t                  overruns;       /* times it had no room (the source sent far ahead): the oldest went */
    uint32_t                  drift_removed;  /* samples taken out and added for the clocks' difference */
    uint32_t                  drift_inserted;
    int16_t                   drift_ppm;      /* the correction now, > 0 when the source's clock is faster */
    uint32_t                  usb_dropped;    /* blocks the USB port did not take (SOFTBR_A2DP_SINK_OUT_USB) */
    uint16_t                  buffer_ms;      /* the jitter buffer's average fill now */
    uint16_t                  delay_ms;       /* as reported to the source: the buffer's target, the I2S buffers and
                                               * output_delay_ms */
    uint8_t                   last_disconnect_reason;
} softbr_a2dp_sink_status_t;

/* What the source's player says (AVRCP); strings are UTF-8, cut to fit at a character. */
typedef struct {
    char     title[128];
    char     artist[128];
    char     album[128];
    char     genre[32];
    uint32_t track_number, tracks;
    uint32_t duration_ms;
    uint32_t position_ms;  /* 0xFFFFFFFF: unknown */
    uint8_t  play_status;  /* 0 stopped, 1 playing, 2 paused, 3 seeking forward, 4 back, 0xFF error */
    uint8_t  mode[4];      /* the value of mode n (softbr_a2dp_mode_t) in [n - 1]; 0: the source did not tell it */
} softbr_a2dp_sink_track_t;

typedef enum {
    /* arg = softbr_a2dp_sink_state_t. CONNECTED: a source is connected, or it paused (after STREAMING); STREAMING: it
     * plays; WAITING or IDLE: the link ended (last_disconnect_reason in the status). */
    SOFTBR_A2DP_SINK_EVT_STATE = 0,
    SOFTBR_A2DP_SINK_EVT_STREAM,      /* the stream was configured or reconfigured: softbr_a2dp_sink_get_status */
    SOFTBR_A2DP_SINK_EVT_VOLUME,      /* the source changed our volume (its slider, its volume keys): arg = 0..127 */
    SOFTBR_A2DP_SINK_EVT_PLAY_STATUS, /* arg = play_status as in softbr_a2dp_sink_track_t */
    SOFTBR_A2DP_SINK_EVT_TRACK,       /* another track, or its title and the rest came: softbr_a2dp_sink_get_track */
    SOFTBR_A2DP_SINK_EVT_POSITION,    /* arg = position in ms, about once a second while playing */
    SOFTBR_A2DP_SINK_EVT_PLAYER_MODE, /* the source's player has a mode, or changed it: arg = mode << 8 | value */
    SOFTBR_A2DP_SINK_EVT_BATTERY,     /* the source told its battery: arg = softbr_a2dp_battery_t */
} softbr_a2dp_sink_event_t;

typedef void (*softbr_a2dp_sink_event_cb_t)(softbr_a2dp_sink_event_t event, uint32_t arg, void *ctx);

/* The decoded audio as it goes to the outputs: 16-bit stereo, interleaved, `frames` sample frames (256) at
 * `sample_rate`, after the jitter buffer, the drift correction and the volume. While a stream plays, and after it
 * paused until what the buffer held has played out; silence while the buffer fills at the start and after it ran
 * dry. */
#define SOFTBR_A2DP_SINK_BLOCK 256u
typedef void (*softbr_a2dp_sink_pcm_cb_t)(const int16_t *pcm, size_t frames, uint32_t sample_rate, void *ctx);

/* The SBC frames as received, for a caller with its own decoder or storage: each whole frame and the RTP timestamp of
 * its first sample (in samples at the stream's rate). With this callback set, before the stream starts, the library
 * does not decode: no PCM and no output. Called from the host's task, which also runs the link: copy and return. */
typedef void (*softbr_a2dp_sink_sbc_cb_t)(const uint8_t *frame, size_t len, uint32_t rtp_timestamp, void *ctx);

/* Starts the radio, Soft-BR and the host as a sink (NVS as for softbr_a2dp_init). Neither discoverable nor connectable
 * until softbr_a2dp_sink_set_scan. After a failure it can be called again; it then goes on where it failed, with the
 * configuration of the first call once the jitter buffer and the outputs were made.
 * ESP_ERR_INVALID_STATE: the sink runs already, or the library is a source or a voice device this boot. ESP_ERR_NOT_SUPPORTED: this
 * chip's Soft-BR radio port does not work yet. */
esp_err_t softbr_a2dp_sink_init(const softbr_a2dp_sink_config_t *cfg);

void softbr_a2dp_sink_set_event_cb(softbr_a2dp_sink_event_cb_t cb, void *ctx);
void softbr_a2dp_sink_set_pcm_cb(softbr_a2dp_sink_pcm_cb_t cb, void *ctx);
void softbr_a2dp_sink_set_sbc_cb(softbr_a2dp_sink_sbc_cb_t cb, void *ctx);

/* Discoverable: a phone's search finds us (inquiry scan). Connectable: a source may open the link (page scan); a phone
 * that paired with us does so by itself when it wants to play. Both stay set over links, and wait while one is up or
 * being made (a connect in progress makes this call wait).
 * A new device can pair only on a link it opens while we are discoverable. Pairing asks nobody (no display, no keys),
 * so a product turns discoverable on for a while on a button press and then calls set_scan(false, true): known devices
 * still connect, strangers get no further than the service records.
 * Run on the ESP32-C6 and C3 between our own boards; the S3 shares the C3's port and has not been run as the peripheral
 * (docs/peripheral-role.md). Needs SOFTBR_INCOMING. */
esp_err_t softbr_a2dp_sink_set_scan(bool discoverable, bool connectable);

/* Page a source and open its stream; blocks until the stream is open or the attempt failed (up to about 30 s). Closes
 * a link that we opened first, never one a source opened to us: ESP_ERR_INVALID_STATE then, also when a source
 * connects to us during the attempt (between pages, 5.2 s apart while connectable); that link stays. Other return
 * values as for softbr_a2dp_connect_addr. */
esp_err_t softbr_a2dp_sink_connect_addr(const uint8_t addr[6]);
/* The source used last (ESP_ERR_NOT_FOUND if none is remembered). */
esp_err_t softbr_a2dp_sink_connect_last(void);
esp_err_t softbr_a2dp_sink_disconnect(void);
/* From another task: ends a connect that runs right now; it returns ESP_ERR_NOT_FINISHED (softbr_a2dp_cancel). */
esp_err_t softbr_a2dp_sink_cancel(void);

/* A key for the source's player (AVRCP PASS THROUGH): pressed and released; FAST_FORWARD and REWIND stay pressed until
 * this is called again with SOFTBR_A2DP_KEY_RELEASED added. At most four wait to go out. ESP_ERR_INVALID_STATE: no
 * remote control channel; ESP_ERR_NO_MEM: four wait already. Needs SOFTBR_AVRCP. */
esp_err_t softbr_a2dp_sink_key(softbr_a2dp_key_t key);

/* Asks the source's player for another repeat, shuffle or the like (values: softbr_a2dp_mode_t). It may refuse; when it
 * has changed, SOFTBR_A2DP_SINK_EVT_PLAYER_MODE comes. Return values as for softbr_a2dp_sink_key. Needs
 * SOFTBR_TRACK_INFO. */
esp_err_t softbr_a2dp_sink_set_player_mode(softbr_a2dp_mode_t mode, uint8_t value);

/* The battery of this board, told to the source now and to those that connect later. Needs SOFTBR_TRACK_INFO. */
esp_err_t softbr_a2dp_sink_set_battery(softbr_a2dp_battery_t level);

/* Our volume, 0..127: scales the PCM (40 dB over the range, silence at 0, on top of volume_cap_db) and is told to a
 * source that follows it (absolute volume). */
esp_err_t softbr_a2dp_sink_set_volume(uint8_t volume);
uint8_t   softbr_a2dp_sink_get_volume(void);

/* output_delay_ms while running: the delay the source is told (for lip sync) changes with it. */
esp_err_t softbr_a2dp_sink_set_output_delay(uint16_t delay_ms);

/* Start or pause the stream from this side (AVDTP START and SUSPEND); usually the source does it with its player. */
esp_err_t softbr_a2dp_sink_start(void);
esp_err_t softbr_a2dp_sink_suspend(void);

/* Title, artist and the like, as far as the source tells them. Needs SOFTBR_TRACK_INFO. */
esp_err_t softbr_a2dp_sink_get_track(softbr_a2dp_sink_track_t *out);
void      softbr_a2dp_sink_get_status(softbr_a2dp_sink_status_t *out);

/* ---- The source's folders and tracks (AVRCP browsing) ----
 * Open the player, list the folder it starts in, enter one, list that, play a track; or search, and list what was
 * found. One request at a time; its answer
 * comes to the callback, where the next one may be made. Not every phone lets others browse, and some do so for a few
 * of their music apps only. Needs SOFTBR_BROWSING, which is off unless asked for. */
typedef enum {
    SOFTBR_A2DP_BROWSE_OPENED = 1, /* the answer to _open; value: items in the folder the player is in */
    SOFTBR_A2DP_BROWSE_ITEM,       /* one item of a list; value: its place in the folder, from 0 */
    SOFTBR_A2DP_BROWSE_LISTED,     /* the end of the list; value: how many came */
    SOFTBR_A2DP_BROWSE_MOVED,      /* the answer to _enter and _leave; value: items in the folder */
    SOFTBR_A2DP_BROWSE_PLAYS,      /* the answer to _play */
    SOFTBR_A2DP_BROWSE_CHANGED,    /* by itself: the library (value 0: open it again) or the list that plays (1) is
                                    * another one, and the numbers of items may have changed */
    SOFTBR_A2DP_BROWSE_FOUND,      /* the answer to _search; value: how many there are to list */
    SOFTBR_A2DP_BROWSE_ADDED,      /* the answer to _add */
} softbr_a2dp_browse_event_id_t;
typedef struct {
    softbr_a2dp_browse_event_id_t id;
    esp_err_t err;      /* ESP_OK; ESP_ERR_NOT_SUPPORTED: nothing here can be browsed, the player cannot do this, or
                         * the link went;
                         * ESP_ERR_TIMEOUT: no answer; ESP_ERR_NOT_FOUND: no such item; ESP_ERR_INVALID_VERSION: the
                         * library has changed, open it again; ESP_ERR_INVALID_STATE: what the search found counts no
                         * longer, search again; ESP_ERR_NO_MEM: the list that plays is full; ESP_FAIL: any other */
    uint8_t   status;   /* AVRCP's error code behind it (4: none), for logs */
    uint32_t  value;
    const softbr_a2dp_item_t *item; /* _ITEM; valid during the call, texts of up to 127 bytes */
} softbr_a2dp_browse_event_t;
/* Called from the host's task, which also runs the link: copy and return. */
typedef void (*softbr_a2dp_sink_browse_cb_t)(const softbr_a2dp_browse_event_t *event, void *ctx);
void softbr_a2dp_sink_set_browse_cb(softbr_a2dp_sink_browse_cb_t cb, void *ctx);

/* Where the items of a request are */
typedef enum {
    SOFTBR_A2DP_IN_FOLDER = 0,
    SOFTBR_A2DP_IN_PLAYING, /* the list that plays */
    SOFTBR_A2DP_IN_RESULTS, /* what the last search has found; it counts until the player goes to another folder */
} softbr_a2dp_browse_in_t;

/* ESP_ERR_INVALID_STATE: no remote control channel, or the answer to the last request has not come yet. */
esp_err_t softbr_a2dp_sink_browse_open(void);
/* `count` items from number `first` on; fewer when the list ends before. */
esp_err_t softbr_a2dp_sink_browse_list(softbr_a2dp_browse_in_t in, uint32_t first, uint32_t count);
esp_err_t softbr_a2dp_sink_browse_enter(uint64_t folder); /* one of the folder's own */
esp_err_t softbr_a2dp_sink_browse_leave(void);            /* to the folder above */
esp_err_t softbr_a2dp_sink_browse_play(softbr_a2dp_browse_in_t in, uint64_t uid);
/* In the folder and all below it; UTF-8, 1 to 127 bytes. How it matches is the player's own way. */
esp_err_t softbr_a2dp_sink_browse_search(const char *text);
/* Puts an item into the list that plays; where, the player says. */
esp_err_t softbr_a2dp_sink_browse_add(softbr_a2dp_browse_in_t in, uint64_t uid);
/* The picture of an item of a list, by the number in its `picture`: it comes to the callback of softbr_a2dp_sink_set_cover_cb,
 * with that number in the event. One at a time, and between those of the tracks: never two at once.
 * ESP_ERR_INVALID_STATE: no remote control channel, no such callback, or the last one has not ended yet (_END, _NONE).
 * Needs SOFTBR_COVER_ART as well. */
esp_err_t softbr_a2dp_sink_browse_picture(uint32_t picture);

/* ---- The pictures of the source's tracks (AVRCP cover art) ----
 * For every track that has one the source is asked for its thumbnail, a JPEG of 200 x 200 pixels, which comes in pieces
 * of up to about 650 bytes: _BEGIN, _DATA until all of it is there, _END. A track without one: _NONE. Not every phone
 * has pictures for others, and some of those only for a few of their music apps. Never more than `total` bytes come, or
 * than 256 KB when the source does not say. Needs SOFTBR_COVER_ART, which is off unless asked for. */
typedef enum {
    SOFTBR_A2DP_COVER_BEGIN = 1, /* total: its length, 0 when the source does not say */
    SOFTBR_A2DP_COVER_DATA,      /* data, len: the next piece */
    SOFTBR_A2DP_COVER_END,       /* err ESP_OK: that was all of it; any other: what came is of no use */
    SOFTBR_A2DP_COVER_NONE,      /* the track that plays has no picture, or the source did not give it (err); an item's:
                                  * always the latter */
} softbr_a2dp_cover_event_id_t;
typedef struct {
    softbr_a2dp_cover_event_id_t id;
    esp_err_t      err;    /* ESP_OK; ESP_ERR_INVALID_STATE: another track plays, its picture follows if it has one;
                            * ESP_ERR_NOT_FINISHED: the link or the channel went; ESP_FAIL: any other */
    uint8_t        status; /* what is behind it, for logs: an OBEX response of 0xC0 and up, or below 16 our own number */
    uint32_t       total;
    const uint8_t *data;   /* valid during the call */
    size_t         len;
    uint32_t       picture; /* 0: of the track that plays; else of the item that softbr_a2dp_sink_browse_picture asked for */
} softbr_a2dp_cover_event_t;
/* Called from the host's task, which also runs the link: copy and return. */
typedef void (*softbr_a2dp_sink_cover_cb_t)(const softbr_a2dp_cover_event_t *event, void *ctx);
/* Before softbr_a2dp_sink_init, else ESP_ERR_INVALID_STATE: a sink that had no callback then does not ask for pictures.
 * Later calls may give it another one, or NULL. */
esp_err_t softbr_a2dp_sink_set_cover_cb(softbr_a2dp_sink_cover_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif
