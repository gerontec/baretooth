/* SPDX-License-Identifier: AGPL-3.0-or-later AND Apache-2.0 */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Radio port for the ESP32-C3 and ESP32-S3: their BLE controller is the RivieraWaves core (ROM + libbtdm_app.a).
 * Soft-BR items go through the controller's own arbiter as DTM test-format events (br_c3_radio.c). The engine runs
 * in a task of this port ("softbr_rw"): host packets come through a queue, radio events and timers through
 * br_c3_radio_poll, engine output goes straight to the host's receive callbacks.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "br_c3_radio.h"
#include "br_engine.h"
#include "esp_bt.h"
#include "esp_heap_caps.h"
#include "esp_hosted.h"
#include "esp_hosted_cyberdeck.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "softbr_port.h"
#include "softbr_features.h"

static const char *TAG = "softbr_rw";

#define H2C_Q_LEN   16
#ifndef SOFTBR_RW_ENG_STACK
#define SOFTBR_RW_ENG_STACK 6144
#endif
#define MAX_RX_CBS  4
#define ENG_PRIO    (configMAX_PRIORITIES - 3)

typedef struct {
    uint8_t *buf;
    uint16_t len;
} h2c_item_t;

/* The engine's storage, allocated at start: a static buffer cost its RAM in every build that links the library,
 * even when nothing ever starts it. */
static void *s_eng_mem;
static br_engine_t *s_eng;
static QueueHandle_t s_h2c_q;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_init_sem;
static volatile esp_err_t s_init_err;
static portMUX_TYPE s_cb_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_hosted_cyberdeck_hci_rx_cb_t s_rx_cbs[MAX_RX_CBS];
static esp_hosted_cyberdeck_hci_rx_cb_t s_main_cb;
static volatile bool s_up;
static softbr_port_stats_t s_stats;
static volatile bool s_fast_pick_req = true; /* softbr_port_set_fast_pick; the engine task applies it */

static void to_host(void *ctx, const uint8_t *h4, uint16_t len)
{
    (void)ctx;
    s_stats.c2h++;
    esp_hosted_cyberdeck_hci_rx_cb_t cbs[MAX_RX_CBS];
    esp_hosted_cyberdeck_hci_rx_cb_t main_cb;
    portENTER_CRITICAL(&s_cb_mux);
    memcpy(cbs, s_rx_cbs, sizeof(cbs));
    main_cb = s_main_cb;
    portEXIT_CRITICAL(&s_cb_mux);
    for (int i = 0; i < MAX_RX_CBS; i++) {
        if (cbs[i]) {
            cbs[i](h4, len);
        }
    }
    if (main_cb) {
        main_cb(h4, len);
    }
}

static void eng_task(void *arg)
{
    (void)arg;
    /* Run br_c3_radio_init on this task's core so the gptimer ISR shares the BT controller's core on dual-core S3. */
    if (br_c3_radio_init() != 0) {
        s_init_err = ESP_ERR_NOT_SUPPORTED;
        s_task = NULL;
        xSemaphoreGive(s_init_sem);
        vTaskDelete(NULL);
        return;
    }
    br_c3_radio_set_arbiter(true);
    br_c3_radio_set_rx_prio0(false);
    br_c3_radio_set_lead(br_c3_radio_min_lead_us(), false);

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_BT);
    br_platform_ops_t ops;
    br_c3_radio_fill_ops(&ops);
    s_eng = br_engine_init(s_eng_mem, br_engine_storage_size(), &ops, mac);
    if (!s_eng) {
        ESP_LOGE(TAG, "engine needs %u B", (unsigned)br_engine_storage_size());
        s_init_err = ESP_ERR_NO_MEM;
        s_task = NULL;
        xSemaphoreGive(s_init_sem);
        vTaskDelete(NULL);
        return;
    }
    br_c3_radio_attach(s_eng, to_host, NULL);
    s_init_err = ESP_OK;
    xSemaphoreGive(s_init_sem);

    bool fast_pick = true;
    for (;;) {
        if (s_fast_pick_req != fast_pick) {
            fast_pick = s_fast_pick_req;
            br_engine_set_fast_pick(s_eng, fast_pick);
        }
        h2c_item_t it;
        while (xQueueReceive(s_h2c_q, &it, 0) == pdTRUE) {
            if (br_engine_hci_from_host(s_eng, it.buf, it.len)) {
                s_stats.h2c++;
            } else {
                s_stats.h2c_fail++;
                if (it.len >= 4u && it.buf[0] == 0x01u) {
                    const uint8_t evt[7] = {0x04u, 0x0Eu, 0x04u, 0x01u, it.buf[1], it.buf[2], 0x01u};
                    to_host(NULL, evt, sizeof(evt));
                }
            }
            free(it.buf);
        }
        br_c3_radio_poll(1u);
    }
}

#ifdef SOFTBR_TEST_STALL_US
#include "esp_random.h"
#include "esp_rom_sys.h"
/* idf.py ... -DSOFTBR_TEST_STALL_US=<n>: interrupts off for up to n us about 300 times a second, as an application might */
static void stall_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(1 + (esp_random() & 3u));
        esp_rom_delay_us(esp_random() % 900u);
        portDISABLE_INTERRUPTS();
        esp_rom_delay_us(esp_random() % (SOFTBR_TEST_STALL_US));
        portENABLE_INTERRUPTS();
    }
}
#endif

esp_err_t softbr_port_start(void)
{
    if (s_up) {
        return ESP_OK;
    }
    SOFTBR_HEAP("port start");
#ifdef SOFTBR_TEST_STALL_US
    xTaskCreate(stall_task, "stall", 2048, NULL, configMAX_PRIORITIES - 2, NULL);
#endif
    if (!s_eng_mem) {
        s_eng_mem = heap_caps_aligned_alloc(8, br_engine_storage_size(), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_eng_mem) {
            ESP_LOGE(TAG, "engine needs %u B", (unsigned)br_engine_storage_size());
            return ESP_ERR_NO_MEM;
        }
    }

    bool bt_inited = false;
    bool bt_enabled = false;
    esp_bt_controller_status_t st = esp_bt_controller_get_status();
    if (st == ESP_BT_CONTROLLER_STATUS_IDLE) {
        esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
        /* nothing here uses BLE, and the application cannot meanwhile: room for one activity (828 bytes and more each), the
         * smallest list of heard advertisers, none for mesh, and no BLE 5. 7.5 KB less than with ESP-IDF's default
         * settings, 9 KB where those have the mesh filter on (Arduino) */
        cfg.ble_max_act         = 1;
        cfg.normal_adv_size     = 10;
        cfg.scan_duplicate_mode = 0;
        cfg.mesh_adv_size       = 0;
        cfg.ble_50_feat_supp    = false;
        esp_err_t err = esp_bt_controller_init(&cfg);
        if (err != ESP_OK) {
            return err;
        }
        bt_inited = true;
        st = ESP_BT_CONTROLLER_STATUS_INITED;
        SOFTBR_HEAP("controller init");
    }
    if (st == ESP_BT_CONTROLLER_STATUS_INITED) {
        esp_err_t err = esp_bt_controller_enable(ESP_BT_MODE_BLE);
        if (err != ESP_OK) {
            if (bt_inited) {
                esp_bt_controller_deinit();
            }
            return err;
        }
        bt_enabled = true;
        SOFTBR_HEAP("controller enable");
    }

    if (!s_h2c_q) {
        s_h2c_q = xQueueCreate(H2C_Q_LEN, sizeof(h2c_item_t));
        if (!s_h2c_q) {
            if (bt_enabled) {
                esp_bt_controller_disable();
            }
            if (bt_inited) {
                esp_bt_controller_deinit();
            }
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_init_sem) {
        s_init_sem = xSemaphoreCreateBinary();
        if (!s_init_sem) {
            vQueueDelete(s_h2c_q);
            s_h2c_q = NULL;
            if (bt_enabled) {
                esp_bt_controller_disable();
            }
            if (bt_inited) {
                esp_bt_controller_deinit();
            }
            return ESP_ERR_NO_MEM;
        }
    }

    if (!s_task) {
        xSemaphoreTake(s_init_sem, 0);
        s_init_err = ESP_ERR_TIMEOUT;
#if !defined(CONFIG_FREERTOS_UNICORE) && defined(CONFIG_BT_CTRL_PINNED_TO_CORE)
        const BaseType_t core = CONFIG_BT_CTRL_PINNED_TO_CORE;
#else
        const BaseType_t core = tskNO_AFFINITY;
#endif
        if (xTaskCreatePinnedToCore(eng_task, "softbr_rw", SOFTBR_RW_ENG_STACK, NULL, ENG_PRIO, &s_task, core) != pdPASS) {
            s_task = NULL;
            vSemaphoreDelete(s_init_sem);
            s_init_sem = NULL;
            vQueueDelete(s_h2c_q);
            s_h2c_q = NULL;
            if (bt_enabled) {
                esp_bt_controller_disable();
            }
            if (bt_inited) {
                esp_bt_controller_deinit();
            }
            return ESP_ERR_NO_MEM;
        }
    }

    if (xSemaphoreTake(s_init_sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGE(TAG, "radio init timed out");
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t res = s_init_err;
    vSemaphoreDelete(s_init_sem);
    s_init_sem = NULL;
    if (res != ESP_OK) {
        vQueueDelete(s_h2c_q);
        s_h2c_q = NULL;
        if (res == ESP_ERR_NOT_SUPPORTED) {
            if (bt_enabled) {
                esp_bt_controller_disable();
            }
            if (bt_inited) {
                esp_bt_controller_deinit();
            }
        }
        return res;
    }
    s_up = true;
    SOFTBR_HEAP("port up");
    ESP_LOGI(TAG, "up (%s)", softbr_port_name());
    return ESP_OK;
}

#if SOFTBR_WITH_INCOMING
/* The peripheral role's counters (engine and radio), for a log; read without a lock, a diagnostic. */
size_t br_c3_peripheral_text(char *out, size_t size)
{
    br_slave_diag_t d;
    memset(&d, 0, sizeof(d));
    if (s_eng) {
        br_engine_get_slave_diag(s_eng, &d);
    }
    const int n = snprintf(out, size,
        "inquiry heard %lu answered %lu (names %lu, refused %lu) | page heard %lu answered %lu late %lu fhs %lu links %lu | exchanges %lu heard %lu "
        "(3-slot %lu) replies %lu (3-slot %lu, data %lu, late %lu, skipped %lu) lost %lu dt %ld..%ld switches %lu (slot after long ones %lu, short %lu) build "
        "%lu us | halves: windows %lu/%lu heard %lu/%lu, longest miss %lu, phase steps %lu | key streams made after the header %lu, in the interrupt %lu | ",
        (unsigned long)d.inq_heard, (unsigned long)d.inq_answered, (unsigned long)d.eir_sent,
        (unsigned long)d.eir_refused, (unsigned long)d.ids_heard,
        (unsigned long)d.ids_answered, (unsigned long)d.answers_late, (unsigned long)d.fhs_heard, (unsigned long)d.links,
        (unsigned long)d.exchanges, (unsigned long)d.heard, (unsigned long)d.heard_3slot, (unsigned long)d.replies,
        (unsigned long)d.replies_3slot, (unsigned long)d.replies_data, (unsigned long)d.replies_late,
        (unsigned long)d.replies_skipped, (unsigned long)d.reports_lost, (long)d.t_min_us, (long)d.t_max_us,
        (unsigned long)d.mode_switches, (unsigned long)d.slot_steps[1], (unsigned long)d.slot_steps[0], (unsigned long)d.build_us, (unsigned long)d.win_half[0],
        (unsigned long)d.win_half[1], (unsigned long)d.heard_half[0], (unsigned long)d.heard_half[1],
        (unsigned long)d.miss_run_max, (unsigned long)d.phase_steps, (unsigned long)d.more_task, (unsigned long)d.more_isr);
    if (n < 0 || (size_t)n >= size) {
        return n < 0 ? 0u : size - 1u;
    }
    size_t len = (size_t)n;
    const uint32_t *gh = d.gap_heard, *gm = d.gap_miss, *gp = d.gap_pkts;
    const int g = snprintf(out + len, size - len, "gaps after heard %lu %lu %lu %lu %lu %lu %lu %lu, after empty %lu %lu %lu "
                           "%lu %lu %lu %lu %lu, packet to packet %lu %lu %lu %lu %lu %lu %lu %lu | ",
                           (unsigned long)gh[0], (unsigned long)gh[1], (unsigned long)gh[2], (unsigned long)gh[3],
                           (unsigned long)gh[4], (unsigned long)gh[5], (unsigned long)gh[6], (unsigned long)gh[7],
                           (unsigned long)gm[0], (unsigned long)gm[1], (unsigned long)gm[2], (unsigned long)gm[3],
                           (unsigned long)gm[4], (unsigned long)gm[5], (unsigned long)gm[6], (unsigned long)gm[7],
                           (unsigned long)gp[0], (unsigned long)gp[1], (unsigned long)gp[2], (unsigned long)gp[3],
                           (unsigned long)gp[4], (unsigned long)gp[5], (unsigned long)gp[6], (unsigned long)gp[7]);
    if (g > 0 && (size_t)g < size - len) {
        len += (size_t)g;
    }
    br_switch_diag_t sw;
    memset(&sw, 0, sizeof(sw));
    if (s_eng) {
        br_engine_get_switch_diag(s_eng, &sw);
    }
    if (sw.armed != 0u) {
        const int m = snprintf(out + len, size - len, "role switch: agreed %u done %u failed %u, FHS sent %u heard %u, "
                               "POLLs %u, role %s | ", sw.armed, sw.done, sw.failed, sw.fhs_tx, sw.fhs_rx, sw.polls,
                               sw.last_role ? "peripheral" : "central");
        if (m > 0 && (size_t)m < size - len) {
            len += (size_t)m;
        }
    }
    return len + br_c3_radio_reply_text(out + len, size - len);
}
#endif

void softbr_port_set_fast_pick(bool on)
{
    s_fast_pick_req = on;
}

const char *softbr_port_name(void)
{
#if CONFIG_IDF_TARGET_ESP32S3
    return "esp32s3 rwbt arbiter";
#else
    return "esp32c3 rwbt arbiter";
#endif
}

void softbr_port_get_stats(softbr_port_stats_t *out)
{
    *out = s_stats;
    br_c3_stats_t rs;
    br_c3_radio_get_stats(&rs);
    out->radio_tx = rs.tx_eof;
    out->radio_rx = rs.rx_eof;
    out->radio_skip = rs.tx_skip + rs.rx_skip + rs.arb_cancelled + rs.arb_refused + rs.push_late + rs.pairs_crowded;
    out->radio_direct = rs.pairs_direct;
    uint32_t errs, or_bits;
    br_c3_radio_errors(&errs, &or_bits, false);
    out->radio_err = errs;
    out->radio_reabort = br_c3_radio_end_reaborts();
    out->radio_unstuck = rs.ring_unstuck;
    out->radio_err_bits = or_bits;
    out->radio_rx_desc = rs.rx_descs_seen;
    out->radio_rx_sync = rs.rx_sync_hits;
    out->radio_rx_long = rs.rx_long;
    out->radio_rx_long_sync = rs.rx_long_sync;
}

/* The three receive callback functions are adapted from esp_hosted, see NOTICE. */
void esp_hosted_cyberdeck_set_hci_rx_cb(esp_hosted_cyberdeck_hci_rx_cb_t cb)
{
    portENTER_CRITICAL(&s_cb_mux);
    s_main_cb = cb;
    portEXIT_CRITICAL(&s_cb_mux);
}

esp_err_t esp_hosted_cyberdeck_add_hci_rx_cb(esp_hosted_cyberdeck_hci_rx_cb_t cb)
{
    if (!cb) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_ERR_NO_MEM;
    portENTER_CRITICAL(&s_cb_mux);
    for (int i = 0; i < MAX_RX_CBS; i++) {
        if (s_rx_cbs[i] == cb) {
            err = ESP_OK;
            break;
        }
    }
    for (int i = 0; err != ESP_OK && i < MAX_RX_CBS; i++) {
        if (!s_rx_cbs[i]) {
            s_rx_cbs[i] = cb;
            err = ESP_OK;
        }
    }
    portEXIT_CRITICAL(&s_cb_mux);
    return err;
}

void esp_hosted_cyberdeck_remove_hci_rx_cb(esp_hosted_cyberdeck_hci_rx_cb_t cb)
{
    portENTER_CRITICAL(&s_cb_mux);
    for (int i = 0; i < MAX_RX_CBS; i++) {
        if (s_rx_cbs[i] == cb) {
            s_rx_cbs[i] = NULL;
        }
    }
    portEXIT_CRITICAL(&s_cb_mux);
}

int esp_hosted_cyberdeck_hci_tx(const uint8_t *data, uint16_t len)
{
    if (!s_up || !data || len == 0u) {
        s_stats.h2c_fail++;
        return -1;
    }
    h2c_item_t it = {.buf = malloc(len), .len = len};
    if (!it.buf) {
        s_stats.h2c_fail++;
        return -1;
    }
    memcpy(it.buf, data, len);
    if (xQueueSend(s_h2c_q, &it, pdMS_TO_TICKS(100)) != pdTRUE) {
        free(it.buf);
        s_stats.h2c_fail++;
        return -1;
    }
    xTaskNotifyGive(s_task);
    return 0;
}

esp_err_t esp_hosted_cyberdeck_connect(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return s_up ? ESP_OK : ESP_ERR_INVALID_STATE;
}

bool esp_hosted_cyberdeck_transport_up(void)
{
    return s_up;
}

esp_err_t esp_hosted_get_coprocessor_fwversion(esp_hosted_coprocessor_fwver_t *ver_info)
{
    if (!ver_info) {
        return ESP_ERR_INVALID_ARG;
    }
    ver_info->major1 = 1;
    ver_info->minor1 = 5;
    ver_info->patch1 = 0;
    return ESP_OK;
}
