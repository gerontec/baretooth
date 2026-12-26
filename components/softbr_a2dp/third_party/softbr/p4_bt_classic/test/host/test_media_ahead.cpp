/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Host tests for ahead-of-time SBC encoding in btc_media_queue.h:
 *  - queue invariants, wrap at every head position, insert_due with ahead and open packets,
 *    drop_ahead, drop_due, full queue, and a 200,000-op random run against a deque model;
 *  - AAC-style use without ahead packets;
 *  - depth - 4 runtime cap when the queue is short;
 *  - fake-clock simulation of the stream task's rules: 110 ms stall with 100 ms ahead (no gap),
 *    random 20..300 ms stalls (no lost/doubled/reordered samples, silence only on true depletion,
 *    bitpool changes only between packets), non-paced drift control (level stays at target), and
 *    ring_clear interleavings.
 */
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <algorithm>
#include <deque>
#include <random>
#include <vector>

#include "btc_media_queue.h"
#include "btc_rate.h"

static int s_failed = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::printf("%s:%d: FAIL: %s\n", __FILE__, __LINE__, #c);         \
            s_failed++;                                                       \
        }                                                                     \
    } while (0)

struct ModelPkt {
    uint16_t             len    = 0u;
    uint8_t              frames = 0u;
    std::vector<uint8_t> data;
};

static ModelPkt make_pkt(uint16_t len, uint8_t frames, uint32_t tag)
{
    ModelPkt p;
    p.len    = len;
    p.frames = frames;
    p.data.resize(len);
    for (uint16_t i = 0u; i < len; i++) {
        p.data[i] = (uint8_t)((tag * 131u + i * 17u + frames * 7u + len) & 0xFFu);
    }
    return p;
}

struct QueueModel {
    std::deque<ModelPkt> due;
    std::deque<ModelPkt> ahead;
    bool                 has_open     = false;
    ModelPkt             open;
    uint8_t              open_target  = 0u;
    uint8_t              open_bitpool = 0u;
    uint32_t             dropped      = 0u;
    uint16_t             high_water   = 0u;

    void reset()
    {
        due.clear();
        ahead.clear();
        has_open     = false;
        open         = ModelPkt{};
        open_target  = 0u;
        open_bitpool = 0u;
        dropped      = 0u;
        high_water   = 0u;
    }

    void note_due()
    {
        if (due.size() > high_water) {
            high_water = (uint16_t)due.size();
        }
    }

    uint32_t ahead_frames() const
    {
        uint32_t sum = 0u;
        for (const auto &p : ahead) {
            sum += p.frames;
        }
        return sum;
    }
};

static void verify_queue(const btc_media_queue_t &q, const QueueModel &m)
{
    CHECK(q.head < BTC_MEDIA_QUEUE_DEPTH);
    CHECK(q.ahead == m.ahead.size());
    CHECK(btc_media_queue_due(&q) == m.due.size());
    CHECK(q.count == m.due.size() + m.ahead.size());
    CHECK(btc_media_queue_room(&q) == (uint16_t)(BTC_MEDIA_QUEUE_DEPTH - q.count));
    CHECK(q.dropped == m.dropped);
    CHECK(q.high_water == m.high_water);
    CHECK(q.ahead_frames == m.ahead_frames());
    CHECK(btc_media_queue_has_open(&q) == m.has_open);
    CHECK(btc_media_queue_coded_frames(&q) == m.ahead_frames() + (m.has_open ? m.open.frames : 0u));

    const btc_media_pkt_t *f = btc_media_queue_front(&q);
    if (m.due.empty()) {
        CHECK(f == nullptr);
    } else {
        CHECK(f != nullptr);
        if (f) {
            CHECK(f->len == m.due.front().len);
            CHECK(f->frames == m.due.front().frames);
            CHECK(std::memcmp(f->data, m.due.front().data.data(), f->len) == 0);
        }
    }

    for (size_t i = 0u; i < m.due.size(); i++) {
        const btc_media_pkt_t &s = q.slot[(q.head + i) % BTC_MEDIA_QUEUE_DEPTH];
        CHECK(s.len == m.due[i].len);
        CHECK(s.frames == m.due[i].frames);
        if (s.len == m.due[i].len && s.len > 0u) {
            CHECK(std::memcmp(s.data, m.due[i].data.data(), s.len) == 0);
        }
    }
    for (size_t i = 0u; i < m.ahead.size(); i++) {
        const btc_media_pkt_t &s = q.slot[(q.head + m.due.size() + i) % BTC_MEDIA_QUEUE_DEPTH];
        CHECK(s.len == m.ahead[i].len);
        CHECK(s.frames == m.ahead[i].frames);
        if (s.len == m.ahead[i].len && s.len > 0u) {
            CHECK(std::memcmp(s.data, m.ahead[i].data.data(), s.len) == 0);
        }
    }
    if (m.has_open) {
        CHECK(q.count < BTC_MEDIA_QUEUE_DEPTH);
        CHECK(q.open_target == m.open_target);
        CHECK(q.open_frames == m.open.frames);
        CHECK(q.open_len == m.open.len);
        CHECK(q.open_bitpool == m.open_bitpool);
        const btc_media_pkt_t &s = q.slot[(q.head + q.count) % BTC_MEDIA_QUEUE_DEPTH];
        if (q.open_len > 0u) {
            CHECK(std::memcmp(s.data, m.open.data.data(), q.open_len) == 0);
        }
    } else {
        CHECK(q.open_target == 0u && q.open_frames == 0u && q.open_len == 0u);
    }
}

static void seek_head(btc_media_queue_t &q, uint16_t target_head)
{
    btc_media_queue_reset(&q);
    uint8_t dummy[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    for (uint16_t i = 0u; i < target_head; i++) {
        CHECK(btc_media_queue_push(&q, dummy, 8u, 1u));
        btc_media_queue_pop(&q);
    }
    q.high_water = 0u;
    q.dropped    = 0u;
    CHECK(q.head == target_head && q.count == 0u && q.ahead == 0u);
}

static void test_config_helpers(void)
{
    static_assert(BTC_MEDIA_AHEAD_MIN_DEPTH(0u) == 0u, "0 ms needs 0 depth");
    static_assert(BTC_MEDIA_AHEAD_MIN_DEPTH(100u) == 16u, "100 ms at 3 frames/pkt @ 44.1 kHz + 4 due = 16");
    static_assert(BTC_MEDIA_AHEAD_MIN_DEPTH(200u) == 27u, "200 ms + 4 due = 27");
    static_assert(BTC_MEDIA_AHEAD_MIN_DEPTH(400u) == 50u, "400 ms + 4 due = 50");

    CHECK(btc_media_ahead_limit_samples(0u, 44100u) == 0u);
    CHECK(btc_media_ahead_limit_samples(100u, 44100u) == 4410u);
    CHECK(btc_media_ahead_limit_samples(100u, 48000u) == 4800u);
    CHECK(btc_media_ahead_limit_samples(100u, 32000u) == 3200u);

    CHECK(BTC_MEDIA_RING_PACE(8192u, 2205u, 0u) == 2205u);
    CHECK(BTC_MEDIA_RING_PACE(1024u, 2205u, 100u) == 512u);
    CHECK(BTC_MEDIA_RING_PACE(1500u, 2205u, 100u) == 640u);
    CHECK(BTC_MEDIA_RING_PACE(8192u, 2205u, 100u) == 2205u);
}

/* Wrap at every head position: due + ahead + open, insert_due across wrap, full queue, drop_ahead. */
static void test_wrap_every_head(void)
{
    static btc_media_queue_t q;
    QueueModel m;
    uint32_t tag = 1u;

    for (uint16_t h = 0u; h < BTC_MEDIA_QUEUE_DEPTH; h++) {
        seek_head(q, h);
        m.reset();

        /* Put 2 due packets. */
        for (int i = 0; i < 2; i++) {
            ModelPkt p = make_pkt((uint16_t)(40u + i * 19u), 3u, tag++);
            CHECK(btc_media_queue_push(&q, p.data.data(), p.len, p.frames));
            m.due.push_back(p);
            m.note_due();
        }
        /* Put 2 ahead packets. */
        for (int i = 0; i < 2; i++) {
            ModelPkt p = make_pkt((uint16_t)(70u + i * 23u), 5u, tag++);
            btc_media_pkt_t *slot = btc_media_queue_tail(&q);
            slot->len    = p.len;
            slot->frames = p.frames;
            std::memcpy(slot->data, p.data.data(), p.len);
            btc_media_queue_commit_ahead(&q);
            m.ahead.push_back(p);
        }
        /* Open a packet with 2 frames written into it. */
        CHECK(btc_media_queue_open_begin(&q, 4u, 28u) != nullptr);
        m.has_open     = true;
        m.open         = ModelPkt{};
        m.open_target  = 4u;
        m.open_bitpool = 28u;
        for (int i = 0; i < 2; i++) {
            ModelPkt fr = make_pkt(69u, 1u, tag++);
            uint16_t room = 0u;
            uint8_t *buf  = btc_media_queue_open_buf(&q, &room);
            CHECK(room >= fr.len);
            std::memcpy(buf, fr.data.data(), fr.len);
            CHECK(btc_media_queue_open_add(&q, fr.len));
            m.open.data.insert(m.open.data.end(), fr.data.begin(), fr.data.end());
            m.open.len = (uint16_t)(m.open.len + fr.len);
            m.open.frames++;
        }
        verify_queue(q, m);

        /* insert_due between due and ahead+open, filling up to capacity - 1 (leaving 1 slot for open). */
        while (btc_media_queue_room(&q) >= 2u) {
            ModelPkt ins = make_pkt(97u, 4u, tag++);
            btc_media_pkt_t *dst = btc_media_queue_insert_due(&q);
            CHECK(dst != nullptr);
            dst->len    = ins.len;
            dst->frames = ins.frames;
            std::memcpy(dst->data, ins.data.data(), ins.len);
            m.due.push_back(ins);
            m.note_due();
            verify_queue(q, m);
        }
        /* Now room == 1 and open packet is present: insert_due must refuse without corrupting anything. */
        CHECK(btc_media_queue_room(&q) == 1u);
        CHECK(btc_media_queue_insert_due(&q) == nullptr);
        verify_queue(q, m);

        /* Drop oldest due packet, then insert_due must succeed. */
        uint8_t df = 0xFFu;
        CHECK(btc_media_queue_drop_due(&q, &df));
        CHECK(df == m.due.front().frames);
        m.due.pop_front();
        m.dropped++;
        {
            ModelPkt ins = make_pkt(63u, 2u, tag++);
            btc_media_pkt_t *dst = btc_media_queue_insert_due(&q);
            CHECK(dst != nullptr);
            dst->len    = ins.len;
            dst->frames = ins.frames;
            std::memcpy(dst->data, ins.data.data(), ins.len);
            m.due.push_back(ins);
            m.note_due();
        }
        verify_queue(q, m);

        /* drop_ahead forgets ahead + open, keeping all due packets intact. */
        btc_media_queue_drop_ahead(&q);
        m.ahead.clear();
        m.has_open     = false;
        m.open         = ModelPkt{};
        m.open_target  = 0u;
        m.open_bitpool = 0u;
        verify_queue(q, m);

        /* Pop all due packets; then front is NULL and pop is a no-op. */
        while (!m.due.empty()) {
            btc_media_queue_pop(&q);
            m.due.pop_front();
            verify_queue(q, m);
        }
        btc_media_queue_pop(&q);
        CHECK(btc_media_queue_front(&q) == nullptr);
    }
}

/* 200,000 random operations checked against QueueModel. */
static void test_random_model(void)
{
    static btc_media_queue_t q;
    btc_media_queue_reset(&q);
    QueueModel m;
    std::mt19937 rng(0xA4EAD001u);
    uint32_t tag = 1u;

    for (uint32_t step = 0u; step < 200000u; step++) {
        const uint32_t op = rng() % 100u;

        if (op < 20u) {
            /* Encode one frame into open packet (begin if none), commit as ahead when full. */
            if (!m.has_open) {
                if (btc_media_queue_room(&q) >= 1u) {
                    const uint8_t target = (uint8_t)(1u + rng() % 7u);
                    const uint8_t bp     = (uint8_t)(18u + rng() % 35u);
                    CHECK(btc_media_queue_open_begin(&q, target, bp) != nullptr);
                    m.has_open     = true;
                    m.open         = ModelPkt{};
                    m.open_target  = target;
                    m.open_bitpool = bp;
                }
            } else {
                const uint16_t max_fr = (uint16_t)(BTC_MEDIA_PKT_MAX - m.open.len);
                if (max_fr >= 20u) {
                    const uint16_t fl = (uint16_t)(20u + rng() % std::min<uint16_t>(60u, (uint16_t)(max_fr - 19u)));
                    ModelPkt fr = make_pkt(fl, 1u, tag++);
                    uint16_t room = 0u;
                    uint8_t *buf  = btc_media_queue_open_buf(&q, &room);
                    CHECK(room == max_fr);
                    std::memcpy(buf, fr.data.data(), fl);
                    CHECK(btc_media_queue_open_add(&q, fl));
                    m.open.data.insert(m.open.data.end(), fr.data.begin(), fr.data.end());
                    m.open.len = (uint16_t)(m.open.len + fl);
                    m.open.frames++;
                    if (btc_media_queue_open_full(&q)) {
                        if (m.ahead.empty() && (rng() % 3u == 0u)) {
                            btc_media_queue_commit(&q);
                            m.due.push_back(m.open);
                            m.note_due();
                        } else {
                            btc_media_queue_commit_ahead(&q);
                            m.ahead.push_back(m.open);
                        }
                        m.has_open     = false;
                        m.open         = ModelPkt{};
                        m.open_target  = 0u;
                        m.open_bitpool = 0u;
                    }
                } else {
                    btc_media_queue_open_discard(&q);
                    m.has_open     = false;
                    m.open         = ModelPkt{};
                    m.open_target  = 0u;
                    m.open_bitpool = 0u;
                }
            }
        } else if (op < 35u) {
            /* Release oldest ahead packet. */
            const btc_media_pkt_t *rel = btc_media_queue_release(&q);
            if (m.ahead.empty()) {
                CHECK(rel == nullptr);
            } else {
                CHECK(rel != nullptr);
                if (rel) {
                    CHECK(rel->len == m.ahead.front().len);
                    CHECK(rel->frames == m.ahead.front().frames);
                    CHECK(std::memcmp(rel->data, m.ahead.front().data.data(), rel->len) == 0);
                }
                m.due.push_back(m.ahead.front());
                m.ahead.pop_front();
                m.note_due();
            }
        } else if (op < 55u) {
            /* Pop oldest due packet. */
            btc_media_queue_pop(&q);
            if (!m.due.empty()) {
                m.due.pop_front();
            }
        } else if (op < 70u) {
            /* insert_due (between due and ahead/open). */
            const uint16_t need = (uint16_t)(1u + (m.has_open ? 1u : 0u));
            btc_media_pkt_t *dst = btc_media_queue_insert_due(&q);
            if (BTC_MEDIA_QUEUE_DEPTH - (m.due.size() + m.ahead.size()) < need) {
                CHECK(dst == nullptr);
            } else {
                CHECK(dst != nullptr);
                const uint16_t len = (uint16_t)(1u + rng() % BTC_MEDIA_PKT_MAX);
                const uint8_t  fr  = (uint8_t)(1u + rng() % 15u);
                ModelPkt p = make_pkt(len, fr, tag++);
                dst->len    = p.len;
                dst->frames = p.frames;
                std::memcpy(dst->data, p.data.data(), p.len);
                m.due.push_back(p);
                m.note_due();
            }
        } else if (op < 80u) {
            /* push due packet. */
            const uint16_t len = (uint16_t)(1u + rng() % BTC_MEDIA_PKT_MAX);
            const uint8_t  fr  = (uint8_t)(rng() % 16u);
            ModelPkt p = make_pkt(len, fr, tag++);
            const uint16_t need = (uint16_t)(1u + (m.has_open ? 1u : 0u));
            const bool has_room = (BTC_MEDIA_QUEUE_DEPTH - (m.due.size() + m.ahead.size())) >= need;
            const bool can_drop = !m.due.empty() &&
                                  (BTC_MEDIA_QUEUE_DEPTH - (m.due.size() - 1u + m.ahead.size())) >= need;
            const bool ok = btc_media_queue_push(&q, p.data.data(), p.len, p.frames);
            if (has_room || can_drop) {
                CHECK(ok);
                if (!has_room) {
                    m.due.pop_front();
                    m.dropped++;
                }
                m.due.push_back(p);
                m.note_due();
            } else {
                CHECK(!ok);
            }
        } else if (op < 88u) {
            /* drop_due. */
            uint8_t df = 0xAAu;
            const bool ok = btc_media_queue_drop_due(&q, &df);
            if (m.due.empty()) {
                CHECK(!ok);
            } else {
                CHECK(ok);
                CHECK(df == m.due.front().frames);
                m.due.pop_front();
                m.dropped++;
            }
        } else if (op < 96u) {
            /* drop_ahead. */
            btc_media_queue_drop_ahead(&q);
            m.ahead.clear();
            m.has_open     = false;
            m.open         = ModelPkt{};
            m.open_target  = 0u;
            m.open_bitpool = 0u;
        } else {
            /* reset. */
            btc_media_queue_reset(&q);
            m.reset();
        }

        verify_queue(q, m);
    }
}

/* AAC-style use: tail + commit + front + pop, frames = 0 or 1, never any ahead packets. */
static void test_aac_style_use(void)
{
    static btc_media_queue_t q;
    btc_media_queue_reset(&q);
    std::deque<ModelPkt> model;
    std::mt19937 rng(0xAAC12345u);
    uint32_t tag = 1u;

    for (uint32_t step = 0u; step < 20000u; step++) {
        const uint32_t op = rng() % 10u;
        if (op < 5u) {
            /* Queue an AAC access unit split into 1..4 fragments if room fits all. */
            const uint8_t np = (uint8_t)(1u + rng() % 4u);
            if (np <= btc_media_queue_room(&q)) {
                for (uint8_t i = 0u; i < np; i++) {
                    const uint16_t len = (uint16_t)(12u + rng() % (BTC_MEDIA_PKT_MAX - 12u));
                    const uint8_t  fr  = (i + 1u == np) ? 1u : 0u;
                    ModelPkt p = make_pkt(len, fr, tag++);
                    btc_media_pkt_t *dst = btc_media_queue_tail(&q);
                    dst->len    = p.len;
                    dst->frames = p.frames;
                    std::memcpy(dst->data, p.data.data(), p.len);
                    btc_media_queue_commit(&q);
                    model.push_back(p);
                }
            }
        } else if (op < 9u) {
            const btc_media_pkt_t *f = btc_media_queue_front(&q);
            if (model.empty()) {
                CHECK(f == nullptr);
            } else {
                CHECK(f != nullptr);
                if (f) {
                    CHECK(f->len == model.front().len);
                    CHECK(f->frames == model.front().frames);
                    CHECK(std::memcmp(f->data, model.front().data.data(), f->len) == 0);
                }
                btc_media_queue_pop(&q);
                model.pop_front();
            }
        } else {
            btc_media_queue_reset(&q);
            model.clear();
        }
        CHECK(q.ahead == 0u);
        CHECK(btc_media_queue_due(&q) == q.count);
        CHECK(q.count == model.size());
        CHECK(btc_media_queue_coded_frames(&q) == 0u);
    }
}

/* Runtime depth - 4 cap when the ahead limit would exceed the queue. */
static void test_depth_reserve_cap(void)
{
    static btc_media_queue_t q;
    btc_media_queue_reset(&q);
    const uint32_t huge_limit = btc_media_ahead_limit_samples(400u, 48000u);

    while (btc_media_queue_can_encode_ahead(&q, 128u, huge_limit)) {
        CHECK(btc_media_queue_open_begin(&q, 3u, 18u) != nullptr);
        for (int f = 0; f < 3; f++) {
            uint16_t room = 0u;
            uint8_t *buf  = btc_media_queue_open_buf(&q, &room);
            std::memset(buf, 0x55, 49u);
            CHECK(btc_media_queue_open_add(&q, 49u));
        }
        btc_media_queue_commit_ahead(&q);
    }
    CHECK(q.ahead == BTC_MEDIA_QUEUE_DEPTH - BTC_MEDIA_DUE_RESERVE);
    CHECK(btc_media_queue_room(&q) == BTC_MEDIA_DUE_RESERVE);

    /* With due packets present, room < 3 also stops ahead encoding. */
    btc_media_queue_reset(&q);
    uint8_t dummy[49] = {};
    for (uint16_t i = 0u; i < BTC_MEDIA_QUEUE_DEPTH - 2u; i++) {
        CHECK(btc_media_queue_push(&q, dummy, 49u, 3u));
    }
    CHECK(btc_media_queue_room(&q) == 2u);
    CHECK(!btc_media_queue_can_encode_ahead(&q, 128u, huge_limit));
    btc_media_queue_pop(&q);
    CHECK(btc_media_queue_room(&q) == 3u);
    CHECK(btc_media_queue_can_encode_ahead(&q, 128u, huge_limit));
}

/* ---- Fake-clock simulation of stream_worker_task's rules ---- */

static constexpr uint16_t kSimSpf    = 128u;
static constexpr uint32_t kSimRate   = 44100u;
static constexpr size_t   kSimTarget = 2205u;
static constexpr size_t   kSimRing   = 1024u;

/* Each tagged SBC frame stores: [0..3] frame_id (0 = silence), [4] bitpool, [5] target_frames, padded to fbytes. */
static uint16_t sim_frame_bytes(uint8_t bitpool)
{
    return (uint16_t)(13u + 2u * bitpool); /* 16-block 8-subband joint stereo */
}

static uint32_t read_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

struct SimHost {
    btc_media_queue_t     q{};
    std::deque<uint32_t>  ring_samples; /* per-sample audio frame id (each frame of 128 carries its id) */
    bool                  primed         = false;
    int64_t               last_write_us  = 0;
    uint8_t               cur_bitpool    = 28u;
    uint8_t               want_bitpool   = 28u;
    uint32_t              ahead_ms       = 100u;
    uint16_t              mtu            = 668u;
    int64_t               next_deadline  = 0;
    uint32_t              frac_rem_ns    = 0u;
    uint32_t              underruns      = 0u;
    uint32_t              tx_drops       = 0u;
    uint32_t              dropped_frames = 0u;
    std::atomic<uint32_t> ahead_samples{0u};
    std::atomic<uint32_t> clear_req{0u};
    std::atomic<uint32_t> clear_ack{0u};

    /* Emitted audio record (controller receives due packets). */
    struct OutFrame {
        uint32_t id;        /* 0 = silence */
        uint8_t  bitpool;
        bool     had_audio; /* level > 0 when this silence frame was scheduled */
    };
    std::vector<OutFrame> emitted;

    void init(uint32_t ms = 100u, uint8_t bp = 28u, uint16_t peer_mtu = 668u)
    {
        mtu = peer_mtu;
        btc_media_queue_reset(&q);
        ring_samples.clear();
        primed         = false;
        last_write_us  = 0;
        cur_bitpool    = bp;
        want_bitpool   = bp;
        ahead_ms       = ms;
        next_deadline  = 0;
        frac_rem_ns    = 0u;
        underruns      = 0u;
        tx_drops       = 0u;
        dropped_frames = 0u;
        ahead_samples.store(0u);
        clear_req.store(0u);
        clear_ack.store(0u);
        emitted.clear();
    }

    uint32_t ahead_samples_now() const
    {
        if (ahead_ms == 0u) {
            return 0u;
        }
        const uint32_t req = clear_req.load(std::memory_order_acquire);
        const uint32_t ack = clear_ack.load(std::memory_order_acquire);
        if (req != ack) {
            return 0u;
        }
        const uint32_t s = ahead_samples.load(std::memory_order_acquire);
        if (clear_req.load(std::memory_order_acquire) != ack) {
            return 0u;
        }
        return s;
    }

    bool sync_clear()
    {
        if (ahead_ms == 0u) {
            return false;
        }
        const uint32_t req = clear_req.load(std::memory_order_acquire);
        if (req == clear_ack.load(std::memory_order_relaxed)) {
            return false;
        }
        btc_media_queue_drop_ahead(&q);
        ahead_samples.store(0u, std::memory_order_release);
        clear_ack.store(req, std::memory_order_release);
        return true;
    }

    void ring_clear()
    {
        ring_samples.clear();
        primed = false;
        if (ahead_ms != 0u) {
            clear_req.fetch_add(1u, std::memory_order_acq_rel);
        }
    }

    size_t write_frames(uint32_t &next_id, size_t count_frames, int64_t now_us)
    {
        last_write_us = now_us;
        size_t written = 0u;
        while (written < count_frames && ring_samples.size() + kSimSpf <= kSimRing) {
            const uint32_t id = next_id++;
            for (uint16_t s = 0u; s < kSimSpf; s++) {
                ring_samples.push_back(id);
            }
            written++;
        }
        return written;
    }

    uint8_t cur_packing() const
    {
        uint8_t k = 1u, m = 1u;
        CHECK(btc_rate_packing(sim_frame_bytes(cur_bitpool), 168u, mtu, &k, &m));
        return k;
    }

    void encode_tagged(uint8_t *out, uint16_t fbytes, uint32_t id, uint8_t bp, uint8_t target)
    {
        std::memset(out, 0, fbytes);
        write_u32(out, id);
        out[4] = bp;
        out[5] = target;
    }

    /* Send due packets to the fake controller (if `link_open`). */
    void drain_due(bool link_open)
    {
        if (!link_open) {
            return;
        }
        for (const btc_media_pkt_t *p = btc_media_queue_front(&q); p != nullptr; p = btc_media_queue_front(&q)) {
            CHECK(p->frames > 0u);
            const uint16_t fbytes = (uint16_t)(p->len / p->frames);
            CHECK(p->len == (uint16_t)(fbytes * p->frames));
            const uint8_t pkt_bp     = p->data[4];
            const uint8_t pkt_target = p->data[5];
            CHECK(fbytes == sim_frame_bytes(pkt_bp));
            CHECK(p->frames == pkt_target);
            for (uint8_t f = 0u; f < p->frames; f++) {
                const uint8_t *fp = &p->data[f * fbytes];
                /* Every frame in a packet must share the same bitpool and target. */
                CHECK(fp[4] == pkt_bp);
                CHECK(fp[5] == pkt_target);
                emitted.push_back({ read_u32(fp), pkt_bp, false });
            }
            btc_media_queue_pop(&q);
        }
    }

    /* Advance deadline exactly as btc_host.cpp does. */
    void advance_deadline(uint8_t pkt_frames)
    {
        const size_t step_pcm = (size_t)pkt_frames * (size_t)kSimSpf;
        const uint64_t total_ns = (uint64_t)step_pcm * 1000000000ULL + (uint64_t)frac_rem_ns;
        const uint64_t step_ns  = total_ns / (uint64_t)kSimRate;
        frac_rem_ns   = (uint32_t)(total_ns % (uint64_t)kSimRate);
        next_deadline += (int64_t)(step_ns / 1000ULL);
    }

    /* One turn of stream_worker_task at fake time `now_us`. Returns true if it encoded one ahead frame. */
    bool step(int64_t now_us, bool link_open, bool *encoded_ahead = nullptr)
    {
        if (encoded_ahead) {
            *encoded_ahead = false;
        }
        (void)sync_clear();

        if (!btc_media_queue_has_open(&q) && want_bitpool != cur_bitpool) {
            cur_bitpool = want_bitpool;
        }
        const uint8_t  frames_per_pkt = cur_packing();
        const uint16_t fbytes         = sim_frame_bytes(cur_bitpool);
        const uint32_t ahead_limit    = btc_media_ahead_limit_samples(ahead_ms, kSimRate);

        drain_due(link_open);

        if (next_deadline == 0 || now_us - next_deadline > 60000) {
            next_deadline = now_us;
            frac_rem_ns   = 0u;
        } else if (now_us < next_deadline) {
            if (ahead_ms != 0u && btc_media_queue_can_encode_ahead(&q, kSimSpf, ahead_limit)) {
                if (sync_clear()) {
                    return false;
                }
                if (ring_samples.size() >= kSimSpf) {
                    const uint32_t id = ring_samples.front();
                    for (uint16_t s = 0u; s < kSimSpf; s++) {
                        CHECK(ring_samples.front() == id);
                        ring_samples.pop_front();
                    }
                    uint16_t room = 0u;
                    uint8_t *out  = btc_media_queue_open_buf(&q, &room);
                    CHECK(room >= fbytes);
                    const uint8_t target = btc_media_queue_has_open(&q) ? q.open_target : frames_per_pkt;
                    encode_tagged(out, fbytes, id, cur_bitpool, target);
                    if (!btc_media_queue_has_open(&q)) {
                        CHECK(btc_media_queue_open_begin(&q, frames_per_pkt, cur_bitpool) != nullptr);
                    }
                    CHECK(btc_media_queue_open_add(&q, fbytes));
                    if (btc_media_queue_open_full(&q)) {
                        btc_media_queue_commit_ahead(&q);
                    }
                    ahead_samples.store(btc_media_queue_coded_frames(&q) * kSimSpf, std::memory_order_release);
                    if (encoded_ahead) {
                        *encoded_ahead = true;
                    }
                    return true;
                }
            }
            return false;
        }

        /* Deadline arrived! */
        (void)sync_clear();
        const bool writer_gone = now_us - last_write_us > 60000;
        bool underrun = false;
        size_t take = 0u;
        uint8_t pkt_frames = frames_per_pkt;
        const btc_media_deadline_action_t action = btc_media_deadline_decide(
            &q, ring_samples.size(), kSimSpf, frames_per_pkt,
            btc_media_prime_target(kSimTarget, BTC_MEDIA_RING_PACE(kSimRing, kSimTarget, ahead_ms), ahead_limit,
                                   (size_t)frames_per_pkt * kSimSpf),
            writer_gone,
            &primed, &underrun, &take, &pkt_frames);
        if (underrun) {
            underruns++;
        }

        if (action == BTC_MEDIA_DEADLINE_RELEASE) {
            const btc_media_pkt_t *rel = btc_media_queue_release(&q);
            CHECK(rel != nullptr);
            pkt_frames = rel->frames;
            ahead_samples.store(btc_media_queue_coded_frames(&q) * kSimSpf, std::memory_order_release);
            advance_deadline(pkt_frames);
        } else if (action == BTC_MEDIA_DEADLINE_INSERT_SILENCE) {
            advance_deadline(pkt_frames);
            const uint16_t need = (uint16_t)(1u + (btc_media_queue_has_open(&q) ? 1u : 0u));
            if (btc_media_queue_room(&q) < need) {
                uint8_t df = 0u;
                CHECK(btc_media_queue_drop_due(&q, &df));
                tx_drops++;
                dropped_frames += df;
            }
            btc_media_pkt_t *dst = btc_media_queue_insert_due(&q);
            CHECK(dst != nullptr);
            uint16_t len = 0u;
            for (uint8_t f = 0u; f < pkt_frames; f++) {
                encode_tagged(&dst->data[len], fbytes, 0u, cur_bitpool, pkt_frames);
                len = (uint16_t)(len + fbytes);
            }
            dst->len    = len;
            dst->frames = pkt_frames;
        } else {
            const uint8_t  already  = btc_media_queue_has_open(&q) ? q.open_frames : 0u;
            const uint16_t open_len = btc_media_queue_has_open(&q) ? q.open_len : 0u;
            if (already > 0u) {
                ahead_samples.store(0u, std::memory_order_release);
            }
            advance_deadline(pkt_frames);
            if (btc_media_queue_room(&q) == 0u) {
                uint8_t df = 0u;
                CHECK(btc_media_queue_drop_due(&q, &df));
                tx_drops++;
                dropped_frames += df;
            }
            btc_media_pkt_t *dst = btc_media_queue_tail(&q);
            uint16_t len = open_len;
            for (uint8_t f = already; f < pkt_frames; f++) {
                uint32_t id = 0u;
                if (take >= kSimSpf && ring_samples.size() >= kSimSpf) {
                    id = ring_samples.front();
                    for (uint16_t s = 0u; s < kSimSpf; s++) {
                        CHECK(ring_samples.front() == id);
                        ring_samples.pop_front();
                    }
                    take -= kSimSpf;
                }
                encode_tagged(&dst->data[len], fbytes, id, cur_bitpool, pkt_frames);
                len = (uint16_t)(len + fbytes);
            }
            dst->len    = len;
            dst->frames = pkt_frames;
            btc_media_queue_commit(&q);
        }

        drain_due(link_open);
        return false;
    }
};

/* With 100 ms ahead and a 1024-frame ring, repeated 110 ms writer stalls produce zero gaps. */
static void test_stall_110ms_no_gap(void)
{
    for (uint8_t bp : { (uint8_t)18u, (uint8_t)25u, (uint8_t)42u, (uint8_t)53u }) {
        static SimHost sim;
        sim.init(100u, bp);
        const size_t pace_target = BTC_MEDIA_RING_PACE(kSimRing, kSimTarget, sim.ahead_ms);
        CHECK(pace_target == 512u);

        uint32_t next_id = 1u;
        int64_t  stall_until_us = 0;
        bool     ever_played_audio = false;
        uint32_t expect_id = 1u;
        size_t   checked_out = 0u;
        uint32_t gaps_after_start = 0u;
        uint32_t stalls_done = 0u;

        /* Run 8 simulated seconds in 1 ms ticks, encoding up to 1 frame per tick (0.8 ms/frame on C3). */
        for (int64_t ms = 0; ms < 8000; ms++) {
            const int64_t now_us = ms * 1000;
            /* Trigger a 110 ms stall every 700 ms starting at 500 ms (once buffer is topped up). */
            if (ms >= 500 && (ms - 500) % 700 == 0 &&
                (size_t)btc_media_queue_coded_frames(&sim.q) * kSimSpf >=
                    btc_media_ahead_limit_samples(sim.ahead_ms, kSimRate)) {
                stall_until_us = now_us + 110000;
                stalls_done++;
            }
            /* Paced writer: writes up to 4 frames (512 samples) when ring <= pace_target. */
            if (now_us >= stall_until_us && sim.ring_samples.size() <= pace_target) {
                (void)sim.write_frames(next_id, 4u, now_us);
            }
            /* Stream task runs (at most 1 ahead frame per 1 ms tick, plus deadline). */
            bool enc = false;
            sim.step(now_us, true, &enc);
            if (enc && now_us >= sim.next_deadline) {
                sim.step(now_us, true, nullptr);
            }

            while (checked_out < sim.emitted.size()) {
                const uint32_t id = sim.emitted[checked_out++].id;
                if (id == 0u) {
                    if (ever_played_audio) {
                        gaps_after_start++;
                    }
                } else {
                    ever_played_audio = true;
                    CHECK(id == expect_id);
                    expect_id++;
                }
            }
        }
        CHECK(stalls_done >= 5u);
        CHECK(ever_played_audio);
        CHECK(gaps_after_start == 0u);
        CHECK(sim.underruns == 0u);
        CHECK(expect_id > 2000u);
    }
}

/* Random stalls of 20 to 300 ms with bitpool changes: no sample lost, doubled, or reordered, and silence appears
 * only when the total level genuinely ran out. */
static void test_random_stalls_20_to_300ms(void)
{
    static SimHost sim;
    sim.init(100u, 34u);
    const size_t pace_target = BTC_MEDIA_RING_PACE(kSimRing, kSimTarget, sim.ahead_ms);
    const uint8_t bitpools[] = { 18u, 20u, 23u, 25u, 28u, 34u, 42u, 46u, 53u };

    std::mt19937 rng(0x57A11001u);
    uint32_t next_id = 1u;
    uint32_t expect_id = 1u;
    size_t   checked_out = 0u;
    int64_t  stall_until_us = 0;
    int64_t  next_stall_ms  = 400;
    bool     ever_audio     = false;
    uint32_t silence_gaps   = 0u;
    uint32_t short_stalls   = 0u;
    uint32_t long_stalls    = 0u;
    bool     in_short_stall = false;
    uint32_t short_stall_gaps = 0u;

    for (int64_t ms = 0; ms < 40000; ms++) {
        const int64_t now_us = ms * 1000;

        /* Change target bitpool every 250 ms to exercise open-packet bitpool pinning. */
        if (ms > 0 && ms % 250 == 0) {
            sim.want_bitpool = bitpools[rng() % (sizeof(bitpools) / sizeof(bitpools[0]))];
        }

        if (ms == next_stall_ms) {
            const int64_t dur_ms = 20 + (int64_t)(rng() % 281u); /* 20..300 ms */
            stall_until_us = now_us + dur_ms * 1000;
            const size_t level_at_stall = sim.ring_samples.size() +
                                          (size_t)btc_media_queue_coded_frames(&sim.q) * kSimSpf;
            const int64_t cushion_ms = (int64_t)(level_at_stall * 1000u / kSimRate);
            in_short_stall = sim.primed && (dur_ms + 10 < cushion_ms);
            if (in_short_stall) {
                short_stalls++;
            } else if (dur_ms >= 180) {
                long_stalls++;
            }
            next_stall_ms = ms + dur_ms + 250 + (int64_t)(rng() % 350u);
        }

        if (now_us >= stall_until_us) {
            in_short_stall = false;
            if (sim.ring_samples.size() <= pace_target) {
                (void)sim.write_frames(next_id, 4u, now_us);
            }
        }

        const size_t before_out = sim.emitted.size();
        const bool   primed_before = sim.primed;
        const size_t level_before  = sim.ring_samples.size() +
                                     (size_t)btc_media_queue_coded_frames(&sim.q) * kSimSpf;

        bool enc = false;
        sim.step(now_us, true, &enc);
        if (enc && now_us >= sim.next_deadline) {
            sim.step(now_us, true, nullptr);
        }

        /* Never exceed depth - 4 ahead packets. */
        CHECK(sim.q.ahead <= BTC_MEDIA_QUEUE_DEPTH - BTC_MEDIA_DUE_RESERVE);

        while (checked_out < sim.emitted.size()) {
            const uint32_t id = sim.emitted[checked_out++].id;
            if (id == 0u) {
                if (ever_audio) {
                    silence_gaps++;
                    if (in_short_stall) {
                        short_stall_gaps++;
                    }
                    /* Silence after audio may only appear when not primed (level ran out). */
                    if (checked_out > before_out) {
                        CHECK(!sim.primed);
                        if (primed_before) {
                            /* Must have genuinely run out of samples for a full packet! */
                            CHECK(level_before < (size_t)sim.cur_packing() * kSimSpf);
                        }
                    }
                }
            } else {
                ever_audio = true;
                CHECK(id == expect_id);
                expect_id++;
            }
        }
    }

    /* Flush remaining samples by letting writer stay gone for 300 ms. */
    const int64_t end_ms = 40000;
    for (int64_t ms = end_ms; ms < end_ms + 300; ms++) {
        sim.step(ms * 1000, true, nullptr);
    }
    while (checked_out < sim.emitted.size()) {
        const uint32_t id = sim.emitted[checked_out++].id;
        if (id != 0u) {
            CHECK(id == expect_id);
            expect_id++;
        }
    }
    /* Every single frame ever written must have come out in exact order! */
    CHECK(expect_id == next_id);
    CHECK(short_stalls > 5u);
    CHECK(long_stalls > 5u);
    CHECK(short_stall_gaps == 0u);
    CHECK(silence_gaps > 0u);
}

/* Non-paced writer with +-200 ppm clock skew: drift control uses level = ring + open + ahead,
 * so encoding ahead adds no delay compared to ahead_ms = 0 (level stays around kPcmTargetFrames)
 * and the 1024-frame ring never overflows. */
static double run_non_paced_drift(int skew_ppm, uint32_t ahead_ms, size_t ring_cap, uint32_t *out_dropped,
                                  uint32_t *out_underruns, size_t *out_max_ring)
{
    static SimHost sim;
    sim.init(ahead_ms, 28u);

    const uint32_t in_rate   = 48000u;
    const uint32_t base_step = (uint32_t)(((uint64_t)in_rate << 16) / (uint64_t)kSimRate);
    uint32_t phase_q16 = 0u;
    double   in_acc    = 0.0;
    const double in_per_ms = (double)in_rate * (1.0 + (double)skew_ppm / 1e6) / 1000.0;
    uint32_t dropped   = 0u;
    uint64_t level_sum = 0u;
    uint32_t level_cnt = 0u;
    size_t   max_ring  = 0u;
    uint32_t dummy_id  = 1u;

    for (int64_t ms = 0; ms < 20000; ms++) {
        const int64_t now_us = ms * 1000;
        /* Non-paced writer writes every 10 ms on its own clock. */
        if (ms % 10 == 0) {
            in_acc += in_per_ms * 10.0;
            const size_t in_frames = (size_t)in_acc;
            in_acc -= (double)in_frames;
            sim.last_write_us = now_us;

            uint32_t step_q16 = base_step;
            if (sim.primed) {
                const size_t  level = sim.ring_samples.size() + (size_t)sim.ahead_samples_now();
                const int32_t off   = ((int32_t)level - (int32_t)kSimTarget) / 64;
                const int32_t lim   = (int32_t)(step_q16 / 1000u);
                step_q16 = (uint32_t)((int32_t)step_q16 + std::clamp(off, -lim, lim));
            }
            size_t idx = 0u;
            while (idx < in_frames && sim.ring_samples.size() < ring_cap) {
                while (phase_q16 < 65536u && sim.ring_samples.size() < ring_cap) {
                    sim.ring_samples.push_back(dummy_id);
                    phase_q16 += step_q16;
                }
                while (phase_q16 >= 65536u && idx < in_frames) {
                    phase_q16 -= 65536u;
                    idx++;
                }
            }
            dropped += (uint32_t)(in_frames - idx);
            if (sim.ring_samples.size() > max_ring) {
                max_ring = sim.ring_samples.size();
            }
        }

        /* Stream task runs up to 1 frame per 1 ms tick. */
        bool enc = false;
        sim.step(now_us, true, &enc);
        if (enc && now_us >= sim.next_deadline) {
            sim.step(now_us, true, nullptr);
        }

        if (ms >= 2000) {
            const size_t level = sim.ring_samples.size() + (size_t)sim.ahead_samples_now();
            level_sum += level;
            level_cnt++;
        }
    }

    *out_dropped   = dropped;
    *out_underruns = sim.underruns;
    *out_max_ring  = max_ring;
    return (double)level_sum / (double)level_cnt;
}

static void test_non_paced_drift_control(void)
{
    for (int skew_ppm : { -200, 0, 200 }) {
        uint32_t drop0 = 0u, under0 = 0u, drop1 = 0u, under1 = 0u;
        size_t   max0  = 0u, max1   = 0u;
        const double avg0 = run_non_paced_drift(skew_ppm, 0u, 8192u, &drop0, &under0, &max0);
        const double avg1 = run_non_paced_drift(skew_ppm, 100u, kSimRing, &drop1, &under1, &max1);

        CHECK(drop0 == 0u && under0 == 0u);
        CHECK(drop1 == 0u && under1 == 0u);
        CHECK(max1 <= kSimRing);
        /* Encoding ahead must not add delay for a non-paced writer: level stays at the same baseline. */
        const double diff = avg1 > avg0 ? avg1 - avg0 : avg0 - avg1;
        CHECK(diff < 100.0);
        CHECK(avg1 < 2500.0);
    }
}

/* Rule 7: ring_clear interleavings. No pre-clear ahead/open audio leaks after clear, and no post-clear audio is lost. */
static void test_ring_clear_interleavings(void)
{
    static SimHost sim;

    /* Interleaving A: due packets survive ring_clear; ahead + open are dropped; Track 2 written immediately before
     * stream task wakes up is NOT lost and plays cleanly; ahead_samples_now() is 0 immediately after ring_clear. */
    {
        sim.init(100u, 28u);
        uint32_t t1 = 1000u;
        const int64_t t0 = 10000;
        /* Prime and build due + ahead + open packets of Track 1 (ids 1000..). */
        (void)sim.write_frames(t1, 8u, t0);
        for (int i = 0; i < 6; i++) {
            sim.step(t0 + i * 1000, false); /* link closed so due packets wait */
        }
        (void)sim.write_frames(t1, 8u, t0 + 6000);
        for (int i = 6; i < 16; i++) {
            sim.step(t0 + i * 1000, false);
        }
        (void)sim.write_frames(t1, 8u, t0 + 16000);
        for (int i = 16; i < 30; i++) {
            sim.step(t0 + i * 1000, false);
        }
        CHECK(sim.q.ahead > 0u);
        CHECK(sim.ahead_samples_now() > 0u);
        const uint16_t due_before_clear = btc_media_queue_due(&sim.q);

        /* Writer calls ring_clear AND immediately writes Track 2 (ids 20000..20029) before stream task runs. */
        sim.ring_clear();
        CHECK(sim.ahead_samples_now() == 0u); /* immediately 0 before stream task wakes! */
        uint32_t t2 = 20000u;
        const size_t t2_w1 = sim.write_frames(t2, 8u, t0 + 30000);
        CHECK(t2_w1 == 8u);

        /* Stream task runs: must keep due_before_clear, drop Track 1 ahead+open, and preserve all Track 2 frames. */
        const size_t due_frames_before = sim.emitted.size();
        sim.drain_due(true);
        const size_t flushed_due = sim.emitted.size() - due_frames_before;
        CHECK(due_before_clear == 0u ? flushed_due == 0u : flushed_due > 0u);
        sim.emitted.clear();

        /* Feed more Track 2 until primed and then let writer stop so everything drains. */
        for (int64_t ms = 31; ms < 200; ms++) {
            if (t2 < 20030u && sim.ring_samples.size() <= 512u) {
                (void)sim.write_frames(t2, std::min<size_t>(4u, 20030u - t2), t0 + ms * 1000);
            }
            sim.step(t0 + ms * 1000, true);
        }
        for (int64_t ms = 200; ms < 450; ms++) {
            sim.step(t0 + ms * 1000, true);
        }
        /* Check output: zero Track 1 frames (1000..1999), and every Track 2 frame (20000..20029) in exact order! */
        uint32_t expect_t2 = 20000u;
        for (const auto &f : sim.emitted) {
            if (f.id != 0u) {
                CHECK(f.id >= 20000u);
                CHECK(f.id == expect_t2);
                expect_t2++;
            }
        }
        CHECK(expect_t2 == 20030u);
    }

    /* Interleaving B: ring_clear + Track 2 write happens DURING the 0.8 ms encode of a Track 1 ahead frame. */
    {
        sim.init(100u, 28u);
        uint32_t t1 = 1000u;
        (void)sim.write_frames(t1, 8u, 10000);
        /* Stream task reads Track 1 frame (gen = 0) and is mid-encode. */
        (void)sim.sync_clear();
        const uint32_t gen_taken = sim.clear_ack.load(std::memory_order_relaxed);
        const uint32_t t1_id = sim.ring_samples.front();
        for (uint16_t s = 0u; s < kSimSpf; s++) {
            sim.ring_samples.pop_front();
        }
        sim.ahead_samples.store(kSimSpf, std::memory_order_release);

        /* Meanwhile writer calls ring_clear and writes Track 2 (ids 30000..30007). */
        sim.ring_clear();
        CHECK(sim.ahead_samples_now() == 0u);
        uint32_t t2 = 30000u;
        CHECK(sim.write_frames(t2, 8u, 11000) == 8u);

        /* Stream task finishes encoding t1_id: sees clear_req != gen_taken, drops ahead instead of committing t1_id! */
        CHECK(sim.clear_req.load(std::memory_order_acquire) != gen_taken);
        CHECK(sim.sync_clear());
        CHECK(sim.q.ahead == 0u && !btc_media_queue_has_open(&sim.q));
        CHECK(sim.ahead_samples_now() == 0u);
        /* All 8 frames of Track 2 are still untouched in the ring! */
        CHECK(sim.ring_samples.size() == 8u * kSimSpf);
        CHECK(sim.ring_samples.front() == 30000u);
        (void)t1_id;
    }

    /* Interleaving C: ring_clear right before a deadline release must NOT release a Track 1 ahead packet. */
    {
        sim.init(100u, 28u);
        uint32_t t1 = 1000u;
        /* Fill ahead packets of Track 1 and prime. */
        for (int64_t ms = 0; ms < 80; ms++) {
            if (sim.ring_samples.size() <= 512u) {
                (void)sim.write_frames(t1, 4u, ms * 1000);
            }
            sim.step(ms * 1000, true);
        }
        CHECK(sim.primed && sim.q.ahead > 0u);
        sim.emitted.clear();

        /* Writer clears right before next deadline and writes Track 2 (40000..40003). */
        sim.ring_clear();
        uint32_t t2 = 40000u;
        CHECK(sim.write_frames(t2, 4u, sim.next_deadline) == 4u);

        /* Deadline hits! Must sync_clear first, NOT release any Track 1 packet, and keep Track 2 intact. */
        sim.step(sim.next_deadline, true);
        for (const auto &f : sim.emitted) {
            CHECK(f.id == 0u); /* silence while Track 2 primes */
        }
        CHECK(sim.q.ahead == 0u);
        CHECK(sim.ring_samples.size() == 4u * kSimSpf);
        CHECK(sim.ring_samples.front() == 40000u);
    }
}

/* Headphones that take short packets only: one frame in each, so that the queue holds less sound than the target fill. It has to
 * start with what fits, also for a writer that brings one frame at a time and waits for room. */
static void test_starts_with_one_frame_a_packet(void)
{
    static SimHost sim;
    sim.init(100u, 53u, 335u);
    CHECK(sim.cur_packing() == 1u);
    uint32_t next_id = 1u, played = 0u;
    size_t   checked_out = 0u;
    for (int64_t ms = 0; ms < 1000; ms++) {
        while (sim.ring_samples.size() < BTC_MEDIA_RING_PACE(kSimRing, kSimTarget, sim.ahead_ms)) {
            (void)sim.write_frames(next_id, 1u, ms * 1000);
        }
        sim.last_write_us = ms * 1000;
        sim.step(ms * 1000, true);
        for (; checked_out < sim.emitted.size(); checked_out++) {
            played += sim.emitted[checked_out].id != 0u ? 1u : 0u;
        }
    }
    CHECK(played > 300u); /* 344 are a second */
    CHECK(sim.underruns == 0u);
}

int main(void)
{
    test_config_helpers();
    test_starts_with_one_frame_a_packet();
    test_wrap_every_head();
    test_random_model();
    test_aac_style_use();
    test_depth_reserve_cap();
    if (BTC_MEDIA_QUEUE_DEPTH >= BTC_MEDIA_AHEAD_MIN_DEPTH(100u)) {
        test_stall_110ms_no_gap();
    }
    test_random_stalls_20_to_300ms();
    test_non_paced_drift_control();
    test_ring_clear_interleavings();

    if (s_failed != 0) {
        std::printf("media ahead (depth=%u, ahead=%u ms): %d FAILED\n",
                    (unsigned)BTC_MEDIA_QUEUE_DEPTH, (unsigned)BTC_MEDIA_AHEAD_MS, s_failed);
        return 1;
    }
    std::printf("media ahead (depth=%u, ahead=%u ms): all passed\n",
                (unsigned)BTC_MEDIA_QUEUE_DEPTH, (unsigned)BTC_MEDIA_AHEAD_MS);
    return 0;
}
