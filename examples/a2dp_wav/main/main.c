/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * softbr_a2dp example: plays audio sent from a computer over the board's USB port (USB-Serial-JTAG) on Bluetooth
 * headphones or a speaker. tools/play_wav.py converts a file and sends it.
 *
 * Connects the device used last, or the one given at build time (-DA2DP_WAV_PEER=AA:BB:CC:DD:EE:FF), or the
 * nearest audio device in pairing mode. While connected and waiting it prints "A2DP_WAV READY" every 2 s.
 * Each track on the wire: a 16-byte header {"SBRW", u32 sample rate, u16 channels, u16 0, u32 byte count}
 * (little-endian), then that many bytes of 16-bit signed PCM. USB gives no backpressure here (the IDF driver drops
 * what does not fit its RX ring), so the board paces the sender with credits: "SBRK <n>" lines, n = bytes of the
 * track read so far, at least every CHUNK bytes, at the end, and every 20 ms while no data comes (so a credit lost
 * on the way cannot stall both sides). The sender keeps under RX_RING - CHUNK bytes ahead
 * of the last credit. The board reads only as fast as the stream plays; the headphones' pause key stops reading
 * (and so the sender) until play.
 */
#include <stdio.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "softbr_a2dp.h"

static const char *TAG = "a2dp_wav";

#define RX_RING 8192
#define CHUNK 2048

static volatile bool s_paused;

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
        if (arg == SOFTBR_A2DP_KEY_PAUSE || arg == SOFTBR_A2DP_KEY_STOP) {
            s_paused = true;
        } else if (arg == SOFTBR_A2DP_KEY_PLAY) {
            s_paused = false;
        }
        ESP_LOGI(TAG, "key %lu: %s", (unsigned long)arg, s_paused ? "paused" : "playing");
    } else if (evt == SOFTBR_A2DP_EVT_VOLUME) {
        ESP_LOGI(TAG, "volume %lu/127", (unsigned long)arg);
    }
}

static bool connect_any(void)
{
#ifdef A2DP_WAV_PEER
    unsigned b[6];
    if (sscanf(A2DP_WAV_PEER, "%x:%x:%x:%x:%x:%x", &b[5], &b[4], &b[3], &b[2], &b[1], &b[0]) == 6) {
        const uint8_t addr[6] = {b[0], b[1], b[2], b[3], b[4], b[5]};
        const esp_err_t err = softbr_a2dp_connect_addr(addr);
        ESP_LOGI(TAG, "connect %s: %s", A2DP_WAV_PEER, esp_err_to_name(err));
        if (err == ESP_OK) {
            return true;
        }
        static char diag[1024];
        softbr_a2dp_diag_text(diag, sizeof diag);
        printf("DIAG after page:\n%s\n", diag);
    }
#endif
    if (softbr_a2dp_connect_last() == ESP_OK) {
        return true;
    }
    const esp_err_t err = softbr_a2dp_connect_nearest(8000);
    ESP_LOGI(TAG, "connect nearest: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

static bool connected(void)
{
    softbr_a2dp_status_t st;
    softbr_a2dp_get_status(&st);
    return st.state >= SOFTBR_A2DP_CONNECTED;
}

static void ensure_connected(void)
{
#ifdef A2DP_WAV_USB_TEST
    return; /* measures USB intake only: no headphones, write() returns at once */
#endif
    while (!connected()) {
        if (connect_any()) {
            softbr_a2dp_start();
            break;
        }
        ESP_LOGW(TAG, "no audio device connected, trying again in 3 s");
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* reads exactly n bytes; false after `idle_ms` without data */
static bool read_exact(uint8_t *dst, size_t n, int idle_ms)
{
    size_t got = 0;
    while (got < n) {
        const int r = usb_serial_jtag_read_bytes(dst + got, n - got, pdMS_TO_TICKS(idle_ms));
        if (r <= 0) {
            return false;
        }
        got += (size_t)r;
    }
    return true;
}

static void status_line(uint32_t rx_bytes, uint32_t secs)
{
    softbr_a2dp_status_t st;
    softbr_a2dp_get_status(&st);
    ESP_LOGI(TAG, "%s %s: %lu Hz bitpool %u, sent %lu dropped %lu underruns %lu, usb %lu B/s", state_name(st.state),
             st.peer_name, (unsigned long)st.sample_rate, st.bitpool, (unsigned long)st.packets_sent,
             (unsigned long)st.packets_dropped, (unsigned long)st.pcm_underruns,
             (unsigned long)(secs ? rx_bytes / secs : 0));
}

/* One write, so other output cannot split it; printf can drop characters when the console's TX ring is full. */
static void send_credit(uint32_t n)
{
    char line[24];
    const int len = snprintf(line, sizeof line, "\nSBRK %lu\n", (unsigned long)n);
    usb_serial_jtag_write_bytes(line, (size_t)len, pdMS_TO_TICKS(100));
}

static void play_track(uint32_t rate, int ch, uint32_t bytes)
{
    static uint8_t buf[CHUNK] __attribute__((aligned(4)));
    const size_t frame = (size_t)ch * 2u;
    size_t keep = 0;
    uint32_t left = bytes, rx_window = 0, credited = 0, idle_ms = 0;
    TickType_t t_status = xTaskGetTickCount();
    ESP_LOGI(TAG, "track: %lu Hz, %d ch, %lu bytes (%lu s)", (unsigned long)rate, ch, (unsigned long)bytes,
             (unsigned long)(bytes / (rate * frame)));
    while (left > 0) {
        if (s_paused) {
            softbr_a2dp_stop();
            while (s_paused) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            softbr_a2dp_start();
        }
        const size_t want = left < sizeof(buf) - keep ? left : sizeof(buf) - keep;
        const int r = usb_serial_jtag_read_bytes(buf + keep, want, pdMS_TO_TICKS(20));
        if (r <= 0) {
            idle_ms += 20u;
            if (idle_ms >= 3000u) {
                ESP_LOGW(TAG, "sender stopped, %lu bytes short", (unsigned long)left);
                return;
            }
            send_credit(bytes - left); /* the sender may be waiting for a credit that was lost */
            credited = bytes - left;
            continue;
        }
        idle_ms = 0;
        left -= (uint32_t)r;
        rx_window += (uint32_t)r;
        const uint32_t done = bytes - left;
        if (done - credited >= CHUNK || left == 0) {
            send_credit(done);
            credited = done;
        }
        const size_t have = keep + (size_t)r;
        const size_t frames = have / frame;
        if (frames > 0) {
            softbr_a2dp_write((const int16_t *)buf, frames, rate, ch, 200);
        }
        keep = have - frames * frame;
        memmove(buf, buf + frames * frame, keep);
        if ((int32_t)(xTaskGetTickCount() - t_status) >= (int32_t)pdMS_TO_TICKS(5000)) {
            status_line(rx_window, 5);
            rx_window = 0;
            t_status = xTaskGetTickCount();
            if (!connected()) {
                ESP_LOGW(TAG, "link lost; reconnecting (the sender waits)");
                ensure_connected();
            }
        }
    }
    ESP_LOGI(TAG, "track done");
}

void app_main(void)
{
    usb_serial_jtag_driver_config_t ucfg = {.tx_buffer_size = 1024, .rx_buffer_size = RX_RING};
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&ucfg));
    usb_serial_jtag_vfs_use_driver();

    softbr_a2dp_config_t cfg = SOFTBR_A2DP_CONFIG_DEFAULT();
    cfg.device_name = "BareTooth wav";
    const esp_err_t err = softbr_a2dp_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "softbr_a2dp_init: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "backend: %s", softbr_a2dp_backend());
    softbr_a2dp_set_event_cb(on_event, NULL);

    uint8_t hdr[16];
    for (;;) {
        ensure_connected();
        printf("A2DP_WAV READY\n");
        /* header search: slide one byte at a time until the magic lines up */
        if (!read_exact(hdr, 4, 2000)) {
            continue;
        }
        while (memcmp(hdr, "SBRW", 4) != 0) {
            memmove(hdr, hdr + 1, 3);
            if (!read_exact(hdr + 3, 1, 2000)) {
                break;
            }
        }
        if (memcmp(hdr, "SBRW", 4) != 0 || !read_exact(hdr + 4, 12, 2000)) {
            continue;
        }
        const uint32_t rate = rd32(hdr + 4);
        const int ch = hdr[8] | (hdr[9] << 8);
        const uint32_t bytes = rd32(hdr + 12);
        if (rate < 8000 || rate > 96000 || (ch != 1 && ch != 2)) {
            ESP_LOGW(TAG, "bad header: %lu Hz %d ch", (unsigned long)rate, ch);
            continue;
        }
        s_paused = false;
        play_track(rate, ch, bytes);
    }
}
