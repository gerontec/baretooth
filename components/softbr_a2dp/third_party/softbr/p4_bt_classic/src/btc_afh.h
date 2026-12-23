/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Which channels the hop sequence uses (adaptive frequency hopping), from how often each channel got an answer.
 *
 * The controller counts, per RF channel, the pairs it sent and the pairs the speaker answered since the host last read
 * them (BR_VS_GET_CHAN_WINDOW, which clears them; both counts halve together when the first reaches 255, so a channel's
 * answered share holds however many pairs it got). The host reads them every ten seconds and hands each window to
 * btc_afh_window(). A channel is low when it answered on less than half as many of its pairs as the reference channel
 * (the one nine tenths of the way up, by answered share), and bad when a neighbour is low too or out of the map: most
 * often a Wi-Fi network sits on its frequencies, and a whole band of about 20 neighbouring channels answers on 0 to 40 %
 * of pairs while the rest answer on 70 to 90 %. The reference is a good channel even when most channels are bad, as with
 * three networks on Wi-Fi channels 1, 6 and 11.
 *
 * At about 17 pairs a channel in a window, chance alone makes a few scattered channels low in every window, and more
 * on a link that is weak on every channel (the reference, picked from the luckiest channels, then sits well above
 * their real share). The neighbour rule, the two windows below and BTC_AFH_MIN_REF_PCT keep such a link's map still:
 * in the host test, every channel at one share from 30 to 90 % changes the map at most 4 times in 1000 windows.
 *
 * A channel leaves the map when it is bad in two judged windows in a row, or in one once it has left before. It comes
 * back after BTC_AFH_OUT_WINDOWS windows to be tried again, and stays out twice as long each time it fails again in a
 * row.
 *
 * Only windows that say something count: the stream ran all through it (an idle link's polls give each channel a few
 * pairs, too few to tell), a channel had BTC_AFH_MIN_TRIED pairs, the window BTC_AFH_MIN_JUDGED such channels, and the
 * reference channel an answer on BTC_AFH_MIN_REF_PCT of its pairs (below that the speaker was away or out of range,
 * which says nothing about channels). The map always keeps BTC_AFH_MIN_USED channels, the least the Core Spec allows
 * (Vol 2 Part B 2.3.1, N_min).
 *
 * Plain data and functions: the stream task owns one btc_afh_t.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BTC_AFH_CHANNELS    79u
#define BTC_AFH_MIN_USED    20u
#define BTC_AFH_MIN_TRIED   6u
#define BTC_AFH_MIN_JUDGED  20u
#define BTC_AFH_MIN_REF_PCT 65u
#define BTC_AFH_OUT_WINDOWS 6u /* one minute at a reading every ten seconds */
#define BTC_AFH_MAX_STRIKES 3u /* out for at most BTC_AFH_OUT_WINDOWS << 3 windows */

typedef struct {
    uint8_t out[BTC_AFH_CHANNELS];     /* windows left out of the map; 0: in it */
    uint8_t strikes[BTC_AFH_CHANNELS]; /* times it left the map in a row */
    uint8_t suspect[10];               /* bad in the last judged window: bit n of byte n / 8 for channel n */
    uint8_t map[10];                   /* the map in force, the same way */
} btc_afh_t;

/* Every channel in the map, no reading yet. */
static inline void btc_afh_reset(btc_afh_t *a)
{
    memset(a, 0, sizeof(*a));
    memset(a->map, 0xFF, 9u);
    a->map[9] = 0x7Fu; /* channels 72..78 */
}

static inline uint8_t btc_afh_used(const btc_afh_t *a)
{
    uint8_t n = 0u;
    for (uint8_t ch = 0u; ch < BTC_AFH_CHANNELS; ch++) {
        n = (uint8_t)(n + (a->out[ch] == 0u));
    }
    return n;
}

/* One window of the controller's counts; `streamed`: the stream ran all through it. True when the map changed: a->map
 * then holds the one to send. Channels left out come back on time in every window, judged or not. */
static inline bool btc_afh_window(btc_afh_t *a, const uint8_t tried[BTC_AFH_CHANNELS],
                                  const uint8_t heard[BTC_AFH_CHANNELS], bool streamed)
{
    uint8_t pct[BTC_AFH_CHANNELS]; /* answered share of each judged channel, 0..100; 0xFF: not judged */
    uint8_t sorted[BTC_AFH_CHANNELS];
    uint8_t judged = 0u;
    for (uint8_t ch = 0u; ch < BTC_AFH_CHANNELS; ch++) {
        pct[ch] = 0xFFu;
        /* Out of the map in this window, or too few pairs to tell. */
        if (!streamed || a->out[ch] != 0u || tried[ch] < BTC_AFH_MIN_TRIED) {
            continue;
        }
        const unsigned h = heard[ch] < tried[ch] ? heard[ch] : tried[ch];
        pct[ch]          = (uint8_t)(h * 100u / tried[ch]);
        sorted[judged++] = pct[ch];
    }

    uint8_t ref = 0u;
    if (judged >= BTC_AFH_MIN_JUDGED) {
        for (uint8_t i = 1u; i < judged; i++) {
            const uint8_t v = sorted[i];
            uint8_t       j = i;
            while (j > 0u && sorted[j - 1u] > v) {
                sorted[j] = sorted[j - 1u];
                j--;
            }
            sorted[j] = v;
        }
        ref = sorted[(uint16_t)judged * 9u / 10u];
    }
    const bool judge = judged >= BTC_AFH_MIN_JUDGED && ref >= BTC_AFH_MIN_REF_PCT;

    /* Low in this window, or out of the map at its start (in sorted's room, which is done with). */
    uint8_t *low = sorted;
    for (uint8_t ch = 0u; ch < BTC_AFH_CHANNELS; ch++) {
        low[ch] = (uint8_t)(a->out[ch] != 0u || (judge && pct[ch] != 0xFFu && (unsigned)pct[ch] * 2u < ref));
    }

    for (uint8_t ch = 0u; ch < BTC_AFH_CHANNELS; ch++) {
        const uint8_t bit = (uint8_t)(1u << (ch & 7u));
        if (a->out[ch] != 0u) {
            a->out[ch]--; /* back in the map once this reaches 0 */
        } else if (judge && pct[ch] != 0xFFu) {
            const bool band = (ch > 0u && low[ch - 1u]) || (ch + 1u < BTC_AFH_CHANNELS && low[ch + 1u]);
            if (low[ch] && band) {
                if ((a->suspect[ch >> 3] & bit) != 0u || a->strikes[ch] != 0u) {
                    a->out[ch] = (uint8_t)(BTC_AFH_OUT_WINDOWS << a->strikes[ch]);
                    if (a->strikes[ch] < BTC_AFH_MAX_STRIKES) {
                        a->strikes[ch]++;
                    }
                    a->suspect[ch >> 3] = (uint8_t)(a->suspect[ch >> 3] & ~bit);
                } else {
                    a->suspect[ch >> 3] = (uint8_t)(a->suspect[ch >> 3] | bit);
                }
            } else {
                a->strikes[ch]      = 0u;
                a->suspect[ch >> 3] = (uint8_t)(a->suspect[ch >> 3] & ~bit);
            }
        } else {
            /* Not judged in this window: the next bad one is a first one again, so two bad ones are in a row. */
            a->suspect[ch >> 3] = (uint8_t)(a->suspect[ch >> 3] & ~bit);
        }
    }

    /* Never fewer than BTC_AFH_MIN_USED: the channels nearest their return come back first. */
    for (uint8_t used = btc_afh_used(a); used < BTC_AFH_MIN_USED; used++) {
        uint8_t best = 0xFFu;
        for (uint8_t ch = 0u; ch < BTC_AFH_CHANNELS; ch++) {
            if (a->out[ch] != 0u && (best == 0xFFu || a->out[ch] < a->out[best])) {
                best = ch;
            }
        }
        if (best == 0xFFu) {
            break;
        }
        a->out[best] = 0u;
    }

    uint8_t map[10] = {0};
    for (uint8_t ch = 0u; ch < BTC_AFH_CHANNELS; ch++) {
        if (a->out[ch] == 0u) {
            map[ch >> 3] = (uint8_t)(map[ch >> 3] | (1u << (ch & 7u)));
        }
    }
    if (memcmp(map, a->map, sizeof(map)) == 0) {
        return false;
    }
    memcpy(a->map, map, sizeof(map));
    return true;
}

#ifdef __cplusplus
}
#endif
