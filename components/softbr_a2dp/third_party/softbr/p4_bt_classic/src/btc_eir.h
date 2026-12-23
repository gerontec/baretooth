/* SPDX-License-Identifier: AGPL-3.0-or-later AND MIT */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The extended inquiry response (Core Spec Vol 3 Part C 8): up to 240 bytes a device sends right behind its answer to a
 * search, so the one that searches knows its name and services without connecting to it. It is a row of structures: a
 * length (of what follows), a type, data. A length of 0 ends it. Plain functions, tested and fuzzed on the host.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BTC_EIR_MAX         240u /* HCI's size of it, the rest zeros */
#define BTC_EIR_UUID16_SOME 0x02u
#define BTC_EIR_UUID16_ALL  0x03u
#define BTC_EIR_NAME_SHORT  0x08u
#define BTC_EIR_NAME_FULL   0x09u

/* btc_eir_t.services: what this library can talk to */
#define BTC_EIR_SVC_AUDIO_SINK   0x01u /* 0x110B: plays music (A2DP) */
#define BTC_EIR_SVC_AUDIO_SOURCE 0x02u /* 0x110A: sends music (A2DP) */
#define BTC_EIR_SVC_HEADSET      0x04u /* 0x111E hands-free unit, 0x1108 and 0x1131 headset */
#define BTC_EIR_SVC_GATEWAY      0x08u /* 0x111F, 0x1112: has the calls, a phone */

typedef struct {
    char    name[64];  /* UTF-8, cut between characters; "" when there is none */
    bool    name_full; /* it is the whole name, as far as it fits here */
    uint8_t services;  /* BTC_EIR_SVC_*: those it lists */
} btc_eir_t;

/* src's n bytes as text of at most cap - 1 bytes, not cut inside a character; ends at a zero byte. */
static inline void btc_eir_text(char *dst, size_t cap, const uint8_t *src, size_t n)
{
    size_t len = 0u;
    while (len < n && src[len] != 0u) {
        len++;
    }
    if (len > cap - 1u) {
        len = cap - 1u;
        while (len > 0u && (src[len] & 0xC0u) == 0x80u) {
            len--;
        }
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static inline uint8_t btc_eir_service(uint16_t uuid)
{
    switch (uuid) {
    case 0x110Bu: return BTC_EIR_SVC_AUDIO_SINK;
    case 0x110Au: return BTC_EIR_SVC_AUDIO_SOURCE;
    case 0x111Eu:
    case 0x1108u:
    case 0x1131u: return BTC_EIR_SVC_HEADSET;
    case 0x111Fu:
    case 0x1112u: return BTC_EIR_SVC_GATEWAY;
    default:      return 0u;
    }
}

/* Reads one from the air: len bytes of anything. A structure that says it is longer than what is left ends it. */
static inline void btc_eir_parse(const uint8_t *p, size_t len, btc_eir_t *out)
{
    memset(out, 0, sizeof(*out));
    size_t at = 0u;
    while (at < len && p[at] != 0u && (size_t)p[at] <= len - at - 1u) {
        const uint8_t *data = &p[at + 2u];
        const size_t   n    = (size_t)p[at] - 1u;
        switch (p[at + 1u]) {
        case BTC_EIR_UUID16_SOME:
        case BTC_EIR_UUID16_ALL:
            for (size_t i = 0u; i + 2u <= n; i += 2u) {
                out->services |= btc_eir_service((uint16_t)(data[i] | ((uint16_t)data[i + 1u] << 8)));
            }
            break;
        case BTC_EIR_NAME_SHORT:
            if (!out->name_full) {
                btc_eir_text(out->name, sizeof(out->name), data, n);
            }
            break;
        case BTC_EIR_NAME_FULL:
            btc_eir_text(out->name, sizeof(out->name), data, n);
            out->name_full = out->name[0] != '\0';
            break;
        default:
            break;
        }
        at += (size_t)p[at] + 1u;
    }
}

/* Writes ours: the services first (a few bytes, and what a phone picks its icon by), then the name. out has BTC_EIR_MAX
 * bytes; returns how many of them are used, the others are zeros. */
static inline size_t btc_eir_build(uint8_t out[BTC_EIR_MAX], const char *name, const uint16_t *uuids, size_t n_uuids)
{
    memset(out, 0, BTC_EIR_MAX);
    size_t at = 0u;
    if (n_uuids > 0u && n_uuids <= 16u) {
        out[at++] = (uint8_t)(1u + 2u * n_uuids);
        out[at++] = BTC_EIR_UUID16_ALL;
        for (size_t i = 0u; i < n_uuids; i++) {
            out[at++] = (uint8_t)(uuids[i] & 0xFFu);
            out[at++] = (uint8_t)(uuids[i] >> 8);
        }
    }
    char text[64];
    btc_eir_text(text, sizeof(text), (const uint8_t *)name, strlen(name));
    const size_t n = strlen(text);
    if (n > 0u) {
        out[at++] = (uint8_t)(1u + n);
        out[at++] = strlen(name) == n ? BTC_EIR_NAME_FULL : BTC_EIR_NAME_SHORT;
        memcpy(&out[at], text, n);
        at += n;
    }
    return at;
}

#ifdef __cplusplus
}
#endif
