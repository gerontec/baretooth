/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Bond store: RAM cache + on-demand NVS flush task. The host calls get/set/erase from its own tasks; NVS writes
 * happen only in a flush task started on a change and deleted once nothing is dirty (adapted from our own earlier
 * LE Audio bond store, that part removed).
 */
#include "sbr_store.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "kv_cache.h"
#include "softbr_features.h"
#include "nvs.h"

static const char *TAG = "softbr_a2dp";
#define NS "softbr_a2dp"

#ifndef SBR_STORE_STACK
#define SBR_STORE_STACK 3072
#endif

static kv_cache_t s_cache;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_ready;               /* sbr_store_init succeeded (s_mux) */
static bool s_running;             /* a flush task is starting or running (s_mux) */
static SemaphoreHandle_t s_idle;   /* given by the flush task when nothing is dirty */
static SemaphoreHandle_t s_wake;   /* given on a change or sync to wake a retrying flush task */

/* One slot copied out of the cache for writing: static, the flush task is the only user. */
static kv_slot_t s_out;

static void flush_task(void *arg);

static bool start_flush_task(void)
{
    /* NVS writes stall the CPU while flash is erased/written (cache disabled): lowest useful priority. */
    if (xTaskCreate(flush_task, "sbr_store", SBR_STORE_STACK, NULL, 2, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_mux);
        s_running = false;
        portEXIT_CRITICAL(&s_mux);
        ESP_LOGW(TAG, "no memory for NVS flush task; change stays in RAM");
        return false;
    }
    return true;
}

static int kv_get(void *ctx, const char *key, uint8_t *buf, size_t buf_size, size_t *out_len)
{
    (void)ctx;
    portENTER_CRITICAL(&s_mux);
    const int rc = kv_cache_get(&s_cache, key, buf, buf_size, out_len);
    portEXIT_CRITICAL(&s_mux);
    return rc;
}

static int kv_set(void *ctx, const char *key, const uint8_t *val, size_t len)
{
    (void)ctx;
    bool start = false;
    bool wake = false;
    portENTER_CRITICAL(&s_mux);
    const int rc = kv_cache_set(&s_cache, key, val, len);
    if (rc == KV_OK && s_ready) {
        if (!s_running) {
            s_running = true;
            start = true;
        } else {
            wake = true;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    if (start) {
        (void)start_flush_task();
    } else if (wake) {
        xSemaphoreGive(s_wake);
    }
    return rc;
}

static int kv_erase(void *ctx, const char *key)
{
    (void)ctx;
    bool start = false;
    bool wake = false;
    portENTER_CRITICAL(&s_mux);
    const int rc = kv_cache_erase(&s_cache, key);
    if (rc == KV_OK && s_ready) {
        if (!s_running) {
            s_running = true;
            start = true;
        } else {
            wake = true;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    if (start) {
        (void)start_flush_task();
    } else if (wake) {
        xSemaphoreGive(s_wake);
    }
    return rc;
}

bt_classic_kv_t sbr_store_kv(void)
{
    bt_classic_kv_t kv = {.get = kv_get, .set = kv_set, .erase = kv_erase, .ctx = NULL};
    return kv;
}

static esp_err_t write_one(const kv_slot_t *s)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (s->state == KV_SLOT_DIRTY_SET) {
        err = nvs_set_blob(h, s->key, s->val, s->len);
    } else {
        err = nvs_erase_key(h, s->key);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void flush_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* Drain any earlier wake before snapshotting the cache so a change made afterwards still cuts a 5 s retry. */
        xSemaphoreTake(s_wake, 0);

        int i;
        portENTER_CRITICAL(&s_mux);
        i = kv_cache_next_dirty(&s_cache);
        if (i >= 0) {
            s_out = s_cache.slot[i];
        } else {
            s_running = false;
        }
        portEXIT_CRITICAL(&s_mux);
        if (i < 0) {
            xSemaphoreGive(s_idle);
            vTaskDelete(NULL);
            return;
        }
        const esp_err_t err = write_one(&s_out);
        memset(s_out.val, 0, sizeof(s_out.val)); /* link keys: no copy left in the static buffer */
        if (err == ESP_OK) {
            portENTER_CRITICAL(&s_mux);
            kv_cache_flushed(&s_cache, i, s_out.gen);
            portEXIT_CRITICAL(&s_mux);
            ESP_LOGI(TAG, "%s '%s' in NVS", s_out.state == KV_SLOT_DIRTY_SET ? "saved" : "erased", s_out.key);
        } else {
            ESP_LOGE(TAG, "NVS write of '%s' failed: %s (retry in 5 s)", s_out.key, esp_err_to_name(err));
            xSemaphoreTake(s_wake, pdMS_TO_TICKS(5000));
        }
    }
}

static void preload(void)
{
    nvs_iterator_t it = NULL;
    esp_err_t err = nvs_entry_find(NVS_DEFAULT_PART_NAME, NS, NVS_TYPE_BLOB, &it);
    static uint8_t buf[KV_CACHE_VAL_MAX]; /* init only */
    nvs_handle_t h;
    if (err != ESP_OK || nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        nvs_release_iterator(it);
        return;
    }
    while (err == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        size_t len = sizeof(buf);
        if (nvs_get_blob(h, info.key, buf, &len) == ESP_OK) {
            if (kv_cache_preload(&s_cache, info.key, buf, len) != KV_OK) {
                ESP_LOGW(TAG, "key '%s' (%u B) not cached", info.key, (unsigned)len);
            }
        }
        err = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    nvs_close(h);
    memset(buf, 0, sizeof(buf));
}

esp_err_t sbr_store_init(void)
{
    portENTER_CRITICAL(&s_mux);
    const bool already = s_ready;
    portEXIT_CRITICAL(&s_mux);
    if (already) {
        return ESP_OK;
    }
    if (!s_idle) {
        s_idle = xSemaphoreCreateBinary();
    }
    if (!s_wake) {
        s_wake = xSemaphoreCreateBinary();
    }
    if (!s_idle || !s_wake) {
        if (s_idle) {
            vSemaphoreDelete(s_idle);
            s_idle = NULL;
        }
        if (s_wake) {
            vSemaphoreDelete(s_wake);
            s_wake = NULL;
        }
        return ESP_ERR_NO_MEM;
    }
    kv_cache_init(&s_cache);
    preload();
    ESP_LOGI(TAG, "%d key(s) loaded from NVS", kv_cache_count(&s_cache));
    portENTER_CRITICAL(&s_mux);
    s_running = false;
    s_ready = true;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

bool sbr_store_sync(uint32_t timeout_ms)
{
    portENTER_CRITICAL(&s_mux);
    const bool ready = s_ready;
    portEXIT_CRITICAL(&s_mux);
    if (!ready) {
        return false;
    }
    const TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    bool took_idle = false;
    for (;;) {
        if (xSemaphoreTake(s_idle, 0) == pdTRUE) {
            took_idle = true;
        }
        bool start = false;
        bool wake = false;
        portENTER_CRITICAL(&s_mux);
        const int dirty = kv_cache_next_dirty(&s_cache);
        if (dirty >= 0) {
            if (!s_running) {
                s_running = true;
                start = true;
            } else {
                wake = true;
            }
        }
        portEXIT_CRITICAL(&s_mux);
        if (dirty < 0) {
            if (took_idle) {
                xSemaphoreGive(s_idle);
            }
            return true;
        }
        if (start) {
            if (!start_flush_task()) {
                return false;
            }
        } else if (wake) {
            xSemaphoreGive(s_wake);
        }
        const TickType_t now = xTaskGetTickCount();
        const int32_t rem = (int32_t)(end - now);
        if (rem <= 0) {
            return false;
        }
        took_idle = (xSemaphoreTake(s_idle, (TickType_t)rem) == pdTRUE);
    }
}
