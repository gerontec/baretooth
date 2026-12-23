/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * RAM cache of small key/value blobs (see kv_cache.h).
 */
#include "kv_cache.h"

#include <string.h>

static bool key_ok(const char *key)
{
    if (key == NULL || key[0] == '\0') {
        return false;
    }
    return strnlen(key, KV_CACHE_KEY_MAX + 1) <= KV_CACHE_KEY_MAX;
}

static int find(const kv_cache_t *c, const char *key)
{
    for (int i = 0; i < KV_CACHE_SLOTS; i++) {
        const kv_slot_t *s = &c->slot[i];
        if (s->state != KV_SLOT_FREE && strcmp(s->key, key) == 0) {
            return i;
        }
    }
    return -1;
}

static int find_free(const kv_cache_t *c)
{
    for (int i = 0; i < KV_CACHE_SLOTS; i++) {
        if (c->slot[i].state == KV_SLOT_FREE) {
            return i;
        }
    }
    return -1;
}

void kv_cache_init(kv_cache_t *c)
{
    memset(c, 0, sizeof(*c));
}

static int put(kv_cache_t *c, const char *key, const uint8_t *val, size_t len, kv_slot_state_t state)
{
    if (!key_ok(key) || len > KV_CACHE_VAL_MAX || (len > 0 && val == NULL)) {
        return KV_ERR_ARG;
    }
    int i = find(c, key);
    if (i < 0) {
        i = find_free(c);
        if (i < 0) {
            return KV_ERR_FULL;
        }
        memset(&c->slot[i], 0, sizeof(c->slot[i]));
        strcpy(c->slot[i].key, key);
    }
    kv_slot_t *s = &c->slot[i];
    if (len > 0) {
        memcpy(s->val, val, len);
    }
    if (len < KV_CACHE_VAL_MAX) {
        memset(s->val + len, 0, KV_CACHE_VAL_MAX - len); /* no stale key bytes left behind */
    }
    s->len = (uint16_t)len;
    s->state = (uint8_t)state;
    s->gen++;
    return KV_OK;
}

int kv_cache_preload(kv_cache_t *c, const char *key, const uint8_t *val, size_t len)
{
    return put(c, key, val, len, KV_SLOT_CLEAN);
}

int kv_cache_set(kv_cache_t *c, const char *key, const uint8_t *val, size_t len)
{
    return put(c, key, val, len, KV_SLOT_DIRTY_SET);
}

int kv_cache_get(const kv_cache_t *c, const char *key, uint8_t *buf, size_t buf_size, size_t *out_len)
{
    if (!key_ok(key)) {
        return KV_ERR_ARG;
    }
    const int i = find(c, key);
    if (i < 0 || c->slot[i].state == KV_SLOT_DIRTY_ERASE) {
        if (out_len) {
            *out_len = 0;
        }
        return KV_ERR_NOKEY;
    }
    const kv_slot_t *s = &c->slot[i];
    const size_t n = s->len < buf_size ? s->len : buf_size;
    if (n > 0 && buf != NULL) {
        memcpy(buf, s->val, n);
    }
    if (out_len) {
        *out_len = s->len;
    }
    return KV_OK;
}

int kv_cache_erase(kv_cache_t *c, const char *key)
{
    if (!key_ok(key)) {
        return KV_ERR_ARG;
    }
    int i = find(c, key);
    if (i < 0) {
        /* Not cached: it may still be in flash from an older run, so erase it there too. */
        i = find_free(c);
        if (i < 0) {
            return KV_ERR_FULL;
        }
        memset(&c->slot[i], 0, sizeof(c->slot[i]));
        strcpy(c->slot[i].key, key);
    }
    kv_slot_t *s = &c->slot[i];
    memset(s->val, 0, sizeof(s->val));
    s->len = 0;
    s->state = KV_SLOT_DIRTY_ERASE;
    s->gen++;
    return KV_OK;
}

int kv_cache_next_dirty(const kv_cache_t *c)
{
    for (int i = 0; i < KV_CACHE_SLOTS; i++) {
        const uint8_t st = c->slot[i].state;
        if (st == KV_SLOT_DIRTY_SET || st == KV_SLOT_DIRTY_ERASE) {
            return i;
        }
    }
    return -1;
}

void kv_cache_flushed(kv_cache_t *c, int i, uint32_t gen)
{
    if (i < 0 || i >= KV_CACHE_SLOTS) {
        return;
    }
    kv_slot_t *s = &c->slot[i];
    if (s->gen != gen) {
        return; /* changed again while flash was written: stays dirty */
    }
    if (s->state == KV_SLOT_DIRTY_SET) {
        s->state = KV_SLOT_CLEAN;
    } else if (s->state == KV_SLOT_DIRTY_ERASE) {
        memset(s, 0, sizeof(*s));
    }
}

int kv_cache_count(const kv_cache_t *c)
{
    int n = 0;
    for (int i = 0; i < KV_CACHE_SLOTS; i++) {
        const uint8_t st = c->slot[i].state;
        if (st == KV_SLOT_CLEAN || st == KV_SLOT_DIRTY_SET) {
            n++;
        }
    }
    return n;
}
