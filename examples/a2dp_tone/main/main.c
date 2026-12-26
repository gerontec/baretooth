/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * softbr_a2dp example: streams a 440 Hz tone to Bluetooth headphones or a speaker.
 * Connects the device used last; if there is none, scans and connects the nearest audio device (put it in
 * pairing mode). Prints the link status every 5 s.
 */
#include <math.h>
#include <stdio.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "softbr_a2dp.h"

static const char *TAG = "a2dp_tone";

#define RATE 44100
#define BLOCK 256

/* The tone in integers: none of these chips but the S3 has an FPU, and sinf() for each sample kept the ESP32-C3 from
 * filling the PCM buffer in time beside the encoder and the link (5 underruns a second, 2026-12-16). */
#define SINE_BITS 8
static int16_t s_sine[(1 << SINE_BITS) + 1];

static void sine_init(void)
{
    for (int i = 0; i <= 1 << SINE_BITS; i++) {
        s_sine[i] = (int16_t)lroundf(sinf(2.0f * (float)M_PI * (float)i / (float)(1 << SINE_BITS)) * 6000.0f);
    }
}

static inline int16_t sine(uint32_t phase)
{
    const uint32_t i = phase >> (32 - SINE_BITS);
    const int32_t frac = (int32_t)((phase >> (16 - SINE_BITS)) & 0xFFFFu);
    return (int16_t)(s_sine[i] + (((s_sine[i + 1] - s_sine[i]) * frac) >> 16));
}

static const char *state_name(uint32_t s)
{
    static const char *const k[] = {"idle", "scanning", "connecting", "pairing", "configuring", "connected",
                                    "streaming"};
    return s < sizeof(k) / sizeof(k[0]) ? k[s] : "?";
}

#ifdef A2DP_TONE_DENSE
/* build with -DA2DP_TONE_DENSE=1 for measuring a link with a sniffer (docs/br-sniff.md): once the link is up, a POLL
 * at least every 4 slots and hopping over 2432..2451 MHz only (AFH), where both packets of most exchanges are on one
 * frequency inside the sniffer's view. Vendor commands of the Soft-BR engine (br_proto.h, BR_VS_*). */
int esp_hosted_cyberdeck_hci_tx(const uint8_t *data, uint16_t len);
static void dense_link(void)
{
    static const uint8_t knobs[] = {0x01, 0x31, 0xFC, 9, 'B', 'R', 'C', '6', 0x03, 0, 0, 168, 4};
    static const uint8_t afh[] = {0x01, 0x31, 0xFC, 18, 'B', 'R', 'C', '6', 0x07, 0x00, 0x0B, 1,
                                  0, 0, 0, 0xC0, 0xFF, 0xFF, 0x03, 0, 0, 0};
    esp_hosted_cyberdeck_hci_tx(knobs, sizeof knobs);
    esp_hosted_cyberdeck_hci_tx(afh, sizeof afh);
}
#endif

static void on_event(softbr_a2dp_event_t evt, uint32_t arg, void *ctx)
{
    (void)ctx;
    if (evt == SOFTBR_A2DP_EVT_STATE) {
        ESP_LOGI(TAG, "state: %s", state_name(arg));
#ifdef A2DP_TONE_DENSE
        if (arg == SOFTBR_A2DP_CONFIGURING) {
            dense_link();
        }
#endif
    } else if (evt == SOFTBR_A2DP_EVT_MEDIA_KEY) {
        ESP_LOGI(TAG, "key %lu", (unsigned long)arg);
        if (arg == SOFTBR_A2DP_KEY_PAUSE || arg == SOFTBR_A2DP_KEY_STOP) {
            softbr_a2dp_stop();
        } else if (arg == SOFTBR_A2DP_KEY_PLAY) {
            softbr_a2dp_start();
        }
    } else if (evt == SOFTBR_A2DP_EVT_VOLUME) {
        ESP_LOGI(TAG, "volume %lu/127", (unsigned long)arg);
    }
}

#ifndef A2DP_TONE_SCAN
static bool connect_any(void)
{
#ifdef A2DP_TONE_PEER
    /* build with -DA2DP_TONE_PEER=AA:BB:CC:DD:EE:FF to page that device directly (no scan; it only has to be
     * connectable, not discoverable) */
    unsigned b[6];
    if (sscanf(A2DP_TONE_PEER, "%x:%x:%x:%x:%x:%x", &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]) == 6) {
        const uint8_t addr[6] = {b[0], b[1], b[2], b[3], b[4], b[5]};
        const esp_err_t err = softbr_a2dp_connect_addr(addr);
        ESP_LOGI(TAG, "connect %s: %s", A2DP_TONE_PEER, esp_err_to_name(err));
        static char diag[2048];
        softbr_a2dp_diag_text(diag, sizeof diag);
        printf("DIAG after page:\n%s\n", diag);
        if (err == ESP_OK) {
            return true;
        }
    }
#endif
    if (softbr_a2dp_connect_last() == ESP_OK) {
        return true;
    }
    softbr_a2dp_device_t found[8];
    const int n = softbr_a2dp_scan(found, 8, 6000, true);
    ESP_LOGI(TAG, "%d device(s) found", n);
    for (int i = 0; i < n; i++) {
        ESP_LOGI(TAG, "  %02X:%02X:%02X:%02X:%02X:%02X  %-24s rssi %d%s", found[i].addr[5], found[i].addr[4],
                 found[i].addr[3], found[i].addr[2], found[i].addr[1], found[i].addr[0], found[i].name,
                 found[i].rssi, found[i].is_audio_sink ? "  audio" : "");
    }
    for (int i = 0; i < n; i++) {
        if (!found[i].is_audio_sink) {
            continue;
        }
        const esp_err_t err = softbr_a2dp_connect(&found[i]);
        ESP_LOGI(TAG, "connect %s: %s", found[i].name, esp_err_to_name(err));
        if (err == ESP_OK) {
            return true;
        }
    }
    return false;
}
#endif

#ifdef A2DP_TONE_INQUIRY
/* build with -DA2DP_TONE_INQUIRY=1 to inquire again and again and list what answers, without connecting (2: also
 * ask each device for its name, which pages it): the other side for a board that scans, and a steady source of
 * inquiry ID packets on the bench */
static void inquiry_loop(void)
{
    for (int round = 1;; round++) {
        softbr_a2dp_device_t found[8];
        const int n = softbr_a2dp_scan(found, 8, 10000, A2DP_TONE_INQUIRY >= 2);
        ESP_LOGI(TAG, "inquiry %d: %d device(s)", round, n);
        for (int i = 0; i < n; i++) {
            ESP_LOGI(TAG, "  %02X:%02X:%02X:%02X:%02X:%02X  %-24s class %06lX rssi %d", found[i].addr[5],
                     found[i].addr[4], found[i].addr[3], found[i].addr[2], found[i].addr[1], found[i].addr[0],
                     found[i].name, (unsigned long)found[i].class_of_device, found[i].rssi);
        }
    }
}
#endif

#ifdef A2DP_TONE_SCAN
#if CONFIG_IDF_TARGET_ESP32C6
size_t br_c6_peripheral_text(char *out, size_t size); /* the C6 radio port's counters of the peripheral role */
#else
size_t br_c3_peripheral_text(char *out, size_t size); /* the C3 and S3 radio port's */
#endif
static void peripheral_text(void)
{
    static char text[2048];
#if CONFIG_IDF_TARGET_ESP32C6
    br_c6_peripheral_text(text, sizeof text);
#else
    br_c3_peripheral_text(text, sizeof text);
#endif
    ESP_LOGI(TAG, "%s", text);
}

/* build with -DA2DP_TONE_SCAN=1 to be found and connected to instead of connecting out, and report what happens: a
 * device that connects and opens the audio channel (an A2DP sink as the central) gets the tone */
static bool connect_any(void)
{
    static bool scanning;
    if (!scanning) {
        const esp_err_t err = softbr_a2dp_set_scan(true, true);
        ESP_LOGI(TAG, "discoverable and connectable: %s", esp_err_to_name(err));
        scanning = (err == ESP_OK);
    }
    for (;;) {
        softbr_a2dp_status_t st;
        softbr_a2dp_get_status(&st);
        if (st.state >= SOFTBR_A2DP_CONNECTED) {
            ESP_LOGI(TAG, "%s by %s", state_name(st.state), st.peer_name);
            return true;
        }
        ESP_LOGI(TAG, "%s bonded %d encrypted %d%s, last disconnect reason 0x%02X", state_name(st.state), st.bonded,
                 st.encrypted, st.secure ? " (AES-CCM)" : "", st.last_disconnect_reason);
        peripheral_text();
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
#endif

#if defined(A2DP_TONE_BR_MOD) && CONFIG_IDF_TARGET_ESP32C6
/* the C6 radio port's Classic modulation index: trim -8 with filter byte 0x40 gives h about 0.33 */
void br_c6_set_br_mod(bool on, uint8_t filt, int8_t trim);
#endif

#if defined(SOFTBR_C6_PROBE) && CONFIG_IDF_TARGET_ESP32C6
void br_c6_probe_main(void);
#endif
#if defined(SOFTBR_C3_SPROBE) && !CONFIG_IDF_TARGET_ESP32C6
void br_c3_sprobe_main(void);
#endif

void app_main(void)
{
    softbr_a2dp_config_t cfg = SOFTBR_A2DP_CONFIG_DEFAULT();
    cfg.device_name = "BareTooth tone";
    const esp_err_t err = softbr_a2dp_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "softbr_a2dp_init: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "backend: %s", softbr_a2dp_backend());
#if defined(A2DP_TONE_BR_MOD) && CONFIG_IDF_TARGET_ESP32C6
    br_c6_set_br_mod(true, 0x40u, -8);
    ESP_LOGI(TAG, "Classic modulation index on (trim -8, filter 0x40)");
#endif
    softbr_a2dp_set_event_cb(on_event, NULL);
#if CONFIG_SOFTBR_TRACK_INFO
    /* for a device that shows what plays */
    const softbr_a2dp_track_t track = {.title = "440 Hz", .artist = "softbr_a2dp", .album = "Test tones"};
    softbr_a2dp_set_track(&track);
#endif
#if defined(SOFTBR_C6_PROBE) && CONFIG_IDF_TARGET_ESP32C6
    br_c6_probe_main(); /* does not return */
#endif
#if defined(SOFTBR_C3_SPROBE) && !CONFIG_IDF_TARGET_ESP32C6
    br_c3_sprobe_main(); /* does not return */
#endif
#ifdef A2DP_TONE_INQUIRY
    inquiry_loop(); /* does not return */
#endif
    while (!connect_any()) {
        ESP_LOGW(TAG, "no audio device connected, trying again in 5 s");
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    softbr_a2dp_start();

    static int16_t pcm[BLOCK * 2];
    sine_init();
    uint32_t phase = 0; /* 2^32 is a full turn */
    const uint32_t step = (uint32_t)((440ULL << 32) / RATE);
    int64_t tone_us = 0; /* time spent making the tone since the last status line */
    TickType_t next = xTaskGetTickCount() + pdMS_TO_TICKS(5000);
    for (;;) {
        const int64_t t0 = esp_timer_get_time();
        for (int i = 0; i < BLOCK; i++) {
            const int16_t s = sine(phase);
            pcm[2 * i] = s;
            pcm[2 * i + 1] = s;
            phase += step;
        }
        tone_us += esp_timer_get_time() - t0;
        softbr_a2dp_write(pcm, BLOCK, RATE, 2, 100);
        if ((int32_t)(xTaskGetTickCount() - next) >= 0) {
            next += pdMS_TO_TICKS(5000);
            softbr_a2dp_status_t st;
            softbr_a2dp_get_status(&st);
            ESP_LOGI(TAG, "%s %s: %lu Hz bitpool %u, sent %lu dropped %lu underruns %lu (tone %lu ms of 5 s)",
                     state_name(st.state), st.peer_name, (unsigned long)st.sample_rate, st.bitpool,
                     (unsigned long)st.packets_sent, (unsigned long)st.packets_dropped,
                     (unsigned long)st.pcm_underruns, (unsigned long)(tone_us / 1000));
            tone_us = 0;
#ifdef A2DP_TONE_DIAG
            static char diag[2048];
            softbr_a2dp_diag_text(diag, sizeof diag);
            printf("%s\n", diag);
#endif
#ifdef A2DP_TONE_SCAN
            peripheral_text();
            if (st.state == SOFTBR_A2DP_CONNECTED) {
                softbr_a2dp_start(); /* the audio channel is open, the stream not started */
            }
#endif
            if (st.state < SOFTBR_A2DP_CONNECTED) {
                while (!connect_any()) {
                    vTaskDelay(pdMS_TO_TICKS(5000));
                }
                softbr_a2dp_start();
            }
        }
    }
}
