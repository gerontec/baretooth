/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * btc_ertm.cpp against a peer written from the specification alone, over a line that loses and damages frames. The
 * peer does what ours never does: keeps frames that came too early and asks for single ones (SREJ), is busy for a
 * while (RNR), answers late, and cuts its SDUs into frames of any size.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <deque>
#include <map>
#include <random>
#include <vector>

#include "btc_ertm.h"

typedef std::vector<uint8_t> bytes;

static int s_failed = 0;
#define CHECK(c) do { if (!(c)) { printf("%s:%d: %s\n", __FILE__, __LINE__, #c); s_failed++; } } while (0)

/* The checksum a second time: bit by bit over the message, highest power first, as the specification's figure has it. */
static unsigned fcs(const bytes &b)
{
    unsigned reg = 0;
    for (uint8_t v : b) {
        for (int i = 0; i < 8; i++) {
            const unsigned in = ((v >> i) & 1u) ^ ((reg >> 15) & 1u);
            reg = (reg << 1) & 0xFFFFu;
            if (in) {
                reg ^= 0x8005u;
            }
        }
    }
    unsigned r = 0;
    for (int i = 0; i < 16; i++) {
        r |= ((reg >> i) & 1u) << (15 - i);
    }
    return r;
}

static unsigned pdu_fcs(unsigned cid, const bytes &p)
{
    bytes b = { (uint8_t)(p.size() + 2), (uint8_t)((p.size() + 2) >> 8), (uint8_t)cid, (uint8_t)(cid >> 8) };
    b.insert(b.end(), p.begin(), p.end());
    return fcs(b);
}

struct Peer {
    explicit Peer(std::mt19937 &r) : rng(r) {}
    std::mt19937 &rng;
    unsigned my_cid = 0x0041, your_cid = 0x0046;
    unsigned your_mps = BTC_ERTM_MPS, my_mps = 0, your_window = BTC_ERTM_WINDOW, my_window = 0;
    bool     selective = false; /* SREJ instead of REJ */
    double   busy_p = 0;
    std::vector<bytes> out;                 /* frames for the line */
    /* sending */
    std::deque<bytes> queue;                /* SDUs */
    std::map<unsigned, bytes> unacked;      /* by the running number, not modulo 64: control bits without sequence */
    std::map<unsigned, bytes> waiting;
    unsigned made = 0, sent = 0, acked = 0;
    bool     you_busy = false, polling = false;
    int      timer = 0;
    /* receiving */
    unsigned expect = 0;
    std::map<unsigned, bytes> early;
    std::map<unsigned, bool>  asked;
    bool     rejected = false, busy = false, told_busy = false;
    int      owe = 0;                       /* ticks until an acknowledgement goes out; 0: none due */
    std::vector<bytes> got;
    bytes    sdu;
    unsigned sdu_len = 0;
    bool     bad = false;

    void put(bytes f)
    {
        const unsigned c = pdu_fcs(your_cid, f);
        f.push_back((uint8_t)c);
        f.push_back((uint8_t)(c >> 8));
        if (f.size() > 668) bad = true;
        out.push_back(f);
    }
    void super(unsigned kind, unsigned num, bool p, bool f)
    {
        const unsigned c = 1u | (kind << 2) | (p ? 0x10u : 0u) | (f ? 0x80u : 0u) | ((num & 63u) << 8);
        put({ (uint8_t)c, (uint8_t)(c >> 8) });
        if (kind != 3u) owe = 0;
    }
    void ready(bool p, bool f)
    {
        super(busy ? 2u : 0u, expect, p, f);
        told_busy = busy;
    }
    void frame(unsigned n, bool f)
    {
        bytes b = unacked.at(n);
        const unsigned c = (unsigned)(b[0] | (b[1] << 8)) | ((n & 63u) << 1) | (f ? 0x80u : 0u) | ((expect & 63u) << 8);
        b[0] = (uint8_t)c;
        b[1] = (uint8_t)(c >> 8);
        put(b);
        owe = 0;
        if (timer == 0) timer = 4;
    }
    void give(const bytes &s)
    {
        size_t at = 0;
        const bool whole = s.size() <= your_mps && rng() % 3 != 0;
        while (at < s.size() || at == 0) {
            const bool first = at == 0;
            size_t n = whole ? s.size() : 1 + rng() % your_mps;
            if (!whole && rng() % 2) n = your_mps;
            if (n > s.size() - at) n = s.size() - at;
            if (first && !whole && n == s.size()) n = s.size() > 1 ? s.size() - 1 : n;
            const bool only = first && n == s.size(), last = at + n == s.size();
            bytes b(2);
            const unsigned sar = only ? 0u : first ? 1u : last ? 2u : 3u;
            b[1] = (uint8_t)(sar << 6);
            if (sar == 1u) {
                b.push_back((uint8_t)s.size());
                b.push_back((uint8_t)(s.size() >> 8));
            }
            b.insert(b.end(), s.begin() + (long)at, s.begin() + (long)(at + n));
            waiting[made++] = b;
            at += n;
        }
    }
    void pump()
    {
        while (!polling && !you_busy && sent < made && sent - acked < your_window) {
            if (waiting.count(sent)) {
                unacked[sent] = waiting[sent];
                waiting.erase(sent);
            }
            frame(sent++, false);
        }
    }
    bool ack(unsigned num)
    {
        unsigned n = acked;
        while ((n & 63u) != num) {
            if (++n > made) return false;
        }
        while (acked < n) {
            unacked.erase(acked++);
            if (!polling) timer = 0; /* an open question keeps its own */
        }
        if (sent < acked) sent = acked;
        if (acked < sent && timer == 0) timer = 4;
        return true;
    }
    void take(const bytes &b)
    {
        const unsigned sar = b[1] >> 6;
        size_t at = 2;
        if (sar < 2u) {
            if (sdu_len) bad = true;
            sdu.clear();
            sdu_len = sar == 0u ? (unsigned)b.size() - 2u : (unsigned)(b[2] | (b[3] << 8));
            at = sar == 0u ? 2 : 4;
        } else if (!sdu_len) {
            bad = true;
        }
        sdu.insert(sdu.end(), b.begin() + (long)at, b.end());
        if (sar == 0u || sar == 2u) {
            if (sdu.size() != sdu_len) bad = true;
            got.push_back(sdu);
            sdu_len = 0;
        }
    }
    void in(bytes b)
    {
        if (b.size() < 4) { bad = true; return; }
        const unsigned c = (unsigned)(b[b.size() - 2] | (b[b.size() - 1] << 8));
        b.resize(b.size() - 2);
        if (pdu_fcs(my_cid, b) != c) return;
        const unsigned ctl = (unsigned)(b[0] | (b[1] << 8)), num = (ctl >> 8) & 63u;
        const bool f = (ctl & 0x80u) != 0;
        if (ctl & 1u) {
            const unsigned kind = (ctl >> 2) & 3u;
            if (b.size() != 2 || kind == 2u || kind == 3u || (ctl & 0x4062u) != 0) { bad = true; return; }
            if (!ack(num)) { bad = true; return; }
            you_busy = false;
            if (f && polling) {
                polling = false;
                timer = 0;
                sent = acked;
            } else if (kind == 1u && !polling) {
                sent = acked;
            }
            if (ctl & 0x10u) ready(false, true);
        } else {
            if (b.size() - 2 > my_mps + 0u) bad = true; /* the SDU length counts here: the careful reading */
            if (!ack(num)) { bad = true; return; }
            if (f && polling) {
                polling = false;
                timer = 0;
                sent = acked;
            }
            const unsigned ahead = (((ctl >> 1) & 63u) - expect) & 63u;
            if (ahead >= my_window) {
                owe = owe ? owe : 1;
            } else if (busy) {
                ready(false, false);
            } else if (ahead > 0) {
                if (selective) {
                    early[expect + ahead] = b;
                    for (unsigned n = expect; n < expect + ahead; n++) {
                        if (!early.count(n) && !asked[n]) {
                            asked[n] = true;
                            super(3u, n, false, false);
                        }
                    }
                } else if (!rejected) {
                    rejected = true;
                    super(1u, expect, false, false);
                }
            } else {
                rejected = false;
                early[expect] = b;
                while (early.count(expect)) {
                    take(early[expect]);
                    early.erase(expect);
                    asked.erase(expect);
                    expect++;
                }
                owe = owe ? owe : 1 + (int)(rng() % 3);
            }
        }
        pump();
    }
    void tick()
    {
        if (busy_p > 0 && (rng() % 1000) < busy_p * 1000) {
            busy = !busy;
            if (busy) ready(false, false);
            else ready(true, false), polling = true, timer = 24;
        }
        if (owe > 0 && --owe == 0) ready(false, false);
        if (timer > 0 && --timer == 0) {
            polling = true;
            timer = 24;
            asked.clear();
            ready(true, false);
        }
        if (told_busy && !busy) ready(false, false);
        if (!queue.empty() && made - acked < 40) {
            give(queue.front());
            queue.pop_front();
        }
        pump();
    }
};

struct Line {
    explicit Line(std::mt19937 &r) : rng(r) {}
    std::mt19937 &rng;
    btc_ertm_t e{};
    Peer *peer = nullptr;
    double full = 0;
    int    left = -1; /* frames that there is room for */
    std::deque<bytes> to_peer;
    std::vector<bytes> got;
    std::deque<bytes> echo; /* SDUs to send from deliver */
    bool answer = false;
    size_t frames = 0;
    unsigned may = ~0u; /* frames with data that may go */
};

static bool cb_send(void *ctx, const uint8_t *p, uint16_t len)
{
    Line *l = (Line *)ctx;
    if ((l->rng() % 1000) < l->full * 1000 || l->left == 0) return false;
    l->left -= l->left > 0;
    CHECK(len >= 8 && len <= 672 && p[0] + (p[1] << 8) == len - 4 && p[2] + (p[3] << 8) == l->e.cfg.remote_cid);
    l->to_peer.push_back(bytes(p + 4, p + len));
    l->frames++;
    return true;
}

static void cb_deliver(void *ctx, const uint8_t *s, uint16_t len)
{
    Line *l = (Line *)ctx;
    l->got.push_back(bytes(s, s + len));
    if (l->answer) {
        bytes r = l->got.back();
        for (uint8_t &v : r) v ^= 0x5A;
        l->echo.push_back(r);
        if (btc_ertm_send(&l->e, l->echo.front().data(), (uint16_t)l->echo.front().size())) l->echo.pop_front();
    }
}

static bool cb_may_send(void *ctx)
{
    Line *l = (Line *)ctx;
    return l->may != 0;
}
static void cb_sent(void *ctx)
{
    Line *l = (Line *)ctx;
    CHECK(l->may != 0);
    l->may -= l->may == ~0u ? 0 : 1;
}

static const btc_ertm_ops_t kOps(Line *l) { return { l, cb_send, cb_deliver, cb_may_send, cb_sent }; }

static bytes text(std::mt19937 &rng, size_t n)
{
    bytes b(n);
    for (uint8_t &v : b) v = (uint8_t)rng();
    return b;
}

/* Everything arrives, in order and once, both ways, whatever the line loses. */
static bool transfer(unsigned seed, double loss, bool answer)
{
    std::mt19937 rng(seed);
    Line l(rng);
    Peer p(rng);
    p.my_mps    = rng() % 3 ? 48u + rng() % 700u : BTC_ERTM_MPS;
    p.my_window = 1u + rng() % (rng() % 2 ? 31u : 4u);
    p.selective = rng() % 2 != 0;
    p.busy_p    = rng() % 4 ? 0.0 : 0.02;
    l.peer = &p;
    l.full = rng() % 3 ? 0.0 : 0.2;
    l.answer = answer;
    const btc_ertm_ops_t ops = kOps(&l);
    const btc_ertm_cfg_t cfg = { 0x0046, 0x0041, (uint16_t)p.my_mps, (uint8_t)p.my_window, 0 };
    btc_ertm_open(&l.e, &cfg, &ops);
    std::vector<bytes> theirs, ours;
    const size_t N = 30;
    for (size_t i = 0; i < N; i++) {
        theirs.push_back(text(rng, 1 + rng() % (rng() % 2 ? 40 : BTC_ERTM_SDU)));
        p.queue.push_back(theirs.back());
        ours.push_back(text(rng, 1 + rng() % (rng() % 2 ? 40 : BTC_ERTM_SDU)));
    }
    if (answer) {
        ours = theirs;
        for (bytes &b : ours) for (uint8_t &v : b) v ^= 0x5A;
    }
    std::deque<bytes> todo(answer ? 0 : ours.size());
    if (!answer) todo.assign(ours.begin(), ours.end());
    bool ok = true;
    int ticks = 0;
    for (; ticks < 60000 && ok && (p.got.size() < N || l.got.size() < N || !btc_ertm_idle(&l.e)); ticks++) {
        for (int i = 0; i < 4 && ok; i++) {
            std::vector<bytes> a;
            a.swap(p.out);
            for (bytes &b : a) {
                if ((rng() % 1000) < loss * 1000) {
                    if (rng() % 2) continue;
                    b[rng() % b.size()] ^= (uint8_t)(1u << (rng() % 8));
                }
                ok = ok && btc_ertm_on_pdu(&l.e, b.data(), (uint16_t)b.size());
            }
            std::deque<bytes> c;
            c.swap(l.to_peer);
            for (bytes &b : c) {
                if ((rng() % 1000) < loss * 1000) {
                    if (rng() % 2) continue;
                    b[rng() % b.size()] ^= (uint8_t)(1u << (rng() % 8));
                }
                p.in(b);
            }
        }
        std::deque<bytes> &q = answer ? l.echo : todo;
        if (!q.empty() && btc_ertm_send(&l.e, q.front().data(), (uint16_t)q.front().size())) q.pop_front();
        ok = ok && btc_ertm_tick(&l.e);
        p.tick();
    }
    const bool all = ok && !p.bad && p.got == ours && l.got == theirs;
    if (!all) {
        printf("seed %u loss %.2f answer %d: closed %d, peer's complaint %d, %zu and %zu SDUs in %d ticks (mps %u window %u "
               "%s busy %.2f)\n", seed, loss, answer, !ok, p.bad, p.got.size(), l.got.size(), ticks, p.my_mps,
               p.my_window, p.selective ? "SREJ" : "REJ", p.busy_p);
    }
    return all;
}

/* One side by hand: what goes out for what comes in. */
struct Hand {
    std::mt19937 rng{ 1 };
    Line l{ rng };
    explicit Hand(uint16_t mps = BTC_ERTM_MPS, uint8_t window = 4, uint8_t tries = 3)
    {
        const btc_ertm_ops_t ops = kOps(&l);
        const btc_ertm_cfg_t cfg = { 0x0040, 0x0041, mps, window, tries };
        btc_ertm_open(&l.e, &cfg, &ops);
    }
    bool in(bytes b, bool good = true)
    {
        const unsigned c = pdu_fcs(0x0040, b) ^ (good ? 0u : 1u);
        b.push_back((uint8_t)c);
        b.push_back((uint8_t)(c >> 8));
        return btc_ertm_on_pdu(&l.e, b.data(), (uint16_t)b.size());
    }
    bool ctl(unsigned c, bytes more = {}, bool good = true)
    {
        more.insert(more.begin(), { (uint8_t)c, (uint8_t)(c >> 8) });
        return in(more, good);
    }
    /* The control fields of what went out since */
    std::vector<unsigned> sent()
    {
        std::vector<unsigned> r;
        for (const bytes &b : l.to_peer) {
            bytes c(b.begin(), b.end() - 2);
            CHECK(pdu_fcs(0x0041, c) == (unsigned)(b[b.size() - 2] | (b[b.size() - 1] << 8)));
            r.push_back((unsigned)(b[0] | (b[1] << 8)));
        }
        l.to_peer.clear();
        return r;
    }
    bool ticks(int n)
    {
        bool ok = true;
        while (n-- > 0) ok = btc_ertm_tick(&l.e) && ok;
        return ok;
    }
};
typedef std::vector<unsigned> list;
static constexpr unsigned I(unsigned n, unsigned next, unsigned sar = 0, unsigned f = 0)
{
    return (n << 1) | (next << 8) | (sar << 14) | (f << 7);
}
static constexpr unsigned S(unsigned kind, unsigned next, unsigned p = 0, unsigned f = 0)
{
    return 1u | (kind << 2) | (p << 4) | (f << 7) | (next << 8);
}

static void rules(void)
{
    { /* the specification's two examples of the checksum */
        const uint8_t a[] = { 0x0E, 0x00, 0x40, 0x00, 0x02, 0x00, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 };
        const uint8_t b[] = { 0x04, 0x00, 0x40, 0x00, 0x01, 0x01 };
        CHECK(btc_ertm_crc(0, a, sizeof(a)) == 0x6138);
        CHECK(btc_ertm_crc(0, b, sizeof(b)) == 0x14D4);
        CHECK(fcs(bytes(a, a + sizeof(a))) == 0x6138);
    }
    { /* a frame, its acknowledgement; no more timer */
        Hand h;
        const uint8_t s[3] = { 1, 2, 3 };
        CHECK(btc_ertm_send(&h.l.e, s, 3) && h.sent() == (list{ I(0, 0) }) && !btc_ertm_send(&h.l.e, s, 3));
        CHECK(h.ctl(S(0, 1)) && btc_ertm_idle(&h.l.e) && h.ticks(100) && h.sent().empty());
        CHECK(btc_ertm_send(&h.l.e, s, 3) && h.sent() == (list{ I(1, 0) }));
        CHECK(!btc_ertm_send(&h.l.e, s, 0));
    }
    { /* a window of four, an SDU of six frames, one acknowledgement for two */
        Hand h(100, 4);
        bytes s = text(h.rng, 98 + 4 * 100 + 7);
        CHECK(btc_ertm_send(&h.l.e, s.data(), (uint16_t)s.size()));
        CHECK(h.sent() == (list{ I(0, 0, 1), I(1, 0, 3), I(2, 0, 3), I(3, 0, 3) }));
        CHECK(h.ctl(S(0, 2)) && h.sent() == (list{ I(4, 0, 3), I(5, 0, 2) }));
        CHECK(h.ctl(S(1, 4)) && h.sent() == (list{ I(4, 0, 3), I(5, 0, 2) })); /* REJ: from there */
        CHECK(h.ctl(S(3, 5)) && h.sent() == (list{ I(5, 0, 2) }));             /* SREJ: that one */
        CHECK(h.ctl(S(0, 6)) && btc_ertm_idle(&h.l.e) && h.sent().empty());
    }
    { /* held back: nothing goes until it may, then from there on; an acknowledgement goes with it or in its place */
        Hand h(100, 4);
        bytes s = text(h.rng, 98 + 100 + 7);
        CHECK(!btc_ertm_due(&h.l.e));
        h.l.may = 0;
        CHECK(btc_ertm_send(&h.l.e, s.data(), (uint16_t)s.size()) && h.sent().empty() && btc_ertm_due(&h.l.e));
        CHECK(h.ticks(100) && h.sent().empty()); /* no timer yet */
        CHECK(h.ctl(I(0, 0), { 1, 2 }) && h.l.got.size() == 1 && h.sent().empty());
        h.l.may = 2;
        btc_ertm_resume(&h.l.e);
        CHECK(h.sent() == (list{ I(0, 1, 1), I(1, 1, 3) }) && btc_ertm_due(&h.l.e));
        h.l.may = 1;
        btc_ertm_resume(&h.l.e);
        CHECK(h.sent() == (list{ I(2, 1, 2) }) && !btc_ertm_due(&h.l.e));
        btc_ertm_resume(&h.l.e);
        CHECK(h.sent().empty());
        h.l.may = 0; /* the same for one that goes again, but not for what has no data */
        CHECK(h.ctl(S(1, 2)) && h.sent().empty() && btc_ertm_due(&h.l.e));
        CHECK(h.ctl(S(0, 3)) && btc_ertm_idle(&h.l.e) && !btc_ertm_due(&h.l.e));
        CHECK(h.ctl(I(1, 3), { 3 }) && h.sent() == (list{ S(0, 2) }));
        h.l.full = 1; /* no room is the same */
        CHECK(h.ctl(I(2, 3), { 4 }) && h.sent().empty() && btc_ertm_due(&h.l.e));
        h.l.full = 0;
        btc_ertm_resume(&h.l.e);
        CHECK(h.sent() == (list{ S(0, 3) }) && !btc_ertm_due(&h.l.e));
        h.l.full = 1;
        CHECK(h.ctl(I(3, 3), { 5 }) && btc_ertm_due(&h.l.e));
        btc_ertm_close(&h.l.e);
        h.l.full = 0;
        btc_ertm_resume(&h.l.e);
        CHECK(!btc_ertm_due(&h.l.e) && h.sent().empty());
    }
    { /* no answer: a poll after 2 to 2.5 s, then every 12 s, three times (tries), then the end */
        Hand h;
        const uint8_t s[1] = { 9 };
        CHECK(btc_ertm_send(&h.l.e, s, 1) && h.sent() == (list{ I(0, 0) }));
        CHECK(h.ticks(4) && h.sent().empty() && h.ticks(1) && h.sent() == (list{ S(0, 0, 1) }));
        CHECK(h.ticks(24) && h.sent().empty() && h.ticks(1) && h.sent() == (list{ S(0, 0, 1) }));
        CHECK(h.ticks(25) && h.sent() == (list{ S(0, 0, 1) }) && h.ticks(24) && !h.ticks(1));
    }
    { /* the answer to the poll: what is missing goes out again, at most three times in all */
        Hand h;
        const uint8_t s[1] = { 9 };
        CHECK(btc_ertm_send(&h.l.e, s, 1) && h.ticks(5));
        CHECK(h.ctl(S(0, 0)) && h.sent() == (list{ I(0, 0), S(0, 0, 1) })); /* no F: not the answer */
        CHECK(h.ctl(S(0, 0, 0, 1)) && h.sent() == (list{ I(0, 0) }));
        CHECK(h.ctl(S(1, 0)) && h.sent() == (list{ I(0, 0) }));
        CHECK(!h.ctl(S(1, 0)));
    }
    { /* a busy peer: nothing but polls, and on it goes */
        Hand h(100, 4);
        bytes s = text(h.rng, 300);
        CHECK(btc_ertm_send(&h.l.e, s.data(), 300) && h.sent().size() == 4);
        CHECK(h.ctl(S(2, 1)) && h.sent().empty() && h.ticks(5) && h.sent() == (list{ S(0, 0, 1) }));
        CHECK(h.ctl(S(2, 1, 0, 1)) && h.sent().empty());
        CHECK(h.ctl(S(0, 1)) && h.ctl(S(0, 1)) && h.ctl(S(1, 1)) && h.sent() == (list{ I(1, 0, 3), I(2, 0, 3), I(3, 0, 2) }));
    }
    { /* the peer's frames: in order, a gap, once more, damaged, polled */
        Hand h;
        CHECK(h.ctl(I(0, 0), { 1 }) && h.sent() == (list{ S(0, 1) }) && h.l.got.size() == 1);
        CHECK(h.ctl(I(2, 0), { 3 }) && h.sent() == (list{ S(1, 1) }) && h.l.got.size() == 1);
        CHECK(h.ctl(I(3, 0), { 4 }) && h.sent().empty());                 /* one REJ for one gap */
        CHECK(h.ctl(I(1, 0), { 2 }, false) && h.sent().empty());          /* a wrong checksum */
        CHECK(h.ctl(S(0, 0, 1)) && h.sent() == (list{ S(0, 1, 0, 1) }));  /* P gets F */
        CHECK(h.ctl(I(1, 0), { 2 }) && h.ctl(I(1, 0), { 2 }) && h.sent() == (list{ S(0, 2), S(0, 2) }));
        CHECK(h.l.got.size() == 2 && h.l.got[1] == bytes{ 2 });
    }
    { /* an acknowledgement on our own frame, and one frame with F to an SREJ with P */
        Hand h;
        h.l.answer = true;
        CHECK(h.ctl(I(0, 0), { 0x5A }) && h.sent() == (list{ I(0, 1) }));
        CHECK(h.ctl(S(3, 0, 1)) && h.sent() == (list{ I(0, 1, 0, 1) }));
    }
    { /* a full queue: the answers wait for the tick */
        Hand h;
        h.l.full = 1;
        CHECK(h.ctl(I(0, 0), { 1 }) && h.ctl(I(2, 0), { 1 }) && h.sent().empty());
        h.l.full = 0;
        CHECK(h.ticks(1) && h.sent() == (list{ S(1, 1) }));
        h.l.full = 1;
        const uint8_t s[1] = { 9 };
        CHECK(btc_ertm_send(&h.l.e, s, 1) && h.ctl(S(0, 0, 1)) && h.sent().empty());
        h.l.full = 0;
        CHECK(h.ticks(1) && h.sent() == (list{ S(0, 1, 0, 1), I(0, 1) }));
    }
    { /* a busy peer takes no new frames, also when the window has room; SREJ says that it is ready */
        Hand h(100, 4);
        bytes s = text(h.rng, 98 + 4 * 100 + 7);
        CHECK(btc_ertm_send(&h.l.e, s.data(), (uint16_t)s.size()) && h.sent().size() == 4);
        CHECK(h.ctl(S(2, 2)) && h.sent().empty());
        CHECK(h.ctl(S(3, 3)) && h.sent() == (list{ I(3, 0, 3), I(4, 0, 3), I(5, 0, 2) }));
    }
    { /* busy for long, asked every time: that alone does not end the channel */
        Hand h;
        const uint8_t s[1] = { 9 };
        CHECK(btc_ertm_send(&h.l.e, s, 1) && h.sent().size() == 1 && h.ctl(S(2, 0)));
        for (int i = 0; i < 8; i++) {
            CHECK(h.ticks(4) && h.sent().empty() && h.ticks(1) && h.sent() == (list{ S(0, 0, 1) }));
            CHECK(h.ctl(S(2, 0, 0, 1)) && h.sent().empty());
        }
        for (int i = 0; i < 3; i++) { /* and each time it has all its tries for an answer */
            CHECK(h.ticks(i ? 25 : 5) && h.sent() == (list{ S(0, 0, 1) }));
        }
        CHECK(h.ctl(S(0, 1)) && btc_ertm_idle(&h.l.e));
    }
    { /* busy before anything was sent, and nothing comes from it any more: asked all the same */
        Hand h;
        const uint8_t s[1] = { 9 };
        CHECK(h.ctl(S(2, 0)) && h.ticks(100) && h.sent().empty());
        CHECK(btc_ertm_send(&h.l.e, s, 1) && h.sent().empty() && !btc_ertm_due(&h.l.e));
        CHECK(h.ticks(5) && h.sent() == (list{ S(0, 0, 1) }));
        CHECK(h.ctl(S(0, 0, 0, 1)) && h.sent() == (list{ I(0, 0) }));
    }
    { /* busy, and a frame of its own acknowledges all that went out: asked for the rest */
        Hand h(100, 1);
        bytes s = text(h.rng, 98 + 7);
        CHECK(btc_ertm_send(&h.l.e, s.data(), (uint16_t)s.size()) && h.sent() == (list{ I(0, 0, 1) }));
        CHECK(h.ctl(S(2, 0)) && h.ctl(I(0, 1), { 1 }) && h.sent() == (list{ S(0, 1) }));
        CHECK(h.ticks(5) && h.sent() == (list{ S(0, 1, 1) }));
        CHECK(h.ctl(S(0, 1, 0, 1)) && h.sent() == (list{ I(1, 1, 2) }));
    }
    { /* busy, and the answer to the poll is a frame, which does not say whether it still is */
        Hand h;
        const uint8_t s[1] = { 9 };
        CHECK(btc_ertm_send(&h.l.e, s, 1) && h.ctl(S(2, 0)) && h.ticks(5));
        CHECK(h.sent() == (list{ I(0, 0), S(0, 0, 1) }) && h.ctl(I(0, 0, 0, 1), { 1 }));
        CHECK(h.sent() == (list{ S(0, 1) }) && h.ticks(5) && h.sent() == (list{ S(0, 1, 1) }));
    }
    { /* SREJ with P gets its F also while our own poll is open, and when there was no room for the frame */
        Hand h(100, 4, 10);
        bytes s = text(h.rng, 98 + 100 + 7);
        CHECK(btc_ertm_send(&h.l.e, s.data(), (uint16_t)s.size()) && h.ticks(5) && h.sent().size() == 4);
        CHECK(h.ctl(S(3, 1, 1)) && h.sent() == (list{ S(0, 0, 0, 1) }));
        CHECK(h.ctl(S(0, 1, 0, 1)) && h.sent() == (list{ I(1, 0, 3), I(2, 0, 2) }));
        h.l.full = 1;
        CHECK(h.ctl(S(3, 1, 1)) && h.sent().empty());
        h.l.full = 0;
        CHECK(h.ticks(1) && h.sent() == (list{ S(0, 0, 0, 1) }));
        CHECK(h.ctl(S(3, 1)) && h.sent() == (list{ I(1, 0, 3) })); /* without P nothing is owed */
        /* held back like any other, however often it is asked for; one that finds no room does not count as sent */
        h.l.may = 0;
        CHECK(h.ctl(S(3, 1)) && h.ctl(S(3, 1)) && h.sent().empty() && h.ctl(S(3, 1, 1)) && h.sent() == (list{ S(0, 0, 0, 1) }));
        h.l.may  = 1;
        h.l.full = 1;
        CHECK(h.ctl(S(3, 1)) && h.l.may == 1);
        h.l.full = 0;
        CHECK(h.ctl(S(3, 1)) && h.sent() == (list{ I(1, 0, 3) }) && h.l.may == 0);
    }
    { /* the timer is that of the oldest frame, and stops when all have arrived */
        Hand h(100);
        bytes s = text(h.rng, 98 + 7);
        h.l.left = 1;
        CHECK(btc_ertm_send(&h.l.e, s.data(), (uint16_t)s.size()) && h.ticks(2) && h.sent() == (list{ I(0, 0, 1) }));
        h.l.left = -1;
        CHECK(h.ticks(2) && h.sent() == (list{ I(1, 0, 2) }) && h.ticks(1) && h.sent() == (list{ S(0, 0, 1) }));
        CHECK(h.ctl(S(0, 2, 0, 1)) && h.l.e.timer == 0);
        CHECK(btc_ertm_send(&h.l.e, s.data(), 1) && h.ticks(3) && h.ctl(S(0, 3)) && h.l.e.timer == 0);
        CHECK(h.sent() == (list{ I(2, 0) }) && btc_ertm_send(&h.l.e, s.data(), 1) && h.ticks(4) && h.sent() == (list{ I(3, 0) }));
    }
    { /* a configuration that makes no sense, should one come this far: no frames of nothing */
        for (uint16_t mps : { 0, 1, 2, 47 }) {
            Hand h(mps, 0);
            bytes s = text(h.rng, BTC_ERTM_SDU);
            CHECK(btc_ertm_send(&h.l.e, s.data(), BTC_ERTM_SDU) && h.sent() == (list{ I(0, 0, 1) }));
            CHECK(h.l.e.tx_frames == 14);
        }
    }
    { /* a REJ is no answer to the poll, which is asked again */
        Hand h;
        const uint8_t s[1] = { 9 };
        CHECK(btc_ertm_send(&h.l.e, s, 1) && h.ticks(5) && h.sent().size() == 2 && h.ctl(S(1, 0)));
        CHECK(h.ticks(25) && h.sent() == (list{ S(0, 0, 1) }));
    }
    { /* while the poll is open nothing goes out: not after an acknowledgement, a REJ or an SREJ without F */
        Hand h(100, 4);
        bytes s = text(h.rng, 98 + 4 * 100 + 7);
        CHECK(btc_ertm_send(&h.l.e, s.data(), (uint16_t)s.size()) && h.ticks(5));
        CHECK(h.sent().back() == S(0, 0, 1));
        CHECK(h.ctl(S(0, 1)) && h.ctl(S(1, 2)) && h.ctl(S(3, 3)) && h.sent().empty());
        CHECK(h.ctl(S(0, 2, 0, 1)) && h.sent() == (list{ I(2, 0, 3), I(3, 0, 3), I(4, 0, 3), I(5, 0, 2) }));
    }
    { /* the answer to the poll acknowledges everything: no more timer. The answer on a frame of the peer */
        Hand h;
        const uint8_t s[1] = { 9 };
        CHECK(btc_ertm_send(&h.l.e, s, 1) && h.ticks(5) && h.sent().size() == 2);
        CHECK(h.ctl(S(0, 1, 0, 1)) && btc_ertm_idle(&h.l.e) && h.ticks(100) && h.sent().empty());
        CHECK(btc_ertm_send(&h.l.e, s, 1) && h.ticks(5) && h.sent().size() == 2);
        CHECK(h.ctl(I(0, 1, 0, 1), { 1 }) && h.sent() == (list{ I(1, 1) }));
        CHECK(h.ctl(I(1, 2), { 1 }) && btc_ertm_idle(&h.l.e) && h.sent() == (list{ S(0, 2) }));
    }
    { /* the timer starts again with a frame that is sent again, after REJ and after SREJ */
        for (unsigned kind : { 1u, 3u }) {
            Hand h;
            const uint8_t s[1] = { 9 };
            CHECK(btc_ertm_send(&h.l.e, s, 1) && h.ticks(3) && h.ctl(S(kind, 0)) && h.sent().size() == 2);
            CHECK(h.ticks(4) && h.sent().empty() && h.ticks(1) && h.sent() == (list{ S(0, 0, 1) }));
        }
    }
    { /* an acknowledgement is not taken back; the count of repeats starts again with it */
        Hand h(100, 4);
        bytes s = text(h.rng, 98 + 4 * 100 + 7);
        CHECK(btc_ertm_send(&h.l.e, s.data(), (uint16_t)s.size()));
        CHECK(h.ctl(S(1, 0)) && h.ctl(S(1, 0)) && h.ctl(S(1, 1)) && h.ctl(S(1, 1)) && !h.ctl(S(1, 1)));
        Hand g(100, 4);
        CHECK(btc_ertm_send(&g.l.e, s.data(), (uint16_t)s.size()) && g.ctl(S(0, 2)) && !g.ctl(S(0, 1)));
    }
    { /* frames are acknowledged that were just to go out again: they do not */
        Hand h(100, 4);
        bytes s = text(h.rng, 98 + 4 * 100 + 7);
        CHECK(btc_ertm_send(&h.l.e, s.data(), (uint16_t)s.size()) && h.sent().size() == 4);
        h.l.full = 1;
        CHECK(h.ctl(S(1, 0)) && h.sent().empty());
        h.l.full = 0;
        CHECK(h.ctl(S(0, 3)) && h.sent() == (list{ I(3, 0, 3), I(4, 0, 3), I(5, 0, 2) }));
    }
    { /* SREJ with P also acknowledges what is before it, without P it does not */
        Hand h(100, 4);
        bytes s = text(h.rng, 98 + 4 * 100 + 7);
        CHECK(btc_ertm_send(&h.l.e, s.data(), (uint16_t)s.size()) && h.sent().size() == 4);
        CHECK(h.ctl(S(3, 1)) && h.sent() == (list{ I(1, 0, 3) }));
        CHECK(h.ctl(S(3, 2, 1)) && h.sent() == (list{ I(2, 0, 3, 1), I(4, 0, 3), I(5, 0, 2) }));
        CHECK(!h.ctl(S(3, 1)));
    }
    { /* a second gap is reported like the first one, after the frame came and after a poll */
        Hand h;
        CHECK(h.ctl(I(1, 0), { 2 }) && h.sent() == (list{ S(1, 0) }) && h.ctl(I(0, 0), { 1 }));
        CHECK(h.sent() == (list{ S(0, 1) }) && h.ctl(I(2, 0), { 3 }) && h.sent() == (list{ S(1, 1) }));
        CHECK(h.ctl(S(0, 0, 1)) && h.sent() == (list{ S(0, 1, 0, 1) }));
        CHECK(h.ctl(I(2, 0), { 3 }) && h.sent() == (list{ S(1, 1) }));
    }
    { /* no room for the poll: at the next tick */
        Hand h;
        const uint8_t s[1] = { 9 };
        CHECK(btc_ertm_send(&h.l.e, s, 1) && h.ticks(4) && h.sent().size() == 1);
        h.l.full = 1;
        CHECK(h.ticks(10) && h.sent().empty());
        h.l.full = 0;
        CHECK(h.ticks(1) && h.sent() == (list{ S(0, 0, 1) }) && h.ticks(24) && h.sent().empty());
    }
    { /* what a peer must not do ends the channel */
        struct { unsigned c; bytes more; } wrong[] = {
            { S(0, 1), {} },                      /* expects what was never sent */
            { S(3, 0), {} },
            { I(0, 0, 2), { 1 } },                /* an end without a start */
            { I(0, 0, 3), { 1 } },
            { I(0, 0, 2), {} },
            { I(0, 0, 1), { 0, 0 } },
            { I(0, 0, 1), { 0, 0, 1 } },          /* an SDU of 0 bytes, of too many, of fewer than come */
            { I(0, 0, 1), { 0x97, 0x02, 1 } },
            { I(0, 0, 1), { 2, 0, 1, 2, 3 } },
            { I(0, 0, 1), { 2 } },
            { I(0, 0), bytes(BTC_ERTM_MPS + 1) },
        };
        for (auto &w : wrong) {
            Hand h;
            CHECK(!h.ctl(w.c, w.more));
        }
        Hand h;
        CHECK(h.ctl(I(0, 0, 1), { 4, 0, 1 }) && !h.ctl(I(1, 0, 0), { 1 }));    /* a whole one in between */
        Hand g;
        CHECK(g.ctl(I(0, 0, 1), { 4, 0, 1 }) && !g.ctl(I(1, 0, 2), { 1, 2 })); /* the end too early */
    }
    { /* 64 numbers and round again; the largest SDU in the most frames */
        Hand h(48, 63);
        bytes s = text(h.rng, BTC_ERTM_SDU);
        for (unsigned i = 0, n = 0; i < 40; i++) {
            CHECK(btc_ertm_send(&h.l.e, s.data(), BTC_ERTM_SDU));
            const size_t k = h.sent().size();
            CHECK(k == 14);
            n += (unsigned)k;
            CHECK(h.ctl(S(0, n & 63u)) && btc_ertm_idle(&h.l.e));
        }
    }
}

int main(int argc, char **argv)
{
    const unsigned runs = argc > 1 ? (unsigned)atoi(argv[1]) : 400u;
    rules();
    for (double loss : { 0.0, 0.02, 0.1, 0.3 }) {
        unsigned ok = 0;
        for (unsigned i = 0; i < runs; i++) {
            ok += transfer(i, loss, i % 2 != 0) ? 1u : 0u;
        }
        printf("loss %.0f %%: %u of %u\n", loss * 100, ok, runs);
        s_failed += (int)(runs - ok);
    }
    printf(s_failed ? "test_ertm: %d FAILED\n" : "test_ertm: ALL PASS\n", s_failed);
    return s_failed != 0;
}
