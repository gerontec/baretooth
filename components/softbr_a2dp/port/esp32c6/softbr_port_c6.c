/* SPDX-License-Identifier: AGPL-3.0-or-later AND Apache-2.0 */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * ESP32-C6 radio port for softbr_a2dp (Classic only, no LE Audio CIS).
 * The in-process HCI replaces esp_hosted's slave_bt.c and hci_stub_drv.c of the upstream two-chip setup, with the
 * same routing: host packets go to Soft-BR first, else to the BLE controller over VHCI.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "br_c6.h"
#include "esp_app_desc.h"
#include "esp_bt.h"
#include "esp_hosted.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "softbr_port.h"

static const char *TAG = "softbr_c6";

#define MAX_RX_CBS 2
static esp_hosted_cyberdeck_hci_rx_cb_t s_rx_cb[MAX_RX_CBS];
static esp_hosted_cyberdeck_hci_rx_cb_t s_rx_main;
static portMUX_TYPE s_cb_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_tx_mtx;
static bool s_up;

static uint32_t s_h2c;
static uint32_t s_h2c_fail;
static uint32_t s_c2h;

/* ---- controller side -> host ---- */

int slave_bt_send_to_host(const uint8_t *h4, uint16_t len)
{
    esp_hosted_cyberdeck_hci_rx_cb_t cbs[MAX_RX_CBS];
    esp_hosted_cyberdeck_hci_rx_cb_t main_cb;
    portENTER_CRITICAL(&s_cb_mux);
    memcpy(cbs, s_rx_cb, sizeof(cbs));
    main_cb = s_rx_main;
    portEXIT_CRITICAL(&s_cb_mux);
    for (int i = 0; i < MAX_RX_CBS; i++) {
        if (cbs[i]) {
            cbs[i](h4, len);
        }
    }
    if (main_cb) {
        main_cb(h4, len);
    }
    __atomic_fetch_add(&s_c2h, 1u, __ATOMIC_RELAXED);
    return 0;
}

static int host_rcv_pkt(uint8_t *data, uint16_t len)
{
    if (br_c6_c2h(data, len)) {
        return 0;
    }
    return slave_bt_send_to_host(data, len);
}

static void controller_rcv_pkt_ready(void)
{
}

static esp_vhci_host_callback_t s_vhci_cb = {
    .notify_host_send_available = controller_rcv_pkt_ready,
    .notify_host_recv = host_rcv_pkt,
};

/* ---- host -> controller side (the receive callbacks adapted from esp_hosted, see NOTICE) ---- */

esp_err_t esp_hosted_cyberdeck_add_hci_rx_cb(esp_hosted_cyberdeck_hci_rx_cb_t cb)
{
    if (!cb) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_ERR_NO_MEM;
    portENTER_CRITICAL(&s_cb_mux);
    for (int i = 0; i < MAX_RX_CBS; i++) {
        if (s_rx_cb[i] == cb) {
            err = ESP_OK;
            break;
        }
    }
    for (int i = 0; err != ESP_OK && i < MAX_RX_CBS; i++) {
        if (s_rx_cb[i] == NULL) {
            s_rx_cb[i] = cb;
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
        if (s_rx_cb[i] == cb) {
            s_rx_cb[i] = NULL;
        }
    }
    portEXIT_CRITICAL(&s_cb_mux);
}

void esp_hosted_cyberdeck_set_hci_rx_cb(esp_hosted_cyberdeck_hci_rx_cb_t cb)
{
    portENTER_CRITICAL(&s_cb_mux);
    s_rx_main = cb;
    portEXIT_CRITICAL(&s_cb_mux);
}

int esp_hosted_cyberdeck_hci_tx(const uint8_t *data, uint16_t len)
{
    if (!data || len < 2 || !s_up) {
        __atomic_fetch_add(&s_h2c_fail, 1u, __ATOMIC_RELAXED);
        return ESP_FAIL;
    }
    xSemaphoreTake(s_tx_mtx, portMAX_DELAY);
    if (br_c6_h2c(data, len)) {
        xSemaphoreGive(s_tx_mtx);
        __atomic_fetch_add(&s_h2c, 1u, __ATOMIC_RELAXED);
        return 0;
    }
    /* esp_vhci_host_send_packet takes a non-const buffer. */
    static uint8_t buf[264];
    uint8_t *p = buf;
    if (len > sizeof(buf)) {
        p = malloc(len);
        if (!p) {
            xSemaphoreGive(s_tx_mtx);
            __atomic_fetch_add(&s_h2c_fail, 1u, __ATOMIC_RELAXED);
            return ESP_FAIL;
        }
    }
    memcpy(p, data, len);
    esp_vhci_host_send_packet(p, len);
    if (p != buf) {
        free(p);
    }
    xSemaphoreGive(s_tx_mtx);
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
    unsigned a = 0, b = 0, c = 0;
    sscanf(esp_app_get_description()->version, "%u.%u.%u", &a, &b, &c);
    ver_info->major1 = a;
    ver_info->minor1 = b;
    ver_info->patch1 = c;
    return ESP_OK;
}

/* ---- softbr_port interface ---- */

esp_err_t softbr_port_start(void)
{
    if (s_up) {
        return ESP_OK;
    }
    if (!s_tx_mtx) {
        s_tx_mtx = xSemaphoreCreateMutex();
        if (!s_tx_mtx) {
            return ESP_ERR_NO_MEM;
        }
    }
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_BT) == ESP_OK) {
        ESP_LOGI(TAG, "BT MAC %02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "controller init: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "controller enable: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_vhci_host_register_callback(&s_vhci_cb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "VHCI callback: %s", esp_err_to_name(err));
        return err;
    }
    if (br_c6_init() != 0) {
        ESP_LOGE(TAG, "Soft-BR did not start (crash guard or memory)");
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_up = true;
    return ESP_OK;
}

const char *softbr_port_name(void)
{
    return "esp32c6 libble_app hook";
}

void softbr_port_set_fast_pick(bool on)
{
    br_c6_set_fast_pick(on);
}

void softbr_port_get_stats(softbr_port_stats_t *out)
{
    if (!out) {
        return;
    }
    br_c6_radio_stats_t rs;
    memset(&rs, 0, sizeof(rs));
    br_c6_radio_get_stats(&rs);

    out->h2c = __atomic_load_n(&s_h2c, __ATOMIC_RELAXED);
    out->h2c_fail = __atomic_load_n(&s_h2c_fail, __ATOMIC_RELAXED);
    out->c2h = __atomic_load_n(&s_c2h, __ATOMIC_RELAXED);
    out->radio_tx = rs.tx_done;
    out->radio_rx = rs.rx_done;
    out->radio_skip = rs.skipped + rs.insert_fail + rs.insert_late;
    out->radio_err = rs.rx_overrun + rs.retired;
    out->radio_reabort = 0u;
    out->radio_err_bits = 0u;
    out->radio_rx_desc = 0u;
    out->radio_rx_sync = 0u;
    out->radio_rx_long = 0u;
    out->radio_direct       = 0u;
    out->radio_rx_long_sync = 0u;
}
