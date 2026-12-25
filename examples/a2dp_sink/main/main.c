/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * softbr_a2dp example: a Bluetooth speaker. Pair a phone or a computer with it and play; it comes back by itself
 * after that. At start it pages the source used last, or the one given at build time
 * (-DA2DP_SINK_PEER=AA:BB:CC:DD:EE:FF), and then waits for one.
 *
 * The audio goes to an I2S DAC (pins in the menu "A2DP sink example"), or over USB to tools/sink_capture.py on a
 * computer (-DA2DP_SINK_USB=1). Prints the events, and the state of the buffer every 5 s while a stream plays.
 */
#include <stdio.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "softbr_a2dp.h"
#include "softbr_a2dp_sink.h"

static const char *TAG = "a2dp_sink";

static const char *state_name(uint32_t s)
{
    static const char *const k[] = {"idle", "waiting for a source", "connecting", "pairing", "configuring",
                                    "connected", "streaming"};
    return s < sizeof(k) / sizeof(k[0]) ? k[s] : "?";
}

static void on_event(softbr_a2dp_sink_event_t evt, uint32_t arg, void *ctx)
{
    (void)ctx;
    softbr_a2dp_sink_status_t st;
    switch (evt) {
    case SOFTBR_A2DP_SINK_EVT_STATE:
        softbr_a2dp_sink_get_status(&st);
        ESP_LOGI(TAG, "state: %s%s%s", state_name(arg), arg >= SOFTBR_A2DP_SINK_CONNECTED ? " to " : "",
                 arg >= SOFTBR_A2DP_SINK_CONNECTED ? st.peer_name : "");
        break;
    case SOFTBR_A2DP_SINK_EVT_STREAM:
        softbr_a2dp_sink_get_status(&st);
        ESP_LOGI(TAG, "stream: %lu Hz, %u channel(s), bitpool %u..%u", (unsigned long)st.stream.sample_rate,
                 st.stream.channels, st.stream.bitpool_min, st.stream.bitpool_max);
        break;
    case SOFTBR_A2DP_SINK_EVT_VOLUME:
        ESP_LOGI(TAG, "volume %lu/127", (unsigned long)arg);
        break;
#if CONFIG_SOFTBR_TRACK_INFO
    case SOFTBR_A2DP_SINK_EVT_TRACK: {
        static softbr_a2dp_sink_track_t t; /* 440 bytes: more than this task's stack should give */
        if (softbr_a2dp_sink_get_track(&t) == ESP_OK && t.title[0]) {
            ESP_LOGI(TAG, "track: %s - %s, %lu s", t.artist, t.title, (unsigned long)(t.duration_ms / 1000u));
        }
        break;
    }
#endif
    case SOFTBR_A2DP_SINK_EVT_PLAY_STATUS:
        ESP_LOGI(TAG, "player: %s", arg == SOFTBR_A2DP_PLAY_PLAYING ? "playing" : "not playing");
        break;
    case SOFTBR_A2DP_SINK_EVT_PLAYER_MODE:
        ESP_LOGI(TAG, "player: mode %lu is %lu", (unsigned long)(arg >> 8), (unsigned long)(arg & 0xFFu));
        break;
    case SOFTBR_A2DP_SINK_EVT_BATTERY:
        ESP_LOGI(TAG, "the source's battery: %lu", (unsigned long)arg);
        break;
    default:
        break;
    }
}

static void connect_first(void)
{
#ifdef A2DP_SINK_WAIT
    return; /* built with -DA2DP_SINK_WAIT=1: only wait for a source to connect */
#endif
#ifdef A2DP_SINK_PEER
    unsigned b[6];
    if (sscanf(A2DP_SINK_PEER, "%x:%x:%x:%x:%x:%x", &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]) == 6) {
        const uint8_t addr[6] = {b[0], b[1], b[2], b[3], b[4], b[5]};
        ESP_LOGI(TAG, "connect %s: %s", A2DP_SINK_PEER, esp_err_to_name(softbr_a2dp_sink_connect_addr(addr)));
        return;
    }
#endif
    const esp_err_t err = softbr_a2dp_sink_connect_last();
    if (err != ESP_ERR_NOT_FOUND) {
        ESP_LOGI(TAG, "connect the source used last: %s", esp_err_to_name(err));
    }
}

#if defined(A2DP_SINK_DIAG) && CONFIG_IDF_TARGET_ESP32C6
size_t br_c6_peripheral_text(char *out, size_t size); /* the C6 radio port's counters of the peripheral role */
#ifdef SOFTBR_C6_OFFSET_PROBE
extern volatile uint8_t g_br_force_k;     /* br_c6_radio.c, SOFTBR_C6_OFFSET_PROBE */
extern volatile uint8_t g_br_force_every;
#endif
#elif defined(A2DP_SINK_DIAG)
size_t br_c3_radio_text(char *out, size_t size); /* the C3 and S3 radio port's receive times */
size_t br_c3_peripheral_text(char *out, size_t size); /* and its counters of the peripheral role */
#endif

void app_main(void)
{
    softbr_a2dp_sink_config_t cfg = SOFTBR_A2DP_SINK_CONFIG_DEFAULT();
    cfg.device_name = CONFIG_A2DP_SINK_NAME;
#if CONFIG_A2DP_SINK_OUTPUT_USB || defined(A2DP_SINK_USB)
    cfg.outputs = SOFTBR_A2DP_SINK_OUT_USB;
#else
    cfg.outputs = SOFTBR_A2DP_SINK_OUT_I2S;
    cfg.i2s.bclk = CONFIG_A2DP_SINK_I2S_BCLK;
    cfg.i2s.ws = CONFIG_A2DP_SINK_I2S_WS;
    cfg.i2s.dout = CONFIG_A2DP_SINK_I2S_DOUT;
    cfg.i2s.mclk = CONFIG_A2DP_SINK_I2S_MCLK;
    cfg.i2s.enable = CONFIG_A2DP_SINK_AMP_GPIO;
#if CONFIG_A2DP_SINK_AMP_ACTIVE_LOW
    cfg.i2s.enable_low = true;
#endif
    cfg.volume_cap_db = CONFIG_A2DP_SINK_VOLUME_CAP_DB;
#endif

    const esp_err_t err = softbr_a2dp_sink_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "softbr_a2dp_sink_init: %s", esp_err_to_name(err));
        return;
    }
    softbr_a2dp_sink_set_event_cb(on_event, NULL);
    ESP_LOGI(TAG, "\"%s\" on %s", cfg.device_name, softbr_a2dp_backend());
#if CONFIG_SOFTBR_INCOMING
    const esp_err_t scan = softbr_a2dp_sink_set_scan(true, true);
    if (scan != ESP_OK) {
        ESP_LOGE(TAG, "not discoverable or connectable: %s", esp_err_to_name(scan));
    }
#endif
    connect_first();

#if defined(A2DP_SINK_DIAG) && CONFIG_IDF_TARGET_ESP32C6 && defined(SOFTBR_C6_OFFSET_PROBE)
    /* the offset probe: offsets 0..20 in one window for 3-slot packets of four, then 11 and 12 (with the source's address
     * their length bytes ask for more than a 3-slot packet: the cut) in all of them, each SOFTBR_C6_OFFSET_PROBE s */
    uint32_t probe_step = 0;
    int64_t probe_next = esp_timer_get_time() + 20000000LL;
#endif
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
#if defined(A2DP_SINK_DIAG) && CONFIG_IDF_TARGET_ESP32C6 && defined(SOFTBR_C6_OFFSET_PROBE)
        if (esp_timer_get_time() >= probe_next) {
            probe_next += (int64_t)SOFTBR_C6_OFFSET_PROBE * 1000000LL;
            if (probe_step <= 20u) {
                g_br_force_every = 4u;
                g_br_force_k = (uint8_t)probe_step;
            } else if (probe_step <= 22u) {
                g_br_force_every = 1u;
                g_br_force_k = (uint8_t)(probe_step - 21u + 11u);
            } else {
                g_br_force_k = 0xFFu;
            }
            ESP_LOGI(TAG, "offset probe: step %lu, offset %u, every %u", (unsigned long)probe_step,
                     (unsigned)g_br_force_k, (unsigned)g_br_force_every);
            probe_step++;
        }
#endif
#if defined(A2DP_SINK_DIAG) && CONFIG_IDF_TARGET_ESP32C6
        static char text[3000];
        br_c6_peripheral_text(text, sizeof text);
        ESP_LOGI(TAG, "%s", text);
#endif
#ifdef A2DP_SINK_DIAG
        /* build with -DA2DP_SINK_DIAG=1 for the radio's and the link's counters every 5 s */
        static char diag[2048];
        softbr_a2dp_diag_text(diag, sizeof diag);
        printf("%s", diag);
#if !CONFIG_IDF_TARGET_ESP32C6
        br_c3_radio_text(diag, sizeof diag);
        printf("%s", diag);
#if CONFIG_SOFTBR_INCOMING
        br_c3_peripheral_text(diag, sizeof diag);
        ESP_LOGI(TAG, "%s", diag);
#endif
#endif
#endif
        softbr_a2dp_sink_status_t st;
        softbr_a2dp_sink_get_status(&st);
        if (st.state == SOFTBR_A2DP_SINK_STREAMING) {
            ESP_LOGI(TAG, "buffer %u ms, drift correction %d ppm, underruns %lu, packets %lu (%lu lost), USB dropped %lu",
                     st.buffer_ms, st.drift_ppm, (unsigned long)st.underruns, (unsigned long)st.packets,
                     (unsigned long)st.packets_lost, (unsigned long)st.usb_dropped);
        }
#if defined(A2DP_SINK_PEER) && !defined(A2DP_SINK_WAIT)
        /* -DA2DP_SINK_PEER: that source again every 15 s while no link is up (a page can outlast the host's connect) */
        static int idle_turns;
        idle_turns = (st.state <= SOFTBR_A2DP_SINK_WAITING) ? idle_turns + 1 : 0;
        if (idle_turns >= 3) {
            idle_turns = 0;
            connect_first();
        }
#endif
    }
}
