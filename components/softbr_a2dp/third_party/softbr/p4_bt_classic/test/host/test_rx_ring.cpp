/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Host tests for btc_rx_ring.h: FIFO order, wrap at every offset, exact fill, full rejection,
 * longest H4 item, clear, oversized get, and a 200,000-operation random run against std::deque.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <deque>
#include <random>
#include <vector>

#include "btc_l2cap_avdtp.h"
#include "btc_rx_ring.h"

static constexpr size_t kRxItemMax = (1u + 4u + 4u + BTC_L2CAP_LOCAL_MTU) > (1u + 2u + 255u)
                                         ? (1u + 4u + 4u + BTC_L2CAP_LOCAL_MTU)
                                         : (1u + 2u + 255u);
static_assert(2048u >= 2u * (kRxItemMax + 2u), "minimum ring must hold two longest items");

static int s_failed = 0;
#define CHECK(c) do { if (!(c)) { printf("%s:%d: %s\n", __FILE__, __LINE__, #c); s_failed++; } } while (0)

static void check_invariants(const btc_rx_ring_t &r)
{
    CHECK(r.r < r.size);
    CHECK(r.w < r.size);
    CHECK(r.used <= r.size);
    CHECK(((r.r + r.used) % r.size) == r.w);
    CHECK((r.items == 0u) == (r.used == 0u));
}

static std::vector<uint8_t> make_item(uint16_t len, uint32_t tag)
{
    std::vector<uint8_t> v(len);
    for (uint16_t i = 0; i < len; i++) {
        v[i] = (uint8_t)((tag * 131u + i * 17u + len) & 0xFFu);
    }
    return v;
}

/* Move r and w to a chosen offset on an empty ring. */
static void seek_offset(btc_rx_ring_t &r, uint32_t off)
{
    btc_rx_ring_clear(&r);
    if (off == 0u) {
        return;
    }
    std::vector<uint8_t> tmp(r.size > 0xFFFFu ? 0xFFFFu : r.size);
    const uint16_t cap = (uint16_t)tmp.size();
    uint32_t pos = 0u;
    while (pos != off) {
        uint32_t dist = (off + r.size - pos) % r.size;
        uint16_t len;
        if (dist >= 3u) {
            uint32_t want = dist - 2u;
            if (want > r.size - 2u) {
                want = r.size - 2u;
            }
            if (want > cap) {
                want = cap;
            }
            len = (uint16_t)want;
        } else {
            /* Advance by 3 bytes (len = 1) and wrap around to hit dist = 1 or 2. */
            len = 1u;
        }
        CHECK(btc_rx_ring_put(&r, tmp.data(), len));
        CHECK(btc_rx_ring_get(&r, tmp.data(), cap) == len);
        pos = r.r;
    }
    CHECK(r.r == off && r.w == off && r.used == 0u && r.items == 0u);
}

static void test_order(void)
{
    uint8_t buf[512];
    btc_rx_ring_t r;
    btc_rx_ring_init(&r, buf, sizeof(buf));
    check_invariants(r);

    uint8_t out[512];
    CHECK(btc_rx_ring_get(&r, out, sizeof(out)) == 0u);
    CHECK(r.dropped == 0u);
    CHECK(!btc_rx_ring_put(&r, out, 0u));
    CHECK(r.dropped == 0u);
    check_invariants(r);

    const uint16_t lens[] = { 1, 2, 7, 13, 30, 64, 128, 200 };
    std::vector<std::vector<uint8_t>> sent;
    uint32_t expect_used = 0u;
    for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
        auto v = make_item(lens[i], (uint32_t)(i + 1u));
        CHECK(btc_rx_ring_put(&r, v.data(), lens[i]));
        expect_used += (uint32_t)lens[i] + 2u;
        CHECK(r.used == expect_used);
        CHECK(r.items == (uint16_t)(i + 1u));
        check_invariants(r);
        sent.push_back(v);
    }

    for (size_t i = 0; i < sent.size(); i++) {
        uint16_t n = btc_rx_ring_get(&r, out, sizeof(out));
        CHECK(n == sent[i].size());
        CHECK(memcmp(out, sent[i].data(), n) == 0);
        check_invariants(r);
    }
    CHECK(r.used == 0u && r.items == 0u && r.dropped == 0u);
    CHECK(btc_rx_ring_get(&r, out, sizeof(out)) == 0u);
}

static void test_wrap_every_offset(void)
{
    constexpr uint32_t kSize = 37u;
    uint8_t buf[kSize];
    uint8_t out[kSize];
    btc_rx_ring_t r;
    btc_rx_ring_init(&r, buf, kSize);

    for (uint32_t off = 0u; off < kSize; off++) {
        for (uint16_t len = 1u; len <= kSize - 2u; len++) {
            seek_offset(r, off);
            auto v = make_item(len, off * 100u + len);
            CHECK(btc_rx_ring_put(&r, v.data(), len));
            CHECK(r.items == 1u && r.used == (uint32_t)len + 2u);
            check_invariants(r);
            memset(out, 0xA5, sizeof(out));
            uint16_t got = btc_rx_ring_get(&r, out, sizeof(out));
            CHECK(got == len);
            CHECK(memcmp(out, v.data(), len) == 0);
            CHECK(r.items == 0u && r.used == 0u);
            check_invariants(r);
        }

        /* Two items together covering every split point of both header and payload. */
        for (uint16_t l1 = 1u; l1 <= kSize - 5u; l1++) {
            const uint16_t l2 = (uint16_t)(kSize - (l1 + 2u) - 2u);
            seek_offset(r, off);
            auto v1 = make_item(l1, off * 200u + l1);
            auto v2 = make_item(l2, off * 300u + l2);
            CHECK(btc_rx_ring_put(&r, v1.data(), l1));
            CHECK(btc_rx_ring_put(&r, v2.data(), l2));
            CHECK(r.items == 2u && r.used == kSize);
            check_invariants(r);

            uint16_t g1 = btc_rx_ring_get(&r, out, sizeof(out));
            CHECK(g1 == l1 && memcmp(out, v1.data(), l1) == 0);
            check_invariants(r);

            uint16_t g2 = btc_rx_ring_get(&r, out, sizeof(out));
            CHECK(g2 == l2 && memcmp(out, v2.data(), l2) == 0);
            CHECK(r.items == 0u && r.used == 0u);
            check_invariants(r);
        }
    }
    CHECK(r.dropped == 0u);
}

static void test_exact_fill_and_full(void)
{
    constexpr uint32_t kSize = 64u;
    uint8_t buf[kSize];
    uint8_t snap[kSize];
    uint8_t out[kSize];
    btc_rx_ring_t r;
    btc_rx_ring_init(&r, buf, kSize);

    /* Single item filling all 64 bytes at offset 0 and at wrapped offset 63. */
    for (uint32_t off : { 0u, 63u, 62u, 31u }) {
        seek_offset(r, off);
        auto full = make_item(kSize - 2u, off + 7u);
        CHECK(btc_rx_ring_put(&r, full.data(), (uint16_t)full.size()));
        CHECK(r.used == kSize && r.items == 1u && r.r == r.w);
        check_invariants(r);

        memcpy(snap, buf, kSize);
        const uint32_t prev_drop = r.dropped;
        const uint8_t one = 0x5Au;
        CHECK(!btc_rx_ring_put(&r, &one, 1u));
        CHECK(r.dropped == prev_drop + 1u);
        CHECK(r.used == kSize && r.items == 1u && r.r == off && r.w == off);
        CHECK(memcmp(snap, buf, kSize) == 0);

        uint16_t got = btc_rx_ring_get(&r, out, sizeof(out));
        CHECK(got == full.size() && memcmp(out, full.data(), got) == 0);
        CHECK(r.used == 0u && r.items == 0u);
    }

    /* Leave 5 bytes free: item needing 6 fails with nothing changed, item needing 5 fits exactly. */
    btc_rx_ring_init(&r, buf, kSize);
    auto a = make_item(27u, 1u); /* 29 B */
    auto b = make_item(28u, 2u); /* 30 B -> 59 B used, 5 B free */
    auto too_big = make_item(4u, 3u); /* needs 6 B */
    auto exact   = make_item(3u, 4u); /* needs 5 B */
    CHECK(btc_rx_ring_put(&r, a.data(), (uint16_t)a.size()));
    CHECK(btc_rx_ring_put(&r, b.data(), (uint16_t)b.size()));
    CHECK(r.used == 59u && r.items == 2u);

    memcpy(snap, buf, kSize);
    const uint32_t r_before = r.r, w_before = r.w, u_before = r.used;
    const uint16_t i_before = r.items;
    CHECK(!btc_rx_ring_put(&r, too_big.data(), (uint16_t)too_big.size()));
    CHECK(r.dropped == 1u);
    CHECK(r.r == r_before && r.w == w_before && r.used == u_before && r.items == i_before);
    CHECK(memcmp(snap, buf, kSize) == 0);

    CHECK(btc_rx_ring_put(&r, exact.data(), (uint16_t)exact.size()));
    CHECK(r.used == kSize && r.items == 3u && r.dropped == 1u);
    CHECK(!btc_rx_ring_put(&r, exact.data(), 1u));
    CHECK(r.dropped == 2u);

    CHECK(btc_rx_ring_get(&r, out, sizeof(out)) == a.size() && memcmp(out, a.data(), a.size()) == 0);
    CHECK(btc_rx_ring_get(&r, out, sizeof(out)) == b.size() && memcmp(out, b.data(), b.size()) == 0);
    CHECK(btc_rx_ring_get(&r, out, sizeof(out)) == exact.size() && memcmp(out, exact.data(), exact.size()) == 0);
    CHECK(r.items == 0u && r.used == 0u);
}

static void test_longest_and_oversize_get(void)
{
    /* Exact capacity for two longest items. */
    const uint32_t two_cap = (uint32_t)(2u * (kRxItemMax + 2u));
    std::vector<uint8_t> buf(two_cap);
    std::vector<uint8_t> out(kRxItemMax);
    btc_rx_ring_t r;
    btc_rx_ring_init(&r, buf.data(), two_cap);

    auto m1 = make_item((uint16_t)kRxItemMax, 11u);
    auto m2 = make_item((uint16_t)kRxItemMax, 22u);
    CHECK(btc_rx_ring_put(&r, m1.data(), (uint16_t)m1.size()));
    CHECK(btc_rx_ring_put(&r, m2.data(), (uint16_t)m2.size()));
    CHECK(r.used == two_cap && r.items == 2u);
    CHECK(!btc_rx_ring_put(&r, m1.data(), 1u));
    CHECK(r.dropped == 1u);

    CHECK(btc_rx_ring_get(&r, out.data(), (uint16_t)out.size()) == kRxItemMax);
    CHECK(memcmp(out.data(), m1.data(), kRxItemMax) == 0);
    CHECK(btc_rx_ring_get(&r, out.data(), (uint16_t)out.size()) == kRxItemMax);
    CHECK(memcmp(out.data(), m2.data(), kRxItemMax) == 0);
    check_invariants(r);

    /* Wrapped longest items in a 2048-byte ring (header wrap at 2047 and payload wrap at 1700). */
    std::vector<uint8_t> buf2k(2048u);
    btc_rx_ring_init(&r, buf2k.data(), (uint32_t)buf2k.size());
    for (uint32_t off : { 2047u, 2046u, 1700u }) {
        seek_offset(r, off);
        CHECK(btc_rx_ring_put(&r, m1.data(), (uint16_t)m1.size()));
        CHECK(btc_rx_ring_put(&r, m2.data(), (uint16_t)m2.size()));
        check_invariants(r);
        CHECK(btc_rx_ring_get(&r, out.data(), (uint16_t)out.size()) == kRxItemMax);
        CHECK(memcmp(out.data(), m1.data(), kRxItemMax) == 0);
        CHECK(btc_rx_ring_get(&r, out.data(), (uint16_t)out.size()) == kRxItemMax);
        CHECK(memcmp(out.data(), m2.data(), kRxItemMax) == 0);
        CHECK(r.items == 0u && r.used == 0u);
    }

    /* Oversized get: removed, counted in dropped, returns 0, next item stays intact. */
    btc_rx_ring_init(&r, buf2k.data(), (uint32_t)buf2k.size());
    seek_offset(r, 2040u);
    auto big = make_item(40u, 33u);
    auto small = make_item(10u, 44u);
    CHECK(btc_rx_ring_put(&r, big.data(), (uint16_t)big.size()));
    CHECK(btc_rx_ring_put(&r, small.data(), (uint16_t)small.size()));
    uint8_t tiny[16];
    memset(tiny, 0xCC, sizeof(tiny));
    CHECK(btc_rx_ring_get(&r, tiny, sizeof(tiny)) == 0u);
    CHECK(r.dropped == 1u && r.items == 1u && r.used == 12u);
    for (uint8_t b : tiny) {
        CHECK(b == 0xCC);
    }
    CHECK(btc_rx_ring_get(&r, tiny, sizeof(tiny)) == small.size());
    CHECK(memcmp(tiny, small.data(), small.size()) == 0);
    CHECK(r.items == 0u && r.used == 0u && r.dropped == 1u);

    /* High-byte uint16_t length wrapped across the end of a 65536-byte ring. */
    std::vector<uint8_t> buf64k(65536u);
    std::vector<uint8_t> out64k(65533u);
    btc_rx_ring_init(&r, buf64k.data(), (uint32_t)buf64k.size());
    seek_offset(r, 65535u);
    auto huge = make_item(65533u, 55u);
    CHECK(btc_rx_ring_put(&r, huge.data(), (uint16_t)huge.size()));
    CHECK(r.used == 65535u && r.items == 1u);
    check_invariants(r);
    CHECK(btc_rx_ring_get(&r, out64k.data(), (uint16_t)out64k.size()) == 65533u);
    CHECK(memcmp(out64k.data(), huge.data(), 65533u) == 0);
    CHECK(r.used == 0u && r.items == 0u && r.dropped == 0u);
}

static void test_clear(void)
{
    uint8_t buf[128];
    uint8_t out[128];
    btc_rx_ring_t r;
    btc_rx_ring_init(&r, buf, sizeof(buf));
    seek_offset(r, 110u);

    auto a = make_item(30u, 1u);
    auto b = make_item(40u, 2u);
    auto c = make_item(80u, 3u); /* too big: bumps dropped */
    CHECK(btc_rx_ring_put(&r, a.data(), (uint16_t)a.size()));
    CHECK(btc_rx_ring_put(&r, b.data(), (uint16_t)b.size()));
    CHECK(!btc_rx_ring_put(&r, c.data(), (uint16_t)c.size()));
    CHECK(r.r == 110u && r.w != 0u && r.used == 74u && r.items == 2u && r.dropped == 1u);

    btc_rx_ring_clear(&r);
    CHECK(r.buf == buf && r.size == sizeof(buf));
    CHECK(r.r == 0u && r.w == 0u && r.used == 0u && r.items == 0u && r.dropped == 1u);
    CHECK(btc_rx_ring_get(&r, out, sizeof(out)) == 0u);
    CHECK(r.dropped == 1u);

    CHECK(btc_rx_ring_put(&r, c.data(), (uint16_t)c.size()));
    CHECK(btc_rx_ring_get(&r, out, sizeof(out)) == c.size());
    CHECK(memcmp(out, c.data(), c.size()) == 0);
    check_invariants(r);
}

static void run_random_model(uint32_t ring_size, uint32_t ops, uint32_t seed)
{
    std::vector<uint8_t> buf(ring_size);
    std::vector<uint8_t> out(kRxItemMax);
    btc_rx_ring_t r;
    btc_rx_ring_init(&r, buf.data(), ring_size);

    std::deque<std::vector<uint8_t>> model;
    uint32_t model_used = 0u;
    uint32_t model_dropped = 0u;
    std::mt19937 rng(seed);
    uint32_t seq = 1u;
    uint32_t puts_ok = 0u, puts_full = 0u, gets_ok = 0u, clears = 0u;

    for (uint32_t op = 0u; op < ops; op++) {
        const uint32_t roll = rng() % 1000u;
        if (roll < 2u) {
            btc_rx_ring_clear(&r);
            model.clear();
            model_used = 0u;
            clears++;
        } else if (roll < 520u) {
            /* Biased toward short HCI events (7..30), plus tiny, medium and max-length items. */
            uint16_t len;
            const uint32_t kind = rng() % 10u;
            if (kind < 5u) {
                len = (uint16_t)(7u + (rng() % 24u));
            } else if (kind < 7u) {
                len = (uint16_t)(1u + (rng() % 6u));
            } else if (kind < 9u) {
                len = (uint16_t)(31u + (rng() % 225u));
            } else {
                const uint32_t max_len = ring_size > 2u ? (ring_size - 2u < kRxItemMax ? ring_size - 2u : (uint32_t)kRxItemMax) : 1u;
                len = (uint16_t)(rng() % 2u ? max_len : (1u + (rng() % max_len)));
            }
            auto v = make_item(len, seq++);
            const bool fit = ((uint32_t)len + 2u) <= (ring_size - model_used);
            const bool ok = btc_rx_ring_put(&r, v.data(), len);
            CHECK(ok == fit);
            if (fit) {
                model.push_back(std::move(v));
                model_used += (uint32_t)len + 2u;
                puts_ok++;
            } else {
                model_dropped++;
                puts_full++;
            }
        } else {
            const uint16_t got = btc_rx_ring_get(&r, out.data(), (uint16_t)out.size());
            if (model.empty()) {
                CHECK(got == 0u);
            } else {
                const auto &front = model.front();
                CHECK(got == front.size());
                CHECK(memcmp(out.data(), front.data(), got) == 0);
                model_used -= (uint32_t)front.size() + 2u;
                model.pop_front();
                gets_ok++;
            }
        }

        CHECK(r.items == model.size());
        CHECK(r.used == model_used);
        CHECK(r.dropped == model_dropped);
        check_invariants(r);
    }

    while (!model.empty()) {
        const uint16_t got = btc_rx_ring_get(&r, out.data(), (uint16_t)out.size());
        const auto &front = model.front();
        CHECK(got == front.size());
        CHECK(memcmp(out.data(), front.data(), got) == 0);
        model_used -= (uint32_t)front.size() + 2u;
        model.pop_front();
    }
    CHECK(r.items == 0u && r.used == 0u && btc_rx_ring_get(&r, out.data(), (uint16_t)out.size()) == 0u);
    printf("  random ring %u B, %u ops: %u puts (%u full), %u gets, %u clears\n",
           ring_size, ops, puts_ok, puts_full, gets_ok, clears);
}

int main(void)
{
    test_order();
    test_wrap_every_offset();
    test_exact_fill_and_full();
    test_longest_and_oversize_get();
    test_clear();
    run_random_model(2048u, 200000u, 0x12345678u);
    run_random_model(137u, 50000u, 0x9E3779B9u);
    printf(s_failed ? "test_rx_ring: %d FAILED\n" : "test_rx_ring: ALL PASS\n", s_failed);
    return s_failed != 0;
}
