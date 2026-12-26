/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Minimal PlatformIO example for softbr_a2dp: streams a 440 Hz tone to Bluetooth headphones or a speaker.
 * Connects the device used last; if there is none, scans and connects the first audio sink (put it in
 * pairing mode). Prints the link status every 5 s.
 */
#include <math.h>
#include <stdio.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "softbr_a2dp.h"

static const char *TAG = "softbr_pio";

#define RATE 44100
#define BLOCK 256
#define SINE_BITS 8

static int16_t s_sine[(1 << SINE_BITS) + 1];

static void sine_init(void)
{
    for (int i = 0; i <= 1 << SINE_BITS; i++) {
        s_sine[i] = (int16_t)lroundf(sinf(2.0f * 3.14159265358979323846f * (float)i / (float)(1 << SINE_BITS)) * 6000.0f);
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

static void on_event(softbr_a2dp_event_t evt, uint32_t arg, void *ctx)
{
    (void)ctx;
    if (evt == SOFTBR_A2DP_EVT_STATE) {
        ESP_LOGI(TAG, "state: %s", state_name(arg));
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

static bool connect_any(void)
{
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
    softbr_a2dp_set_event_cb(on_event, NULL);

    while (!connect_any()) {
        ESP_LOGW(TAG, "no audio device connected, trying again in 5 s");
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    softbr_a2dp_start();

    static int16_t pcm[BLOCK * 2];
    sine_init();
    uint32_t phase = 0;
    const uint32_t step = (uint32_t)((440ULL << 32) / RATE);
    int64_t tone_us = 0;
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
            if (st.state < SOFTBR_A2DP_CONNECTED) {
                while (!connect_any()) {
                    vTaskDelay(pdMS_TO_TICKS(5000));
                }
                softbr_a2dp_start();
            }
        }
    }
}
