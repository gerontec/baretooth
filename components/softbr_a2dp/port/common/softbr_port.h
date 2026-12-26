/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * What every chip port provides. The Classic host (third_party/softbr/p4_bt_classic) talks H4 through the
 * esp_hosted_cyberdeck_* calls (esp_hosted_cyberdeck.h); a port implements those in-process on top of the Soft-BR
 * engine (third_party/softbr/br_ll) and that chip's radio, plus the functions below.
 *
 *   port/esp32c6  the C6's BLE controller (libble_app.a) with one link-time hook; engine inside its LL task
 *   port/rwbt     the C3's and the S3's BLE controller (RivieraWaves core, libbtdm_app.a + ROM); engine in a task
 *                 of the port, items through the controller's arbiter
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* SOFTBR_HEAP_PROBE: print the internal heap at each start-up stage, to size a host's memory budget. */
#ifdef SOFTBR_HEAP_PROBE
#include <stdio.h>
#include "esp_heap_caps.h"
#define SOFTBR_HEAP(what)                                                                       \
    printf("softbr heap %s: %u free, %u largest\n", (what),                                    \
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),                              \
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL))
#else
#define SOFTBR_HEAP(what) do { } while (0)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the BLE controller and Soft-BR and registers the in-process HCI path. nvs_flash_init() has run.
 * ESP_OK: the host can be started. ESP_ERR_NOT_SUPPORTED: this chip's radio path is not working yet. */
esp_err_t softbr_port_start(void);

/* Short name of the port and what it runs on, e.g. "esp32c6 libble_app hook". */
const char *softbr_port_name(void);

typedef struct {
    uint32_t h2c;       /* H4 packets from the host taken by Soft-BR */
    uint32_t h2c_fail;  /* H4 packets from the host dropped */
    uint32_t c2h;       /* H4 packets delivered to the host */
    uint32_t radio_tx;  /* radio items: transmissions that went out */
    uint32_t radio_rx;  /* radio items: receive windows that ran */
    uint32_t radio_skip;/* radio items the controller skipped or refused */
    uint32_t radio_err; /* baseband errors (counted, not fatal) */
    uint32_t radio_reabort; /* C3/S3: aborts repeated because an item was still on air (it started late) */
    uint32_t radio_unstuck;  /* C3/S3: queued items that never started and were taken out (interrupts were off too long) */
    uint32_t radio_err_bits; /* C3/S3: baseband error status bits seen (ORed); C6: 0 */
    uint32_t radio_rx_desc;  /* C3/S3: RX descriptors the baseband filled (any packet heard); C6: 0 */
    uint32_t radio_rx_sync;  /* C3/S3: RX windows that matched the sync word; C6: 0 */
    uint32_t radio_rx_long;  /* C3/S3: RX windows for 3-slot packets as the central (correlator one byte on); C6: 0 */
    uint32_t radio_direct;       /* C3/S3: pairs of the central queued past the arbiter; C6: 0 */
    uint32_t radio_rx_long_sync; /* C3/S3: of them, with a packet; C6: 0 */
} softbr_port_stats_t;
void softbr_port_get_stats(softbr_port_stats_t *out);
/* Local change (M3): the engine's fast_pick knob (default on), applied by its task; for A/B tests. */
void softbr_port_set_fast_pick(bool on);

#ifdef __cplusplus
}
#endif
