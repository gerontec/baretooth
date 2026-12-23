/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "btc_afh.h"

/* The engine's window counters (BR_VS_GET_CHAN_WINDOW): cleared at each reading, both halved when tried reaches 255. */
static uint8_t tried[79], heard[79];
static unsigned rnd = 12345u;
static unsigned next_rand(void) { rnd = rnd * 1103515245u + 12345u; return (rnd >> 16) & 0x7FFFu; }
static int in_map(const btc_afh_t *a, int ch) { return (a->map[ch >> 3] >> (ch & 7)) & 1; }

/* One ten-second window: `pairs` pairs spread over the channels in the map; channel ch answers with p[ch] percent. */
static void run_window(const btc_afh_t *a, const int *p, int pairs)
{
    int used[79], n = 0;
    for (int ch = 0; ch < 79; ch++) {
        tried[ch] = heard[ch] = 0;
        if (in_map(a, ch)) used[n++] = ch;
    }
    for (int i = 0; i < pairs; i++) {
        int ch = used[next_rand() % n];
        if (tried[ch] == 0xFF) { tried[ch] >>= 1; heard[ch] >>= 1; }
        tried[ch]++;
        if ((int)(next_rand() % 100) < p[ch]) heard[ch]++;
    }
}

static bool step(btc_afh_t *a, const int *p, int pairs, bool streamed)
{
    run_window(a, p, pairs);
    return btc_afh_window(a, tried, heard, streamed);
}

static int count_out_range(const btc_afh_t *a, int lo, int hi)
{
    int n = 0;
    for (int ch = lo; ch <= hi; ch++) n += !in_map(a, ch);
    return n;
}

/* Windows in which a map with every channel answering `pct` % changed, over `windows` streamed windows. */
static int false_changes(int pct, int pairs, int windows)
{
    btc_afh_t a;
    int p[79];
    for (int ch = 0; ch < 79; ch++) p[ch] = pct;
    btc_afh_reset(&a);
    int changes = 0;
    for (int w = 0; w < windows; w++) changes += step(&a, p, pairs, true);
    return changes;
}

int main(void)
{
    btc_afh_t a;
    int p[79];
    /* C3 log profile: channels 26-43 answer about 20 %, the rest about 85 %; 137 pairs/s while streaming. */
    for (int ch = 0; ch < 79; ch++) p[ch] = (ch >= 26 && ch <= 43) ? 20 : 85;
    btc_afh_reset(&a);
    assert(btc_afh_used(&a) == 79);
    int changed_at = -1;
    for (int w = 0; w < 3; w++) {
        if (step(&a, p, 1370, true) && changed_at < 0) changed_at = w;
    }
    int good_out = count_out_range(&a, 0, 25) + count_out_range(&a, 44, 78);
    printf("first change at window %d, used %u, bad band out %d of 18, good channels out %d\n", changed_at,
           btc_afh_used(&a), count_out_range(&a, 26, 43), good_out);
    assert(changed_at == 1);  // bad in two windows in a row
    assert(count_out_range(&a, 26, 43) == 18);
    assert(good_out <= 3);

    /* The band comes back after its time out, fails again, and stays out twice as long. */
    for (int ch = 26; ch <= 43; ch++) p[ch] = 5;
    int back_at = -1, again_at = -1, back2_at = -1;
    for (int w = 3; w < 40; w++) {
        step(&a, p, 1370, true);
        if (back_at < 0 && count_out_range(&a, 26, 43) == 0) back_at = w;
        if (back_at >= 0 && again_at < 0 && count_out_range(&a, 26, 43) == 18) again_at = w;
        if (again_at >= 0 && back2_at < 0 && count_out_range(&a, 26, 43) == 0) back2_at = w;
    }
    printf("band back at window %d, out again at %d, back again at %d\n", back_at, again_at, back2_at);
    assert(back_at > 0 && again_at == back_at + 1);
    assert(back2_at - again_at == 12);

    /* Wi-Fi gone: the band returns for good. */
    for (int ch = 26; ch <= 43; ch++) p[ch] = 85;
    for (int w = 0; w < 40; w++) step(&a, p, 1370, true);
    printf("after the interference ends: used %u\n", btc_afh_used(&a));
    assert(btc_afh_used(&a) >= 76);

    /* Speaker away (every channel at 30 %): nothing is judged, nothing new leaves. */
    for (int ch = 0; ch < 79; ch++) p[ch] = 30;
    uint8_t before = btc_afh_used(&a);
    for (int w = 0; w < 5; w++) step(&a, p, 1370, true);
    printf("speaker away: used %u (was %u)\n", btc_afh_used(&a), before);
    assert(btc_afh_used(&a) >= before);

    /* Bad channels arriving in steps while the median stays good: the map stops at 20 channels. */
    btc_afh_reset(&a);
    for (int ch = 0; ch < 79; ch++) p[ch] = ch < 39 ? 5 : 90;
    for (int w = 0; w < 2; w++) step(&a, p, 1370, true);
    printf("39 bad: used %u\n", btc_afh_used(&a));
    assert(btc_afh_used(&a) == 40);
    for (int ch = 39; ch < 58; ch++) p[ch] = 5;
    for (int w = 0; w < 2; w++) step(&a, p, 1370, true);
    printf("19 more bad: used %u\n", btc_afh_used(&a));
    assert(btc_afh_used(&a) == 21);
    for (int ch = 58; ch < 68; ch++) p[ch] = 5;
    for (int w = 0; w < 2; w++) step(&a, p, 1370, true);
    printf("10 more bad: used %u\n", btc_afh_used(&a));
    assert(btc_afh_used(&a) == 20);

    /* At the floor on a bad link the pairs crowd into 20 channels: 280 and 800 pairs a second (1-slot packets), up
     * to 400 pairs a channel in a window, so the counters halve several times. The 11 good channels (68-78) never
     * leave, in any of the windows. */
    for (int pairs = 2800; pairs <= 8000; pairs += 5200) {
        int good_out_max = 0;
        for (int w = 0; w < 50; w++) {
            step(&a, p, pairs, true);
            const int n = count_out_range(&a, 68, 78);
            if (n > good_out_max) good_out_max = n;
            assert(btc_afh_used(&a) >= 20);
        }
        printf("floor, %d pairs a window: used %u, good channels out at most %d\n", pairs, btc_afh_used(&a),
               good_out_max);
        assert(good_out_max == 0);
    }

    /* Three Wi-Fi networks on channels 1, 6 and 11 cover Bluetooth channels 0-21, 24-46 and 49-71, which answer on
     * 40 %; the 11 between and above answer on 85 %. The map settles on the good ones (plus the floor) and keeps
     * judging after the bad bands come back to be tried, for 60 windows (ten minutes). */
    btc_afh_reset(&a);
    for (int ch = 0; ch < 79; ch++) p[ch] = (ch <= 21 || (ch >= 24 && ch <= 46) || (ch >= 49 && ch <= 71)) ? 40 : 85;
    int good_in_min = 11, bad_in_max = 0;
    for (int w = 0; w < 60; w++) {
        step(&a, p, 1370, true);
        int good_in = 0, bad_in = 0;
        for (int ch = 0; ch < 79; ch++) {
            if (!in_map(&a, ch)) continue;
            if (p[ch] == 85) good_in++; else bad_in++;
        }
        if (w >= 2 && good_in < good_in_min) good_in_min = good_in;
        if (w >= 10 && bad_in > bad_in_max) bad_in_max = bad_in;
    }
    printf("three Wi-Fi networks: good channels in at least %d of 11, bad in at most %d after window 10\n",
           good_in_min, bad_in_max);
    assert(good_in_min == 11);
    assert(bad_in_max <= 68 - 11 + 9 && bad_in_max < 30);

    /* Idle link: the engine polls every 24 slots, about 670 pairs a window; not streamed, nothing is judged. A clearly
     * bad band stays in. */
    btc_afh_reset(&a);
    for (int ch = 0; ch < 79; ch++) p[ch] = (ch >= 26 && ch <= 43) ? 0 : 90;
    for (int w = 0; w < 50; w++) assert(!step(&a, p, 670, false));
    printf("idle link, 50 windows: used %u, no change\n", btc_afh_used(&a));

    /* Two bad windows count only in a row: a window that is not judged (stream paused) between them starts over. */
    btc_afh_reset(&a);
    for (int ch = 0; ch < 79; ch++) p[ch] = (ch >= 26 && ch <= 43) ? 0 : 90;
    assert(!step(&a, p, 1370, true));  /* bad once: suspect */
    assert(!step(&a, p, 670, false));  /* paused */
    assert(!step(&a, p, 1370, true));  /* bad once again, not twice in a row */
    assert(step(&a, p, 1370, true) && count_out_range(&a, 26, 43) == 18);
    puts("a paused window between two bad ones: the band stays in until two in a row");

    /* Chance alone: map changes per 1000 streamed windows (each change is one LMP_set_AFH) with every channel at one
     * share. 85 and 70 %: a good link. 40 to 60 %: a link weak on every channel (range, a body in the way), where the
     * luckiest channels lift the reference well above the real share. */
    int worst = 0, worst_pct = 0;
    for (int pct = 30; pct <= 90; pct += 5) {
        const int c = false_changes(pct, 1370, 1000);
        if (c > worst) { worst = c; worst_pct = pct; }
        if (pct == 40 || pct == 45 || pct == 50 || pct == 55 || pct == 60 || pct == 70 || pct == 85) {
            printf("every channel at %d %%, 1000 streamed windows: %d changes\n", pct, c);
        }
    }
    printf("every channel at one share, 30 to 90 %%: at most %d changes in 1000 windows (at %d %%)\n", worst,
           worst_pct);
    assert(worst <= 10);
    puts("PASS");
    return 0;
}
