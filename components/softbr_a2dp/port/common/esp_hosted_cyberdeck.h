/* SPDX-License-Identifier: AGPL-3.0-or-later AND Apache-2.0 */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The esp_hosted calls the Classic host (btc_host.cpp) uses, with the upstream project's signatures (its
 * esp_hosted_cyberdeck.h, commit 0fafdd42). On a single chip there is no SDIO transport: the radio port
 * (softbr_port_c6.c, softbr_port_rw.c) hands H4 packets to Soft-BR or the BLE controller directly.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* H4 packet (data[0] = 0x01 CMD, 0x02 ACL, 0x04 EVT, 0x05 ISO) from the controller side to a host. */
typedef void (*esp_hosted_cyberdeck_hci_rx_cb_t)(const uint8_t *data, uint32_t len);
/* The main receiver: called directly from the controller-side task (upstream: from its SDIO receive thread). */
void esp_hosted_cyberdeck_set_hci_rx_cb(esp_hosted_cyberdeck_hci_rx_cb_t cb);
/* Extra receivers (Classic host): called directly from the controller-side task. Must only copy and return. */
esp_err_t esp_hosted_cyberdeck_add_hci_rx_cb(esp_hosted_cyberdeck_hci_rx_cb_t cb);
void esp_hosted_cyberdeck_remove_hci_rx_cb(esp_hosted_cyberdeck_hci_rx_cb_t cb);
/* H4 packet from a host. 0 = accepted. */
int esp_hosted_cyberdeck_hci_tx(const uint8_t *data, uint16_t len);
/* Always up once the radio port started: the controller is in the same chip. */
esp_err_t esp_hosted_cyberdeck_connect(uint32_t timeout_ms);
bool esp_hosted_cyberdeck_transport_up(void);

#ifdef __cplusplus
}
#endif
