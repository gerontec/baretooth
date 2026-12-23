/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * RAM cache of a few small key/value blobs (the Classic host's bond list, "bt.classic_bond", <= 392 bytes).
 *
 * The host's bt_classic_kv_t callbacks run inside its worker tasks; upstream's rule (bt_classic.h) is that they
 * serve values from RAM and never touch flash. This cache is what they read and write. A separate task copies
 * dirty entries to NVS (sbr_store.c). Pure C, no locking (the caller locks).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KV_CACHE_SLOTS    4
#define KV_CACHE_KEY_MAX  15   /* NVS key length limit (NVS_KEY_NAME_MAX_SIZE - 1) */
#define KV_CACHE_VAL_MAX  400  /* >= BTC_BONDS_STORE_MAX (8 + 4 * 96 = 392) */

typedef enum {
    KV_SLOT_FREE = 0,
    KV_SLOT_CLEAN,          /* same as in flash */
    KV_SLOT_DIRTY_SET,      /* flash must get this value */
    KV_SLOT_DIRTY_ERASE,    /* flash must lose this key; the slot is free once that is done */
} kv_slot_state_t;

typedef struct {
    uint8_t  state;         /* kv_slot_state_t */
    char     key[KV_CACHE_KEY_MAX + 1];
    uint16_t len;
    uint8_t  val[KV_CACHE_VAL_MAX];
    uint32_t gen;           /* bumped on every change: a flush only cleans the generation it wrote */
} kv_slot_t;

typedef struct {
    kv_slot_t slot[KV_CACHE_SLOTS];
} kv_cache_t;

/* Return codes (0 = OK, as bt_classic_kv_t expects). */
#define KV_OK          0
#define KV_ERR_ARG    -1   /* NULL, empty or too-long key, value too long */
#define KV_ERR_FULL   -2   /* no free slot for a new key */
#define KV_ERR_NOKEY  -3

void kv_cache_init(kv_cache_t *c);
/* Put a value read from flash at start (state CLEAN). */
int kv_cache_preload(kv_cache_t *c, const char *key, const uint8_t *val, size_t len);
/* bt_classic_kv_t.get: copies min(len, buf_size) bytes; *out_len = the full length. */
int kv_cache_get(const kv_cache_t *c, const char *key, uint8_t *buf, size_t buf_size, size_t *out_len);
int kv_cache_set(kv_cache_t *c, const char *key, const uint8_t *val, size_t len);
int kv_cache_erase(kv_cache_t *c, const char *key);
/* Index of a dirty slot, or -1. The flusher copies it (key, state, value, gen) under the lock, writes flash
 * without the lock, then calls kv_cache_flushed() under the lock with the gen it wrote. */
int kv_cache_next_dirty(const kv_cache_t *c);
/* Marks slot i clean (or frees it after an erase) if it was not changed again since gen. */
void kv_cache_flushed(kv_cache_t *c, int i, uint32_t gen);
/* Number of slots holding a value (CLEAN or DIRTY_SET). */
int kv_cache_count(const kv_cache_t *c);

#ifdef __cplusplus
}
#endif
