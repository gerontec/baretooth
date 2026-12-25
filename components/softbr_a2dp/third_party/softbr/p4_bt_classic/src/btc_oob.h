/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Pairing with data passed another way, such as NFC (Out of Band, Core Spec Vol 2 Part H 7.2.2): what we give out about
 * ourselves, what we have got about another device, and the block in which both travel (Vol 3 Part C 5.2.2.7). A hash C
 * stands for the public key of the pairing to come, C = f1(PKx, PKx, r, 0); a device that shows the secret r got the data.
 * Numbers with the least significant octet first, as LMP and the block have them.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "softbr_features.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool    set;
    uint8_t c[16];
    uint8_t r[16];
} btc_oob_key_t;

/* What the block carries */
typedef struct {
    uint8_t       addr[6];
    uint32_t      cod;      /* class of device, 0: not told */
    btc_oob_key_t p192, p256;
    char          name[33]; /* empty: not told */
} btc_oob_data_t;

/* What the link manager works with (btc_lmp_set_oob); all zeros at the start */
enum { BTC_OOB_P192 = 1, BTC_OOB_P256 = 2, BTC_OOB_FAILED = 0x80 };
typedef struct {
    uint8_t       own;  /* what we have given out: BTC_OOB_..., until it is used, or a pairing with it fails */
    uint8_t       peer; /* what we have got; BTC_OOB_FAILED: a pairing with it failed, and until there is new data, or it is
                         * forgotten, the device does not pair without a check instead */
    uint8_t       seed192[24], c192[16], r192[16]; /* the seed gives the pair of keys that the hash stands for */
#if SOFTBR_WITH_SECURE_CONNECTIONS
    uint8_t       seed256[32], c256[16], r256[16];
#endif
    uint8_t       peer_addr[6];
    btc_oob_key_t from192;
#if SOFTBR_WITH_SECURE_CONNECTIONS
    btc_oob_key_t from256;
#endif
} btc_oob_t;

/* New data to give out, in place of any before it; p256: for Secure Connections too. `out`: the hashes and secrets; the
 * caller adds the address and the rest. Two or four multiplications on the curve: tens of milliseconds. */
void btc_oob_create(btc_oob_t *o, bool p256, void (*random_bytes)(void *ctx, uint8_t *out, size_t len), void *ctx,
                    btc_oob_data_t *out);
/* `made` is what is given out from now on: what `o` has of others stays. */
void btc_oob_put(btc_oob_t *o, const btc_oob_t *made);
/* Data of another device, in place of any before it. Without a hash there is nothing to keep. */
void btc_oob_accept(btc_oob_t *o, const btc_oob_data_t *peer);

/* The block: length (2), address (6), then tags as in an extended inquiry response. */
#define BTC_OOB_BLOCK_MAX (8u + 5u + 4u * 18u + 2u + 32u)
/* The number of bytes; 0 when `size` has no room for all but the name, which is cut to what is left. */
size_t btc_oob_write(const btc_oob_data_t *d, uint8_t *out, size_t size);
/* False: no such block, or not all of it. What follows it in the buffer is left alone. */
bool btc_oob_read(const uint8_t *block, size_t size, btc_oob_data_t *out);

#ifdef __cplusplus
}
#endif
