/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Bluetooth Classic Audio Source (A2DP SBC + AVRCP) for ESP32-P4 + ESP32-C6 (Soft-BR).
 *
 * Drives the Soft-BR 1 Msps GFSK baseband engine (`br_ll`) on ESP32-C6 over ESP-Hosted HCI H4,
 * running LMP (Link Key auth, SSP P-192 ECDH Just Works, Legacy PIN, E0 encryption, AFH),
 * L2CAP, SDP, AVDTP 1.3 Source (SBC stereo/joint-stereo), and AVRCP on ESP32-P4.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include "esp_err.h"
#else
typedef int esp_err_t;
#ifndef ESP_OK
#define ESP_OK                  0
#define ESP_FAIL                (-1)
#define ESP_ERR_INVALID_ARG     0x102
#define ESP_ERR_INVALID_STATE   0x103
#define ESP_ERR_NO_MEM          0x101
#define ESP_ERR_NOT_FOUND       0x105
#define ESP_ERR_NOT_SUPPORTED   0x106
#define ESP_ERR_TIMEOUT         0x107
#define ESP_ERR_NOT_ALLOWED     0x10D
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Optional persistent key-value callbacks for Classic Link Key bond storage.
 * NOTE (ESP32-P4 PSRAM stack safety): these callbacks may be invoked from PSRAM-stacked
 * worker threads, so implementations MUST read/write a RAM cache and flush NVS on an
 * internal-SRAM task (never call `nvs_*` directly inside these callbacks). */
typedef struct {
    int (*get)(void *ctx, const char *key, uint8_t *buf, size_t buf_size, size_t *out_len);
    int (*set)(void *ctx, const char *key, const uint8_t *val, size_t len);
    int (*erase)(void *ctx, const char *key);
    void *ctx;
} bt_classic_kv_t;

typedef struct {
    const char *device_name;    /* Local Classic friendly name (UTF-8), NULL -> "Tab5 Classic" */
    const char *legacy_pin;     /* Fallback PIN for BT 2.0 devices without SSP, NULL -> "0000" */
    uint8_t sbc_bitpool;        /* Preferred SBC bitpool (18..53), 0 -> 35 (~229 kbps @ 44.1 kHz JS) */
    bool prefer_44k1;           /* Prefer 44.1 kHz over 48 kHz when Sink supports both */
    bt_classic_kv_t kv;         /* Optional bond storage callbacks (all-NULL = RAM-only) */
} bt_classic_config_t;

#define BT_CLASSIC_CONFIG_DEFAULT() { \
    .device_name = "Tab5 Classic",    \
    .legacy_pin  = "0000",            \
    .sbc_bitpool = 35,                \
    .prefer_44k1 = true,              \
    .kv          = { NULL, NULL, NULL, NULL }, \
}

typedef enum {
    BT_CLASSIC_IDLE = 0,
    BT_CLASSIC_SCANNING,
    BT_CLASSIC_CONNECTING,
    BT_CLASSIC_PAIRING,
    BT_CLASSIC_CONFIGURING,
    BT_CLASSIC_READY,       /* AVDTP OPEN + Media L2CAP channel ready */
    BT_CLASSIC_STREAMING,   /* AVDTP START active, RTP+SBC packets flowing */
} bt_classic_link_state_t;

typedef enum {
    BTC_PHASE_NONE = 0,
    BTC_PHASE_INQUIRY,
    BTC_PHASE_NAME_RESOLVE,
    BTC_PHASE_PAGING,
    BTC_PHASE_LMP_SETUP,
    BTC_PHASE_AUTH_PAIRING,
    BTC_PHASE_ENCRYPTING,
    BTC_PHASE_SDP,
    BTC_PHASE_AVDTP_CFG,
    BTC_PHASE_AVDTP_OPEN,
    BTC_PHASE_STREAMING,
} bt_classic_stream_phase_t;

typedef struct {
    uint8_t addr[6];            /* Little-endian BD_ADDR (addr[5] = NAP MSB, addr[0] = LAP LSB) */
    uint32_t class_of_device;   /* 24-bit CoD from Inquiry FHS */
    uint16_t clock_offset;      /* 15-bit clock offset from Inquiry FHS */
    uint8_t page_scan_rep;      /* SR mode (R0=0, R1=1, R2=2) */
    int8_t rssi;                /* RSSI in dBm */
    bool is_audio_sink;         /* True if CoD Major=Audio/Video (0x04) or Rendering bit (0x040000), or (local change)
                                 * its extended inquiry response lists the A2DP sink */
    bool name_full;             /* local change: name is the device's own and whole, no need to ask for it */
    uint8_t services;           /* local change: BTC_EIR_SVC_* its extended inquiry response lists (btc_eir.h) */
    char name[64];              /* Remote friendly name (UTF-8) or formatted CoD/BD_ADDR fallback */
} bt_classic_device_t;

typedef struct {
    bt_classic_link_state_t state;
    bt_classic_stream_phase_t phase;
    bool c6_soft_br_ready;      /* True if C6 answered BR_VS_PING ('BRC6' v1.5.0+) */
    bool bonded;
    bool encrypted;
    bool secure; /* local change: with Secure Connections (AES-CCM) */
    bool avrcp_connected;
    uint32_t sample_rate;       /* Negotiated A2DP SBC sample rate (44100 or 48000) */
    uint8_t sbc_bitpool;        /* Negotiated SBC bitpool */
    uint16_t sbc_frame_bytes;   /* Encoded bytes per 128-sample SBC frame */
    uint8_t peer_addr[6];
    char peer_name[64];
    char bond_name[64];         /* Name of the saved (paired) device; empty when there is none */
    uint32_t tx_frames;         /* Total RTP+SBC media packets transmitted */
    uint32_t tx_drops;          /* Media packets dropped due to RF backpressure */
    uint8_t last_disconnect_reason;
} bt_classic_status_t;

typedef enum {
    BTC_MEDIA_CMD_NONE = 0,
    BTC_MEDIA_CMD_PLAY,
    BTC_MEDIA_CMD_PAUSE,
    BTC_MEDIA_CMD_STOP,
    BTC_MEDIA_CMD_NEXT,
    BTC_MEDIA_CMD_PREV,
    BTC_MEDIA_CMD_VOL_UP,
    BTC_MEDIA_CMD_VOL_DOWN,
    /* Local change. The first two are held keys: each comes again with BTC_MEDIA_CMD_RELEASED. */
    BTC_MEDIA_CMD_FAST_FORWARD,
    BTC_MEDIA_CMD_REWIND,
    BTC_MEDIA_CMD_MUTE,
    BTC_MEDIA_CMD_RELEASED = 0x80, /* with one of the held keys */
} bt_classic_media_cmd_t;
/* Local change: the other requests of a remote control, through the same queue: a mode of the player (1 equalizer,
 * 2 repeat, 3 shuffle, 4 scan) to a value (below 8), and the state of the remote's battery (0 to 4). */
#define BTC_MEDIA_CMD_MODE(mode, value) ((bt_classic_media_cmd_t)(0x40u | (((mode) - 1u) << 3) | (value)))
#define BTC_MEDIA_CMD_BATTERY(level)    ((bt_classic_media_cmd_t)(0x60u | (level)))
#define BTC_MEDIA_CMD_IS_MODE(cmd)      (((unsigned)(cmd) & 0xE0u) == 0x40u)
#define BTC_MEDIA_CMD_IS_BATTERY(cmd)   (((unsigned)(cmd) & 0xE0u) == 0x60u)

esp_err_t bt_classic_init(const bt_classic_config_t *cfg);

/* Probes/returns whether the ESP32-C6 coprocessor runs Soft-BR firmware (>= 1.5.0). */
bool bt_classic_c6_supported(void);

/* Runs GIAC Inquiry for `duration_ms` (e.g. 5120..7680 ms).
 * If `resolve_names` is true, briefly pages discovered Audio Sink devices to fetch `LMP_name_req`.
 * Returns number of discovered devices written to `out[0..max_out-1]`, or < 0 on error. */
int bt_classic_scan(bt_classic_device_t *out, int max_out, uint32_t duration_ms, bool resolve_names);

/* Connects to a user-selected Classic speaker/headphones from `bt_classic_scan()`; returns when the audio channel
 * is open or the attempt has failed (up to about 30 s). ESP_ERR_TIMEOUT: no answer to the page, or the setup did
 * not finish in its 12 s. ESP_ERR_NOT_ALLOWED: the device answered and refused the audio channel - headphones do
 * that while another phone or computer holds them. ESP_FAIL: pairing or authentication failed, or the link was
 * lost. ESP_ERR_NOT_SUPPORTED: the C6 firmware has no Soft-BR. ESP_ERR_INVALID_STATE (local change): a device has
 * connected to us (we are its peripheral) before or during the attempt: that link is kept and the attempt ends (when
 * connectable, the pages are 5.2 s apart for that). After a failure bt_classic_lmp_trace_text and
 * bt_classic_l2cap_trace_text show how far the setup got. */
esp_err_t bt_classic_connect_device(const bt_classic_device_t *dev);
esp_err_t bt_classic_connect_addr(const uint8_t addr[6], uint16_t clock_offset, uint8_t page_scan_rep);

/* Local change: what a device has to prove (BTC_LEVEL_*, btc_lmp_set_level), for links that begin from now on; a bond that
 * does not is as none for them. May be called before bt_classic_init. Needs SOFTBR_WITH_PAIRING_CONFIRM or _OOB, and
 * BTC_LEVEL_SECURE SOFTBR_WITH_SECURE_CONNECTIONS too: ESP_ERR_NOT_SUPPORTED. */
esp_err_t bt_classic_set_level(uint8_t level);

/* Local change: the user's say in a pairing (btc_lmp_set_confirm, whose values these are). cb runs on the event task. May
 * be set before bt_classic_init. Needs SOFTBR_WITH_PAIRING_CONFIRM. */
typedef struct {
    uint8_t  what;   /* BTC_PAIR_* */
    uint32_t id;     /* of the question; BTC_PAIR_DONE has that of the question it ends */
    uint8_t  addr[6];
    uint32_t number; /* 0..999999 */
    bool     ok;     /* of BTC_PAIR_DONE */
} bt_classic_pairing_t;
typedef void (*bt_classic_pairing_cb_t)(void *ctx, const bt_classic_pairing_t *question);
void bt_classic_set_pairing(uint8_t confirm, bt_classic_pairing_cb_t cb, void *ctx);
/* The answer, from any task, the callback included. ESP_ERR_INVALID_STATE: that question is over. */
esp_err_t bt_classic_answer_pairing(uint32_t id, bool yes);
/* A key pressed for BTC_PAIR_TYPE (btc_lmp_pair_key), from any task. ESP_ERR_INVALID_ARG: no key of ours; _NO_MEM: 16 wait. */
esp_err_t bt_classic_pairing_key(uint32_t id, char key);
/* Local change, pairing with data passed another way (btc_oob.h): softbr_a2dp_oob_create and _accept; block NULL: forget. */
esp_err_t bt_classic_oob_create(uint8_t *block, size_t size, size_t *len);
esp_err_t bt_classic_oob_accept(const uint8_t *block, size_t len, uint8_t addr[6]);

/* Local change, Sniff mode (btc_lmp_set_sniff): ask for it after after_ms without traffic (0: only take the peer's
 * requests), with interval_ms from one meeting to the next (may be 0 when after_ms is). May be set before
 * bt_classic_init. bt_classic_sniff_ms: the interval in use, 0 in Active mode. Needs SOFTBR_WITH_SNIFF. */
esp_err_t bt_classic_set_sniff(uint32_t after_ms, uint16_t interval_ms);
uint16_t bt_classic_sniff_ms(void);

/* Local change: discoverable (inquiry scan) and connectable (page scan), so a phone or another board can open the
 * link; we are then its peripheral. class_of_device: 0 leaves it as it is (default 0x2C041C). Needs a radio port
 * with the peripheral role (docs/peripheral-role.md); on one without it the setting is kept and does nothing. A device
 * without a bond may pair only on a link it opens while discoverable is on. */
esp_err_t bt_classic_set_scan(bool discoverable, bool connectable, uint32_t class_of_device);
/* Local change: page attempts per connect, 1..20 (default 3; about 5.5 s each for R0/R1, 10.6 s for R2). */
void bt_classic_set_page_attempts(unsigned n);
unsigned bt_classic_get_page_attempts(void);

/* Connects the remembered device that was used last (ESP_ERR_NOT_FOUND if none is remembered). */
esp_err_t bt_classic_connect_bonded(void);

/* The remembered (paired) devices, most recently used first; up to four are kept, a fifth pushes out the one used
 * longest ago. Returns how many were written to `out`. */
typedef struct {
    uint8_t addr[6];
    char    name[64];
    bool    checked; /* local change: paired with a check (btc_lmp_key_checked) */
    bool    secure;  /* ... with P-256 (btc_lmp_key_secure) */
} bt_classic_saved_t;
int bt_classic_saved(bt_classic_saved_t *out, int max_out);

/* Forgets one remembered device (its pairing key). ESP_ERR_NOT_FOUND: it was not remembered. */
esp_err_t bt_classic_forget(const uint8_t addr[6]);

esp_err_t bt_classic_start(void);
esp_err_t bt_classic_stop(void);
esp_err_t bt_classic_disconnect(void);
/* local change: a running connect or search ends; whether the last one was told to */
esp_err_t bt_classic_cancel(void);
bool bt_classic_cancelled(void);
esp_err_t bt_classic_forget_bonds(void);

bool bt_classic_ready(void);

/* Feeds 16-bit signed PCM (`channels` = 1 or 2) at `input_sample_rate` (e.g. 48000 or 44100 Hz); it is resampled
 * to the negotiated A2DP sample rate (44.1/48 kHz). The stream task is the clock.
 *  - timeout_ms > 0, for a producer that can run ahead (a file decoder): waits up to that long until the buffer
 *    is down to its working level (about 50 ms of sound), so writing in a loop paces the producer, as
 *    le_audio_write_pcm does; while no stream runs nothing more is taken then (0);
 *  - timeout_ms <= 0, for a producer with a clock of its own (an audio output task): never waits.
 * Returns the input frames taken; the rest found the buffer full and is counted in
 * bt_classic_diag_t.pcm_dropped_frames. */
size_t bt_classic_write_pcm(const int16_t *pcm, size_t frames, uint32_t input_sample_rate, int channels,
                            int timeout_ms);

/* Stored SBC frames instead of PCM (8 subbands, at the stream's sample rate and block count): each is re-encoded at
 * the bitpool the link carries and at the volume, which costs a fraction of encoding PCM. The bytes need not end on
 * a frame: whole frames are taken and the count of bytes taken is returned, so the rest is written again with what
 * follows. Bytes that are not a frame are skipped. Waits as bt_classic_write_pcm does; a write of the other kind
 * empties the buffer. */
size_t bt_classic_write_sbc(const uint8_t *sbc, size_t len, int timeout_ms);

/* Volume 0..255 (matching le_audio_set_volume scale for seamless UI sharing). */
esp_err_t bt_classic_set_volume(uint8_t volume);
uint8_t bt_classic_get_volume(void);

void bt_classic_get_status(bt_classic_status_t *out);
bt_classic_media_cmd_t bt_classic_take_media_command(void);
/* Local change: tells the remote control what the player (btc_player.h) has now. */
void btc_host_player_changed(void);

/* Counters of the link and of the stream since the link came up, for diagnostics. */
typedef struct {
    /* The controller's, as BR_VS_GET_DIAG reports them once a second while the link is up. */
    uint32_t slots_tx, slots_rx, slots_skipped, pairs_lost;
    uint32_t rx_sync_ok, rx_hec_ok, rx_hec_err, rx_crc_ok, rx_crc_err;
    uint32_t tx_acks, tx_naks, tx_retrans, acl_sdu_tx, lmp_tx, lmp_rx;
    uint16_t pairs_late, build_longest_us, build_allowance_us, probes, pairs_refused, silent_run_max;
    uint8_t  tx_max_slots, tx_size_level, tx_flushes, size_strikes;
    /* Packets sent with their keystream computed ahead or not; pairs with data by the slots after the answer before
     * them (1, 3, 5, 7, 9+); the allowance and count of slot picks made with the keystream ready. */
    uint16_t ks_hits, ks_misses;
    uint16_t gap_slots[5];
    uint16_t fast_allowance_us, fast_picks;
    uint32_t c6_reports;         /* reports so far: 0 = the numbers above have not arrived yet */
    /* Stretches in which the peer answered nothing (BR_VS_GET_GAPS). */
    uint32_t gaps, gaps_unrecorded, gap_pairs, gap_total_100us;
    uint16_t gap_longest_100us;
    /* Answers per RF channel 0..78 over the last ten seconds: '0'..'9' for the tenth of the pairs that were
     * answered, '-' for a channel with fewer than four pairs. Empty until the first report. */
    char     chan_row[80];
    /* The host's. */
    uint32_t media_sent, media_lost;
    uint16_t media_waiting, media_most; /* most: since the previous bt_classic_get_diag */
    uint8_t  link_busy_pct;             /* share of the last 2 s in which the controller held data */
    uint8_t  bitpool;
    uint32_t rate_windows, bitpool_up, bitpool_down;
    uint32_t l2cap_rx;                  /* L2CAP frames from the peer */
    uint32_t pcm_underruns;             /* times the ring ran dry while samples were being written */
    uint32_t pcm_dropped_frames;        /* frames that found the ring full */
    uint32_t pcm_silence_ms;            /* silence sent since the first sound: pauses, and a writer that came too late
                                         * (not counted while the stream is AAC) */
    uint16_t pcm_fill_frames;
    bool     peer_sets_volume;          /* the peer accepted AVRCP SetAbsoluteVolume */
    uint8_t  rate_up_pct, rate_down_pct; /* bt_classic_set_link_limits */
    uint8_t  hop_channels;              /* channels in the hop map (AFH); 0: no map yet, or a speaker without AFH */
    uint16_t hop_changes;               /* maps sent after a link's first one, this boot */
} bt_classic_diag_t;
void bt_classic_get_diag(bt_classic_diag_t *out);

/* The LMP messages of the current or the last link, oldest first, as text for a log or a diagnostic page (about
 * 1.4 kB when full): one item per
 * message, "S" sent or "R" received, the tick of its moment (about two a second), the first five bytes in hex
 * (opcode << 1 | TID first) and the length, e.g. "S0:4e01020304/9 R1:0b..". For a device whose connection setup
 * stops: the counters do not say at which message. Returns the characters written (without the final zero). */
size_t bt_classic_lmp_trace_text(char *out, size_t size);

/* The same for the L2CAP frames of the link (signalling, SDP, AVDTP, AVRCP; media packets left out): one item per
 * frame, "S" sent, "R" received or "X" received but cut short and dropped, the tick, the channel the frame was
 * addressed to, up to 24 payload bytes in hex and the payload length, e.g. "S0:0001:0201040001004000/8" (about
 * 4.2 kB when full). Neither trace holds a device address; the first characters of the device's name can show
 * in them. */
size_t bt_classic_l2cap_trace_text(char *out, size_t size);

/* How much of the link the stream may fill: the bitpool goes up a step while the load it would bring stays under
 * `up_pct` and down a step above `down_pct` (defaults 85 and 95, btc_rate.h). Lower limits leave the radio time
 * for Wi-Fi, which shares it. */
void bt_classic_set_link_limits(uint8_t up_pct, uint8_t down_pct);
/* From the next link on: a 32 kHz stream when the speaker offers it (more bitpool for the same air time, sound up to
 * 16 kHz), else 44.1 or 48 kHz as before. 44.1 or 48 kHz PCM then passes a low-pass on its way down. */
void bt_classic_set_prefer_32k(bool on);

/* ---- Local change: AAC pass-through (btc_aac.h), with SOFTBR_WITH_AAC=1. What each does: softbr_a2dp.h ---- */
#define BT_CLASSIC_CODEC_SBC 0u
#define BT_CLASSIC_CODEC_AAC 2u
typedef struct {
    bool     sink_aac;  /* an end point of the sink has AAC: `caps` is its codec element (A2DP 1.4.1, 4.5.2) */
    bool     asked;     /* every end point was asked (at the first request for AAC on a link) */
    uint8_t  caps[6];
    bool     active;    /* the stream is AAC: `cfg` is its configuration, at `sample_rate` and `channels` */
    uint8_t  cfg[6];
    uint32_t sample_rate;
    uint8_t  channels;
    uint32_t units_sent, units_lost, units_split; /* since the stream was set up for AAC */
    uint16_t largest_unit;
    uint16_t fill_units; /* written, not sent yet */
} bt_classic_aac_info_t;
void      bt_classic_aac_info(bt_classic_aac_info_t *out);
esp_err_t bt_classic_set_codec(uint8_t codec, uint32_t sample_rate, uint8_t channels, uint32_t peak_bitrate);
bool      bt_classic_write_aac(const uint8_t *unit, size_t len, int timeout_ms);
void      bt_classic_aac_flush(void);
bool      bt_classic_aac_drain(int timeout_ms);
uint32_t  bt_classic_aac_link_load_x10(uint32_t avg_bitrate, uint32_t sample_rate);

#ifdef __cplusplus
}
#endif
