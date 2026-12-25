/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Data for a pairing passed another way: see btc_oob.h.
 */
#include "btc_oob.h"

#include <cstring>

#include "br_crypto.h"
#include "btc_lmp.h"
#include "btc_p256.h"

#if SOFTBR_WITH_OOB

extern "C" void btc_oob_create(btc_oob_t *o, bool p256, void (*random_bytes)(void *ctx, uint8_t *out, size_t len), void *ctx,
                               btc_oob_data_t *out)
{
    uint8_t priv[32], pub[64];
    memset(out, 0, sizeof(*out));
    random_bytes(ctx, o->seed192, sizeof(o->seed192));
    random_bytes(ctx, o->r192, sizeof(o->r192));
    btc_p192_gen_keypair(o->seed192, priv, pub);
    br_ssp_f1_w(pub, pub, 24u, o->r192, 0u, o->c192);
    out->p192.set = true;
    memcpy(out->p192.c, o->c192, 16u);
    memcpy(out->p192.r, o->r192, 16u);
    o->own = BTC_OOB_P192;
#if SOFTBR_WITH_SECURE_CONNECTIONS
    if (p256) {
        do {
            random_bytes(ctx, o->seed256, sizeof(o->seed256));
        } while (!btc_p256_gen_keypair(o->seed256, priv, pub));
        random_bytes(ctx, o->r256, sizeof(o->r256));
        br_ssp_f1_w(pub, pub, 32u, o->r256, 0u, o->c256);
        out->p256.set = true;
        memcpy(out->p256.c, o->c256, 16u);
        memcpy(out->p256.r, o->r256, 16u);
        o->own |= BTC_OOB_P256;
    }
#else
    (void)p256;
#endif
    memset(priv, 0, sizeof(priv));
}

extern "C" void btc_oob_put(btc_oob_t *o, const btc_oob_t *made)
{
    btc_oob_t t = *made;
    t.peer = o->peer;
    memcpy(t.peer_addr, o->peer_addr, sizeof(t.peer_addr));
    t.from192 = o->from192;
#if SOFTBR_WITH_SECURE_CONNECTIONS
    t.from256 = o->from256;
#endif
    *o = t;
}

extern "C" void btc_oob_accept(btc_oob_t *o, const btc_oob_data_t *peer)
{
    o->peer = peer->p192.set ? (uint8_t)BTC_OOB_P192 : 0u;
    o->from192 = peer->p192;
#if SOFTBR_WITH_SECURE_CONNECTIONS
    o->peer |= peer->p256.set ? (uint8_t)BTC_OOB_P256 : 0u;
    o->from256 = peer->p256;
#endif
    memcpy(o->peer_addr, peer->addr, 6u);
}

/* Data types of the tags (Bluetooth Assigned Numbers, "Common Data Types") */
enum { TAG_NAME_SHORT = 0x08, TAG_NAME = 0x09, TAG_COD = 0x0D, TAG_C192 = 0x0E, TAG_R192 = 0x0F, TAG_C256 = 0x1D, TAG_R256 = 0x1E };

static size_t put_tag(uint8_t *out, size_t n, uint8_t type, const uint8_t *v, size_t len)
{
    out[n]      = (uint8_t)(len + 1u);
    out[n + 1u] = type;
    memcpy(&out[n + 2u], v, len);
    return n + 2u + len;
}

extern "C" size_t btc_oob_write(const btc_oob_data_t *d, uint8_t *out, size_t size)
{
    const size_t need = 8u + (d->cod != 0u ? 5u : 0u) + (d->p192.set ? 36u : 0u) + (d->p256.set ? 36u : 0u);
    if (size < need) {
        return 0u;
    }
    size_t n = 8u;
    memcpy(&out[2], d->addr, 6u);
    if (d->cod != 0u) {
        const uint8_t cod[3] = { (uint8_t)d->cod, (uint8_t)(d->cod >> 8), (uint8_t)(d->cod >> 16) };
        n = put_tag(out, n, TAG_COD, cod, 3u);
    }
    if (d->p192.set) {
        n = put_tag(out, n, TAG_C192, d->p192.c, 16u);
        n = put_tag(out, n, TAG_R192, d->p192.r, 16u);
    }
    if (d->p256.set) {
        n = put_tag(out, n, TAG_C256, d->p256.c, 16u);
        n = put_tag(out, n, TAG_R256, d->p256.r, 16u);
    }
    const size_t name = strnlen(d->name, sizeof(d->name));
    if (name != 0u && size > n + 2u) {
        const size_t fits = size - n - 2u < name ? size - n - 2u : name;
        n = put_tag(out, n, fits < name ? TAG_NAME_SHORT : TAG_NAME, (const uint8_t *)d->name, fits);
    }
    out[0] = (uint8_t)n;
    out[1] = (uint8_t)(n >> 8);
    return n;
}

extern "C" bool btc_oob_read(const uint8_t *block, size_t size, btc_oob_data_t *out)
{
    memset(out, 0, sizeof(*out));
    const size_t len = size >= 8u ? block[0] | ((size_t)block[1] << 8) : 0u;
    if (len < 8u || len > size) {
        return false;
    }
    memcpy(out->addr, &block[2], 6u);
    for (size_t n = 8u; n < len && block[n] != 0u; n += 1u + block[n]) {
        if (n + 1u + block[n] > len) {
            return false;
        }
        const size_t   k = block[n] - 1u;
        const uint8_t *v = &block[n + 2u];
        switch (block[n + 1u]) {
        case TAG_COD:
            if (k == 3u) {
                out->cod = v[0] | ((uint32_t)v[1] << 8) | ((uint32_t)v[2] << 16);
            }
            break;
        case TAG_C192: case TAG_C256:
            if (k == 16u) {
                btc_oob_key_t *q = block[n + 1u] == TAG_C192 ? &out->p192 : &out->p256;
                q->set = true;
                memcpy(q->c, v, 16u);
            }
            break;
        case TAG_R192: case TAG_R256: /* "If r is not sent by a device, it is assumed to be 0" */
            if (k == 16u) {
                memcpy(block[n + 1u] == TAG_R192 ? out->p192.r : out->p256.r, v, 16u);
            }
            break;
        case TAG_NAME: case TAG_NAME_SHORT:
            memset(out->name, 0, sizeof(out->name));
            memcpy(out->name, v, k < sizeof(out->name) ? k : sizeof(out->name) - 1u);
            break;
        default:
            break;
        }
    }
    return true;
}

#endif /* SOFTBR_WITH_OOB */
