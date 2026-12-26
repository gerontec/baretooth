/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * softbr_a2dp example: plays an AAC file (.m4a, .m4b or .aac with AAC-LC) on headphones that take AAC, without decoding
 * it. The file lies in the "track" partition:
 *
 *   ./build.sh esp32c3 song.m4a && idf.py -B build-esp32c3 -p PORT flash monitor
 *
 * It is played over and over; the headphones' play and pause buttons work. Headphones without AAC are told on the
 * console: this example has no decoder to fall back on.
 */
#include <cstdio>

#include "aac_demux.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "softbr_a2dp.h"

static const char *TAG = "a2dp_aac";

#ifndef A2DP_AAC_BYTES
#define A2DP_AAC_BYTES 0 /* not known: the partition's size (enough for .m4a; .aac ends at the first byte that is no frame) */
#endif

static volatile bool s_paused;

class TrackPartition : public aacdemux::Reader {
public:
    bool open()
    {
        part_ = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "track");
        return part_ != nullptr;
    }
    uint64_t size() override { return A2DP_AAC_BYTES ? A2DP_AAC_BYTES : part_->size; }
    bool readAt(uint64_t offset, void *out, size_t len) override
    {
        return offset <= size() && len <= size() - offset &&
               esp_partition_read(part_, (size_t)offset, out, len) == ESP_OK;
    }

private:
    const esp_partition_t *part_ = nullptr;
};

static void on_event(softbr_a2dp_event_t evt, uint32_t arg, void *)
{
    if (evt == SOFTBR_A2DP_EVT_MEDIA_KEY) {
        if (arg == SOFTBR_A2DP_KEY_PAUSE || arg == SOFTBR_A2DP_KEY_STOP) {
            s_paused = true;
        } else if (arg == SOFTBR_A2DP_KEY_PLAY) {
            s_paused = false;
        }
        ESP_LOGI(TAG, "key %lu: %s", (unsigned long)arg, s_paused ? "paused" : "playing");
    }
}

static bool connected()
{
    softbr_a2dp_status_t st;
    softbr_a2dp_get_status(&st);
    return st.state >= SOFTBR_A2DP_CONNECTED;
}

static bool connect_any()
{
#ifdef A2DP_AAC_PEER
    unsigned b[6];
    if (sscanf(A2DP_AAC_PEER, "%x:%x:%x:%x:%x:%x", &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]) == 6) {
        const uint8_t addr[6] = {(uint8_t)b[0], (uint8_t)b[1], (uint8_t)b[2],
                                 (uint8_t)b[3], (uint8_t)b[4], (uint8_t)b[5]};
        const esp_err_t err = softbr_a2dp_connect_addr(addr);
        ESP_LOGI(TAG, "connect %s: %s", A2DP_AAC_PEER, esp_err_to_name(err));
        if (err == ESP_OK) {
            return true;
        }
    }
#endif
    if (softbr_a2dp_connect_last() == ESP_OK) {
        return true;
    }
    const esp_err_t err = softbr_a2dp_connect_nearest(8000);
    ESP_LOGI(TAG, "connect nearest: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

static void status_line()
{
    softbr_a2dp_aac_info_t a;
    softbr_a2dp_status_t   st;
    softbr_a2dp_aac_info(&a);
    softbr_a2dp_get_status(&st);
    ESP_LOGI(TAG, "AAC frames sent %lu lost %lu, waiting %u; underruns %lu", (unsigned long)a.units_sent,
             (unsigned long)a.units_lost, (unsigned)a.fill_units, (unsigned long)st.pcm_underruns);
#ifdef A2DP_AAC_DIAG
    static char diag[2560];
    softbr_a2dp_diag_text(diag, sizeof diag);
    printf("%s\n", diag);
#endif
}

/* The whole track; false when the link is gone. */
static bool play(aacdemux::Demuxer &track)
{
    static uint8_t frame[1536];
    TickType_t     next = xTaskGetTickCount();
    for (int len; (len = track.next(frame, sizeof frame)) > 0;) {
        /* Full most of the time: this waits for room, so the headphones set the pace. */
        while (s_paused || !softbr_a2dp_write_aac(frame, (size_t)len, 200)) {
            if (!connected()) {
                return false;
            }
            if (s_paused) {
                softbr_a2dp_stop();
                while (s_paused && connected()) {
                    vTaskDelay(pdMS_TO_TICKS(50));
                }
                softbr_a2dp_start();
            }
        }
        if ((int32_t)(xTaskGetTickCount() - next) >= 0) {
            status_line();
            next = xTaskGetTickCount() + pdMS_TO_TICKS(5000);
        }
    }
    softbr_a2dp_aac_drain(5000);
    return true;
}

extern "C" void app_main(void)
{
    static TrackPartition    file;
    static aacdemux::Demuxer track;
    if (!file.open() || track.open(file) != aacdemux::Error::None) {
        ESP_LOGE(TAG, "no AAC-LC in the track partition (error %d)", (int)track.error());
        return;
    }
    const aacdemux::Info &in = track.info();
    ESP_LOGI(TAG, "%lu Hz, %u channel(s), %lu bit/s, %lu s%s", (unsigned long)in.sampleRate, (unsigned)in.channels,
             (unsigned long)in.avgBitrate, (unsigned long)(in.durationMs / 1000u),
             in.sbr ? "; HE-AAC: only its AAC-LC part is heard" : "");
    const unsigned load = (unsigned)softbr_a2dp_aac_link_load(in.avgBitrate, in.sampleRate);
    ESP_LOGI(TAG, "it takes about %u.%u packets a second", load / 10u, load % 10u);

    softbr_a2dp_config_t cfg = SOFTBR_A2DP_CONFIG_DEFAULT();
    cfg.device_name = "BareTooth aac";
    ESP_ERROR_CHECK(softbr_a2dp_init(&cfg));
    softbr_a2dp_set_event_cb(on_event, nullptr);
    for (;;) {
        while (!connected() && !connect_any()) {
            ESP_LOGW(TAG, "no headphones connected, trying again in 5 s");
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
        const esp_err_t err = softbr_a2dp_use_aac(in.sampleRate, in.channels, in.maxBitrate);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "AAC: %s", err == ESP_ERR_NOT_SUPPORTED ? "these headphones do not take it" : esp_err_to_name(err));
            softbr_a2dp_disconnect();
            vTaskDelay(pdMS_TO_TICKS(10000));
            continue;
        }
        s_paused = false; /* a pause does not outlive the link */
        vTaskDelay(pdMS_TO_TICKS(2500)); /* headphones announce the connection first */
        softbr_a2dp_start();
        while (play(track) && track.open(file) == aacdemux::Error::None) {
        }
        track.open(file); /* from the start on the next link */
    }
}
