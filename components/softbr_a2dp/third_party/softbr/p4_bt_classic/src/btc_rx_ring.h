/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Byte ring of variable-length HCI packets from the controller to the host event task.
 *
 * Each item is stored as a 2-byte little-endian length followed by its payload, wrapping at the end of the buffer.
 * Plain data and inline functions, no locking and no allocation: the caller locks around put and get.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *buf;
    uint32_t size, r, w, used;
    uint16_t items;
    uint32_t dropped;
} btc_rx_ring_t;

static inline void btc_rx_ring_init(btc_rx_ring_t *ring, uint8_t *buf, uint32_t size)
{
    ring->buf     = buf;
    ring->size    = size;
    ring->r       = 0u;
    ring->w       = 0u;
    ring->used    = 0u;
    ring->items   = 0u;
    ring->dropped = 0u;
}

static inline void btc_rx_ring_clear(btc_rx_ring_t *ring)
{
    ring->r     = 0u;
    ring->w     = 0u;
    ring->used  = 0u;
    ring->items = 0u;
}

/* Appends one item (2-byte length + data). All or nothing: when full, increments dropped and changes nothing else. */
static inline bool btc_rx_ring_put(btc_rx_ring_t *ring, const uint8_t *data, uint16_t len)
{
    if (len == 0u || data == NULL) {
        return false;
    }
    const uint32_t need = (uint32_t)len + 2u;
    if (ring->buf == NULL || need > ring->size - ring->used || ring->items == 0xFFFFu) {
        ring->dropped++;
        return false;
    }
    const uint32_t size = ring->size;
    uint8_t *buf = ring->buf;
    uint32_t w = ring->w;
    buf[w] = (uint8_t)(len & 0xFFu);
    if (++w == size) {
        w = 0u;
    }
    buf[w] = (uint8_t)(len >> 8);
    if (++w == size) {
        w = 0u;
    }
    const uint32_t tail = size - w;
    if (len <= tail) {
        memcpy(buf + w, data, len);
        w += len;
        if (w == size) {
            w = 0u;
        }
    } else {
        memcpy(buf + w, data, tail);
        memcpy(buf, data + tail, len - tail);
        w = len - tail;
    }
    ring->w = w;
    ring->used += need;
    ring->items++;
    return true;
}

/* Copies out and removes the oldest item, returning its length (0 when empty). An item longer than out_size is
 * removed, counted in dropped and returns 0. */
static inline uint16_t btc_rx_ring_get(btc_rx_ring_t *ring, uint8_t *out, uint16_t out_size)
{
    if (ring->items == 0u) {
        return 0u;
    }
    const uint32_t size = ring->size;
    const uint8_t *buf = ring->buf;
    uint32_t r = ring->r;
    const uint8_t lo = buf[r];
    if (++r == size) {
        r = 0u;
    }
    const uint8_t hi = buf[r];
    if (++r == size) {
        r = 0u;
    }
    const uint16_t len = (uint16_t)((uint16_t)lo | (uint16_t)((uint16_t)hi << 8));
    const uint32_t tail = size - r;
    const bool fits = (len <= out_size) && (out != NULL);
    if (len <= tail) {
        if (fits) {
            memcpy(out, buf + r, len);
        }
        r += len;
        if (r == size) {
            r = 0u;
        }
    } else {
        if (fits) {
            memcpy(out, buf + r, tail);
            memcpy(out + tail, buf, len - tail);
        }
        r = len - tail;
    }
    ring->r = r;
    ring->used -= (uint32_t)len + 2u;
    ring->items--;
    if (!fits) {
        ring->dropped++;
        return 0u;
    }
    return len;
}

#ifdef __cplusplus
}
#endif
