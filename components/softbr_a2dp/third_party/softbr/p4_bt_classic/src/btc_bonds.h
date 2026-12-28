/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The devices this one is paired with, at most four, the most recently used first: what is needed to page each of them
 * and to use its link key again. Kept in RAM as a list and in flash as one block. No locking here.
 *
 * Stored: a head of 8 bytes ("BTC2" as a little-endian number, how many, three zeros) and the records as they are in
 * RAM. The first versions remembered one device, as a record without the head; that is still read.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define BTC_BONDS_MAX      4
#define BTC_BOND_MAGIC     0x42544331u /* of each record */
#define BTC_BONDS_MAGIC_V2 0x42544332u /* of the head */

/* As it is in flash: the layout must not change. */
typedef struct {
    uint32_t magic;
    uint8_t  addr[6];
    uint8_t  page_scan_rep; /* R0, R1, R2: how often it listens for pages */
    uint8_t  reserved;
    uint16_t clock_offset;  /* bits 2 to 16 of its clock minus ours, in bits 0 to 14 */
    uint16_t flags;         /* the link key's type and what the host wants to know about it (btc_host.cpp) */
    uint8_t  link_key[16];
    char     name[64];
} btc_bond_t;

typedef struct {
    uint8_t    count;
    btc_bond_t items[BTC_BONDS_MAX];
} btc_bonds_t;

#define BTC_BONDS_HEAD_BYTES 8u
#define BTC_BONDS_STORE_MAX  (BTC_BONDS_HEAD_BYTES + BTC_BONDS_MAX * sizeof(btc_bond_t))

#ifdef __cplusplus
static_assert(sizeof(btc_bond_t) == 96u, "the records are in flash like this");
#else
_Static_assert(sizeof(btc_bond_t) == 96u, "the records are in flash like this");
#endif

/* Where the device is in the list, -1 if it is not */
static inline int btc_bonds_find(const btc_bonds_t *b, const uint8_t addr[6])
{
    for (int at = 0; at < (int)b->count; at++) {
        if (memcmp(b->items[at].addr, addr, sizeof(b->items[at].addr)) == 0) {
            return at;
        }
    }
    return -1;
}

/* The device's record, now the first of the list. A new one is empty but for its address; in a full list it takes the
 * place of the device that was used longest ago. */
static inline btc_bond_t *btc_bonds_touch(btc_bonds_t *b, const uint8_t addr[6])
{
    const int  at = btc_bonds_find(b, addr);
    btc_bond_t bond;
    size_t     before; /* records that move back by one */
    if (at >= 0) {
        bond   = b->items[at];
        before = (size_t)at;
    } else {
        memset(&bond, 0, sizeof(bond));
        bond.magic = BTC_BOND_MAGIC;
        memcpy(bond.addr, addr, sizeof(bond.addr));
        if (b->count < BTC_BONDS_MAX) {
            b->count++;
        }
        before = (size_t)b->count - 1u;
    }
    memmove(&b->items[1], &b->items[0], before * sizeof(bond));
    b->items[0] = bond;
    return &b->items[0];
}

/* False: it was not there. The key of a device that is forgotten does not stay in RAM. */
static inline bool btc_bonds_remove(btc_bonds_t *b, const uint8_t addr[6])
{
    const int at = btc_bonds_find(b, addr);
    if (at < 0) {
        return false;
    }
    b->count--;
    memmove(&b->items[at], &b->items[at + 1], ((size_t)b->count - (size_t)at) * sizeof(btc_bond_t));
    memset(&b->items[b->count], 0, sizeof(btc_bond_t));
    return true;
}

/* The list as it goes to flash; returns its length, 0 if it does not fit. */
static inline size_t btc_bonds_store(const btc_bonds_t *b, uint8_t *out, size_t cap)
{
    const uint32_t magic = BTC_BONDS_MAGIC_V2;
    const size_t   items = b->count * sizeof(btc_bond_t);
    if (cap < BTC_BONDS_HEAD_BYTES + items) {
        return 0u;
    }
    memset(out, 0, BTC_BONDS_HEAD_BYTES);
    memcpy(out, &magic, sizeof(magic));
    out[sizeof(magic)] = b->count;
    memcpy(&out[BTC_BONDS_HEAD_BYTES], b->items, items);
    return BTC_BONDS_HEAD_BYTES + items;
}

/* And back. False, with an empty list: this is neither a whole list nor the one record of the first versions. */
static inline bool btc_bonds_load(btc_bonds_t *b, const uint8_t *in, size_t len)
{
    uint32_t magic = 0u;
    size_t   count = 1u;
    memset(b, 0, sizeof(*b));
    if (len >= BTC_BONDS_HEAD_BYTES) {
        memcpy(&magic, in, sizeof(magic));
    }
    if (magic == BTC_BONDS_MAGIC_V2) {
        count = in[sizeof(magic)];
        in   += BTC_BONDS_HEAD_BYTES;
        len  -= BTC_BONDS_HEAD_BYTES;
    }
    if (count > BTC_BONDS_MAX || len != count * sizeof(btc_bond_t)) {
        return false;
    }
    memcpy(b->items, in, len);
    for (size_t i = 0; i < count; i++) {
        if (b->items[i].magic != BTC_BOND_MAGIC) {
            memset(b, 0, sizeof(*b));
            return false;
        }
    }
    b->count = (uint8_t)count;
    return true;
}
