/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Secure Connections in the link manager (Core Spec Vol 2 Part C 4.2.1.4, 4.2.5, 4.2.7): two of these modules, each with a
 * stand-in for its controller, and peers that do it wrong. What the two agree on is worked out again here from the PDUs.
 */
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <vector>

#include "br_crypto.h"
#include "btc_lmp.h"
#include "btc_p256.h"

#define CHECK(c, ...) do { if (!(c)) { std::printf("FAIL [%s:%d] ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); return 1; } } while (0)

using Pdu = std::vector<uint8_t>;
enum { C = 0, P = 1 }; /* node 0 opens the link: the central; node 1 */

static const uint8_t kAddr[2][6] = { { 0x36, 0x10, 0xAA, 0xBB, 0xCC, 0xDD }, { 0x99, 0x88, 0x77, 0x66, 0x55, 0x44 } };

struct Bench;
struct Node {
    Bench  *b;
    int     id;
    bool    aes = false, e0 = false, enc_on = false, done = false, ok = false, lk = false;
    uint8_t key[16] = {}, iv[8] = {}, lkey[16] = {}, err = 0;
    int     starts = 0, syncs = 0, sync_status = -1;
    bool    esco = false;
};
struct Bench {
    btc_lmp_t lmp[2] = {};
    Node      n[2];
    std::deque<std::pair<int, Pdu>> wire;
    std::vector<std::pair<int, Pdu>> log;
    std::function<bool(int, Pdu &)> filter; /* false: lost */
    uint32_t  prng;

    explicit Bench(bool sc_c, bool sc_p, uint32_t seed = 1u);
    void start()
    {
        for (Node &k : n) {
            k.aes = k.e0 = k.enc_on = k.done = k.ok = k.lk = false;
        }
        log.clear();
        btc_lmp_start_peripheral(&lmp[P], kAddr[C]);
        btc_lmp_start(&lmp[C], kAddr[P], BTC_LMP_GOAL_CONNECT);
        pump();
    }
    void end()
    {
        wire.clear();
        btc_lmp_link_ended(&lmp[C]);
        btc_lmp_link_ended(&lmp[P]);
    }
    void put(int from, Pdu p) { wire.push_back({ from, std::move(p) }); }
    /* as if `from` had sent it, and all that comes of it */
    void say(int from, Pdu p) { put(from, std::move(p)); pump(); }
    void pump()
    {
        for (int guard = 0; !wire.empty() && guard < 3000; guard++) {
            auto x = std::move(wire.front());
            wire.pop_front();
            const int from = x.first, to = 1 - from;
            if (filter && !filter(from, x.second)) {
                continue;
            }
            const Pdu &p = x.second;
            log.push_back(x);
            /* the central's controller: on with the accepted of the peripheral, off once its request to stop is through */
            const bool central = !lmp[to].is_slave_sim;
            if (central && p.size() >= 2u && (p[0] >> 1) == 3u && p[1] == 17u) {
                n[to].enc_on = true;
                btc_lmp_on_encryption_state(&lmp[to], 0u, true);
            }
            btc_lmp_on_pdu(&lmp[to], p.data(), (uint8_t)p.size());
            if (p.size() == 1u && (p[0] >> 1) == 18u) {
                n[from].enc_on = false;
                btc_lmp_on_encryption_state(&lmp[from], 0u, false);
            }
        }
    }
    /* how many PDUs with this opcode (and this second byte) `from` has sent; the last one */
    int sent(int from, int op, int second = -1, Pdu *last = nullptr) const
    {
        int k = 0;
        for (const auto &x : log) {
            if (x.first == from && (x.second[0] >> 1) == op && (second < 0 || (x.second.size() > 1u && x.second[1] == second))) {
                k++;
                if (last) *last = x.second;
            }
        }
        return k;
    }
    bool up() const { return n[C].done && n[C].ok && n[P].done && n[P].ok && lmp[C].encrypted && lmp[P].encrypted; }
    bool secure() const
    {
        return up() && btc_lmp_link_secure(&lmp[C]) && btc_lmp_link_secure(&lmp[P]) && n[C].aes && n[P].aes && !n[C].e0 &&
               !n[P].e0 && std::memcmp(n[C].key, n[P].key, 16) == 0 && std::memcmp(n[C].iv, n[P].iv, 8) == 0;
    }
    bool plain() const /* as without any of it */
    {
        return up() && !btc_lmp_link_secure(&lmp[C]) && !btc_lmp_link_secure(&lmp[P]) && !n[C].aes && !n[P].aes && n[C].e0 &&
               n[P].e0 && sent(C, 66) == 0 && sent(P, 66) == 0;
    }
};

static void to_wire(void *ctx, const uint8_t *pdu, uint8_t len)
{
    Node *s = static_cast<Node *>(ctx);
    s->b->wire.push_back({ s->id, Pdu(pdu, pdu + len) });
}
static void start_req(void *ctx, const uint8_t en_rand[16])
{
    uint8_t p[17] = { (uint8_t)(17u << 1) };
    std::memcpy(&p[1], en_rand, 16u);
    to_wire(ctx, p, 17u);
}
static void on_rand(void *ctx, uint8_t *out, size_t len)
{
    Bench *b = static_cast<Node *>(ctx)->b;
    for (size_t i = 0; i < len; i++) {
        b->prng = b->prng * 1103515245u + 12345u;
        out[i]  = (uint8_t)(b->prng >> 16);
    }
}
static void took_key(Node *s, const uint8_t key[16], const uint8_t iv[8])
{
    s->aes = true;
    s->starts++;
    std::memcpy(s->key, key, 16u);
    std::memcpy(s->iv, iv, 8u);
}

Bench::Bench(bool sc_c, bool sc_p, uint32_t seed) : n{ { this, C }, { this, P } }, prng(seed)
{
    for (int k = 0; k < 2; k++) {
        btc_lmp_ops_t o = {};
        o.ctx = &n[k];
        o.send_lmp = to_wire;
        o.random_bytes = on_rand;
        o.start_encryption = [](void *ctx, const uint8_t en_rand[16], const uint8_t *) {
            static_cast<Node *>(ctx)->e0 = true;
            start_req(ctx, en_rand);
        };
        o.peripheral_encryption = [](void *ctx, bool on, const uint8_t *) {
            Node *s = static_cast<Node *>(ctx);
            s->e0 = s->e0 || on;
            s->enc_on = on;
            btc_lmp_on_encryption_state(&s->b->lmp[s->id], 0u, on);
        };
        o.start_encryption_aes = [](void *ctx, const uint8_t en_rand[16], const uint8_t key[16], const uint8_t iv[8]) {
            took_key(static_cast<Node *>(ctx), key, iv);
            start_req(ctx, en_rand);
        };
        o.peripheral_encryption_aes = [](void *ctx, const uint8_t key[16], const uint8_t iv[8]) {
            Node *s = static_cast<Node *>(ctx);
            took_key(s, key, iv);
            s->enc_on = true;
            btc_lmp_on_encryption_state(&s->b->lmp[s->id], 0u, true);
        };
        o.stop_encryption = [](void *ctx) {
            const uint8_t p[1] = { (uint8_t)(18u << 1) };
            to_wire(ctx, p, 1u);
        };
        o.on_link_key = [](void *ctx, const uint8_t *, const uint8_t lk[16]) {
            Node *s = static_cast<Node *>(ctx);
            s->lk = true;
            std::memcpy(s->lkey, lk, 16u);
        };
        o.on_setup_done = [](void *ctx, bool ok, uint8_t err) {
            Node *s = static_cast<Node *>(ctx);
            s->done = true;
            s->ok   = ok;
            s->err  = err;
        };
        o.sync_add = [](void *, const btc_lmp_sync_t *) { return true; };
        o.on_sync = [](void *ctx, uint8_t status, const btc_lmp_sync_t *p) {
            Node *s = static_cast<Node *>(ctx);
            s->syncs++;
            s->sync_status = status;
            s->esco = p->esco;
        };
        btc_lmp_init(&lmp[k], &o, kAddr[k], k ? "P" : "C", "0000");
        btc_lmp_set_secure(&lmp[k], k ? sc_p : sc_c);
        btc_lmp_set_secure_rx_slots(&lmp[k], 3u, 3u);
    }
}

/* The key from the link key and the two random numbers on the air: h4 and h5, then h3 */
static bool key_is_right(const Bench &b, const uint8_t link_key[16], bool with_iv)
{
    Pdu rc, rp;
    if (b.sent(C, 11, -1, &rc) == 0 || b.sent(P, 11, -1, &rp) == 0) {
        return false;
    }
    uint8_t sc[4], sp[4], aco[8], key[16];
    br_sc_h4_h5(link_key, kAddr[C], kAddr[P], &rc[1], &rp[1], sc, sp, aco);
    br_sc_h3(link_key, kAddr[C], kAddr[P], aco, 16u, key);
    Pdu ac, ap;
    return b.sent(C, 12, -1, &ac) == 1 && b.sent(P, 12, -1, &ap) == 1 && std::memcmp(&ac[1], sc, 4) == 0 &&
           std::memcmp(&ap[1], sp, 4) == 0 && std::memcmp(key, b.n[C].key, 16) == 0 &&
           (!with_iv || std::memcmp(aco, b.n[C].iv, 8) == 0);
}

static int test_pairing(void)
{
    for (uint32_t seed = 1; seed < 6; seed++) {
        Bench b(true, true, seed);
        b.start();
        CHECK(b.secure(), "paired, AES-CCM on both sides with the same key and IV");
        CHECK(b.n[C].lk && b.n[P].lk && std::memcmp(b.n[C].lkey, b.n[P].lkey, 16) == 0, "the same link key");
        CHECK(btc_lmp_key_secure(&b.lmp[C]) && btc_lmp_key_secure(&b.lmp[P]), "marked as made with P-256");
        for (int k = 0; k < 2; k++) {
            Pdu h;
            CHECK(b.sent(k, 61, -1, &h) == 1 && h.size() == 4u && h[1] == 1u && h[2] == 2u && h[3] == 64u, "P-256's header");
            CHECK(b.sent(k, 62) == 4, "in four parts");
            CHECK(b.sent(k, 11) == 1 && b.sent(k, 12) == 1, "both ask and both answer");
        }
        CHECK(key_is_right(b, b.n[C].lkey, true), "h4, h5 and h3 of what was on the air");
        /* "the Peripheral ... first": nothing of ours to one that has not shown it has the key */
        const auto at = [&](int from) {
            return std::find_if(b.log.begin(), b.log.end(), [&](const std::pair<int, Pdu> &x) { return x.first == from && (x.second[0] >> 1) == 12; });
        };
        CHECK(at(P) < at(C), "the peripheral's answer goes first");
        static const uint8_t none[64] = {};
        for (const btc_lmp_t &l : b.lmp) {
            CHECK(!std::memcmp(l.priv_d_le, none, 32) && !std::memcmp(l.dhkey_le, none, 32), "no secret is left of it");
        }

        /* the next link: the key is enough, and what comes of it is new */
        uint8_t old[16];
        std::memcpy(old, b.n[C].key, 16u);
        b.end();
        CHECK(!b.lmp[C].sc_aco_ok && !b.lmp[P].sc_aco_ok, "nothing is left of the link");
        b.start();
        CHECK(b.secure() && !b.n[C].lk && b.sent(C, 61) == 0 && key_is_right(b, b.n[C].lkey, true), "bonded: no pairing");
        CHECK(std::memcmp(old, b.n[C].key, 16) != 0, "another key");
        CHECK(btc_lmp_key_secure(&b.lmp[C]) && btc_lmp_key_secure(&b.lmp[P]), "the mark stays");
    }
    std::printf("PASS: pairing with P-256, secure authentication, AES-CCM\n");
    return 0;
}

static int test_features(void)
{
    /* one side only, either one: as before in everything */
    for (int k = 0; k < 2; k++) {
        Bench b(k == 0, k == 1);
        b.start();
        CHECK(b.plain(), "one side alone: E0");
        CHECK(!btc_lmp_key_secure(&b.lmp[C]) && !btc_lmp_key_secure(&b.lmp[P]), "with a key of P-192");
        Pdu h;
        CHECK(b.sent(C, 61, -1, &h) == 1 && h[2] == 1u && h[3] == 48u && b.sent(C, 62) == 3, "P-192's header, three parts");
        CHECK(b.sent(C, 12) + b.sent(P, 12) == 1, "one side authenticates the other");
    }
    /* what the pages say */
    for (int on = 0; on < 2; on++) {
        Bench b(on != 0, false);
        for (uint8_t page = 0; page < 4; page++) {
            Pdu q(12u, 0u), a;
            q[0] = (uint8_t)((127u << 1) | 1u);
            q[1] = 3u;
            q[2] = page;
            b.say(P, q);
            CHECK(b.sent(C, 127, 4, &a) == page + 1 && a.size() == 12u && a[2] == page && a[3] == (on ? 2u : 1u), "page %u", page);
            if (page == 1u) CHECK(a[4] == (on ? 0x09u : 0x01u), "host support");
            if (page == 2u) CHECK(a[4] == 0u && a[5] == (on ? 0x03u : 0u), "controller support and ping");
            if (page == 3u) CHECK(std::all_of(a.begin() + 4, a.end(), [](uint8_t v) { return v == 0u; }), "no page 3");
        }
    }
    /* a peer whose host has it and whose controller has not, one that refuses page 2, one that has no page 2 */
    for (int k = 0; k < 3; k++) {
        Bench b(true, true);
        b.filter = [&](int from, Pdu &p) {
            if (from == P && (p[0] >> 1) == 127 && p[1] == 4u && p[2] == 2u) {
                if (k == 0) p[5] = 0u;
                if (k == 1) p = { (uint8_t)(127u << 1), 2u, 127u, 3u, 0x1Au };
            } else if (from == P && k == 2 && (p[0] >> 1) == 127 && p[1] == 4u) {
                p[3] = 1u;
            }
            /* and it knows as much itself */
            if (from == C && (p[0] >> 1) == 127 && (p[1] == 3u || p[1] == 4u)) (p[2] == 2u ? p[5] : p[4]) &= p[2] == 2u ? 0x00u : 0xF7u;
            return true;
        };
        b.start();
        CHECK(b.plain(), "no controller support: E0 (%d)", k);
    }
    /* a central that shows its page 2 only when asked */
    {
        Bench b(true, true);
        b.start();
        CHECK(b.lmp[P].peer_sc_ctrl && b.lmp[P].peer_ping && b.lmp[C].peer_ping, "known on both sides");
        /* afterwards nothing of it changes */
        b.say(P, { (uint8_t)((127u << 1) | 1u), 3u, 1u, 2u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u });
        b.say(P, { (uint8_t)((127u << 1) | 1u), 3u, 2u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u });
        CHECK(btc_lmp_link_secure(&b.lmp[C]), "features do not change on a link");
    }
    std::printf("PASS: Secure Connections by the features of both sides\n");
    return 0;
}

static int test_downgrade(void)
{
    /* a key of P-256, and a peer that has lost Secure Connections: refused, the key stays */
    for (int k = 0; k < 2; k++) {
        Bench b(true, true);
        b.start();
        CHECK(b.secure(), "paired");
        b.end();
        btc_lmp_set_secure(&b.lmp[1 - k], false); /* the peer of node k */
        btc_lmp_set_pairable(&b.lmp[P], false);
        b.start();
        CHECK(!b.up() && !b.lmp[C].encrypted && !b.lmp[P].encrypted, "no link with E0 (%d)", k);
        CHECK(b.lmp[k].has_link_key && btc_lmp_key_secure(&b.lmp[k]) && !b.n[k].lk, "the key stays (%d)", k);
        if (k == C) {
            CHECK(b.n[C].done && !b.n[C].ok && b.n[C].err == 0x05u && b.sent(C, 11) == 0, "the central gives up");
        } else {
            CHECK(b.sent(P, 4, 11) == 1 && b.sent(P, 12) == 0, "the peripheral does not answer");
        }
        /* and with it again: as before */
        b.end();
        btc_lmp_set_secure(&b.lmp[1 - k], true);
        std::memcpy(b.lmp[1 - k].link_key, b.lmp[k].link_key, 16u); /* the central gives its key up when it is refused */
        b.lmp[1 - k].has_link_key = true;
        btc_lmp_set_key_secure(&b.lmp[1 - k], true);
        b.start();
        CHECK(b.secure() && !b.n[C].lk && !b.n[P].lk, "the same device again (%d)", k);
        if (k == P) {
            /* in pairing mode it is a stranger like any other */
            b.end();
            btc_lmp_set_secure(&b.lmp[C], false);
            btc_lmp_set_pairable(&b.lmp[P], true);
            b.start();
            CHECK(b.plain() && b.n[P].lk && !btc_lmp_key_secure(&b.lmp[P]), "a new pairing, if that is allowed");
        }
    }
    /* a key of P-192 with Secure Connections on both sides: used, with the new authentication and AES */
    {
        Bench b(true, false);
        b.start();
        CHECK(b.plain() && !btc_lmp_key_secure(&b.lmp[C]), "paired with P-192");
        b.end();
        btc_lmp_set_secure(&b.lmp[P], true);
        b.start();
        CHECK(b.secure() && !b.n[C].lk && !btc_lmp_key_secure(&b.lmp[C]), "an old key goes on to be used");
    }
    std::printf("PASS: a key of P-256 is used with Secure Connections only\n");
    return 0;
}

static int test_authentication(void)
{
    /* another key on the other side: the central finds out first, and shows nothing */
    {
        Bench b(true, true);
        b.start();
        b.end();
        b.lmp[P].link_key[3] ^= 1u;
        b.start();
        CHECK(b.sent(P, 12) == 2 && b.sent(C, 12) == 1, "no answer of the central to a wrong one");
        CHECK(b.secure() && b.n[C].lk && b.n[P].lk, "and a new pairing");
    }
    /* the peripheral has lost its key */
    {
        Bench b(true, true);
        b.start();
        b.end();
        btc_lmp_clear_link_key(&b.lmp[P]);
        b.start();
        CHECK(b.sent(P, 4, 11) == 1 && b.secure() && b.n[C].lk, "PIN or Key Missing: a new pairing");
    }
    /* a central that answers wrongly: over, and the key stays */
    {
        Bench b(true, true);
        b.start();
        b.end();
        b.filter = [](int from, Pdu &p) { if (from == C && (p[0] >> 1) == 12) p[2] ^= 1u; return true; };
        b.start();
        CHECK(!b.lmp[P].authenticated && btc_lmp_link_useless(&b.lmp[P]) && b.lmp[P].has_link_key, "a wrong answer of the central");
        CHECK(!b.lmp[P].encrypted && !b.n[P].aes, "and no encryption, whatever it asks for");
    }
    /* a central that starts encryption without any authentication */
    {
        Bench b(true, true);
        b.start();
        b.end();
        b.filter = [](int from, Pdu &p) { return !(from == C && (p[0] >> 1) == 11); };
        b.start();
        b.filter = nullptr;
        Pdu s(17u, 7u);
        s[0] = 17u << 1;
        b.say(C, { 15u << 1, 1u });
        b.say(C, { 16u << 1, 16u });
        b.say(C, s);
        CHECK(b.sent(P, 4, 17) == 1 && !b.lmp[P].encrypted && !b.n[P].enc_on, "no encryption without authentication");
        CHECK(!btc_lmp_link_useless(&b.lmp[P]), "it can still come");
    }
    /* both at once: the central's goes on, the peripheral's is refused with 0x23 */
    {
        Bench b(true, true);
        b.start();
        b.end();
        bool sent = false;
        Bench *bp = &b;
        b.filter = [&sent, bp](int from, Pdu &p) {
            if (from == C && (p[0] >> 1) == 11 && !sent) {
                sent = true;
                /* what this module never does itself as the peripheral */
                bp->lmp[P].sa_state = BTC_SA_ASKED;
                bp->lmp[P].sa_tid   = 1u;
                std::memset(bp->lmp[P].pending_au_rand, 0x11, 16u);
                Pdu q(17u, 0x11u);
                q[0] = (uint8_t)((11u << 1) | 1u);
                bp->wire.push_front({ P, q });
            }
            return true;
        };
        b.start();
        Pdu no;
        CHECK(sent && b.sent(C, 4, 11, &no) == 1 && no[2] == 0x23u && (no[0] & 1u) == 1u, "the peripheral's is refused");
        CHECK(b.secure() && b.sent(P, 11) == 2 && b.sent(P, 12) == 1 && b.sent(C, 12) == 1, "and the central's goes on");
        CHECK(!b.n[P].lk && !b.n[C].lk, "with the same key");
    }
    /* the peer asks again while the link is encrypted: a new key with the next pause */
    for (int who = 0; who < 2; who++) {
        Bench b(true, true);
        b.start();
        uint8_t old[16], fake[16];
        std::memcpy(old, b.n[C].key, 16u);
        std::memset(fake, 0x42, 16u);
        const int o = 1 - who;
        /* `who` is played by hand */
        Pdu q(17u, 0x42u), rnd;
        q[0] = (uint8_t)((11u << 1) | (who == P ? 1u : 0u));
        b.log.clear();
        b.filter = [&](int from, Pdu &) { return from == who; }; /* what `o` says does not reach the module that plays `who` */
        std::vector<Pdu> heard;
        b.filter = [&](int from, Pdu &p) { if (from == o) { heard.push_back(p); return false; } return true; };
        b.say(who, q);
        CHECK(heard.size() == (o == P ? 2u : 1u) && (heard[0][0] >> 1) == 11 && (heard[0][0] & 1u) == (q[0] & 1u), "its own number, in the same transaction");
        rnd = heard[0];
        uint8_t sc[4], sp[4], aco[8];
        br_sc_h4_h5(b.n[C].lkey, kAddr[C], kAddr[P], who == C ? fake : &rnd[1], who == C ? &rnd[1] : fake, sc, sp, aco);
        if (o == P) CHECK((heard[1][0] >> 1) == 12 && !std::memcmp(&heard[1][1], sp, 4), "the peripheral answers first");
        const uint8_t *mine = who == C ? sc : sp;
        b.say(who, { (uint8_t)((12u << 1) | (q[0] & 1u)), mine[0], mine[1], mine[2], mine[3] });
        if (o == C) CHECK(heard.size() == 2u && (heard[1][0] >> 1) == 12 && !std::memcmp(&heard[1][1], sc, 4), "the central after it");
        CHECK(!std::memcmp(b.lmp[o].sc_aco, aco, 8) && b.lmp[o].encrypted && b.lmp[o].setup_ok, "a new ACO, the link as it was");
        /* a wrong answer to the next one */
        heard.clear();
        b.say(who, q);
        b.say(who, { (uint8_t)((12u << 1) | (q[0] & 1u)), 1u, 2u, 3u, 4u });
        CHECK(btc_lmp_link_useless(&b.lmp[o]) && b.lmp[o].has_link_key && !std::memcmp(b.lmp[o].sc_aco, aco, 8), "a wrong one ends the link");
    }
    /* answers that nobody asked for */
    {
        Bench b(true, true);
        b.start();
        const size_t before = b.log.size();
        b.say(C, { 12u << 1, 1u, 2u, 3u, 4u });
        b.say(P, { (uint8_t)((12u << 1) | 1u), 1u, 2u, 3u, 4u });
        b.say(P, { 4u << 1, 11u, 0x06u });
        CHECK(b.log.size() == before + 3u && b.secure() && b.lmp[C].has_link_key, "answers to nothing");
    }
    std::printf("PASS: secure authentication (wrong keys, no key, both at once, again on an encrypted link)\n");
    return 0;
}

static int test_encryption(void)
{
    /* no way back to a clear link, no short keys, no new numbers while encryption is on its way */
    {
        Bench b(true, true);
        b.start();
        Pdu no;
        for (int from = 0; from < 2; from++) {
            b.log.clear();
            b.say(from, { (uint8_t)((15u << 1) | (from == P ? 1u : 0u)), 0u });
            CHECK(b.sent(1 - from, 4, 15, &no) == 1 && no[2] == 0x25u && b.lmp[1 - from].encrypted, "mode 0 is refused");
        }
        b.end();
        b.filter = [](int from, Pdu &p) { if (from == C && (p[0] >> 1) == 16) p[1] = 15u; return true; };
        b.start();
        CHECK(!b.up() && !b.n[P].enc_on && b.sent(P, 4, 16) == 1, "a key of 15 octets");
        b.end();
        b.filter = [&b](int from, Pdu &p) {
            if (from == C && (p[0] >> 1) == 16) {
                Pdu q(17u, 0x33u);
                q[0] = 11u << 1;
                b.wire.push_front({ C, q });
            }
            return true;
        };
        b.start();
        CHECK(b.sent(P, 4, 11, &no) == 1 && no[2] == 0x24u && b.secure(), "no new ACO before encryption is on");
    }
    /* new keys: by the central, by the peripheral, by both at once (4.2.5.5, 4.2.5.6) */
    for (int who = 1; who < 4; who++) {
        Bench b(true, true);
        b.start();
        uint8_t key[16], iv[8];
        std::memcpy(key, b.n[C].key, 16u);
        std::memcpy(iv, b.n[C].iv, 8u);
        b.log.clear();
        for (int k = 0; k < 2; k++) {
            b.lmp[k].key_ticks = BTC_LMP_KEY_PERIPH - 1u;
            if (who & (1 << k)) btc_lmp_on_tick(&b.lmp[k]);
        }
        b.pump();
        Pdu q;
        CHECK(b.secure() && b.n[C].enc_on && b.n[P].enc_on && b.n[C].starts == 2 && b.n[P].starts == 2, "off and on again (%d)", who);
        CHECK(b.sent(who == 2 ? P : C, 66, -1, &q) == 1 && q.size() == 17u, "LMP_pause_encryption_aes_req");
        CHECK((q[0] & 1u) == (who == 2 ? 1u : 0u), "with the TID of its role");
        CHECK(!std::memcmp(b.n[C].iv, &q[1], 8) && std::memcmp(iv, b.n[C].iv, 8) != 0, "the IV is in it");
        CHECK(!std::memcmp(b.n[C].key, key, 16), "the key is the same: no new authentication");
        CHECK(b.sent(P, 127, 23) == (who == 2 ? 0 : 1) && b.sent(C, 127, 23) == 0, "the peripheral's answer to it");
        CHECK(b.sent(C, 18) == 1 && b.sent(C, 17) == 1 && b.sent(P, 127, 24) == (who == 2 ? 1 : 0), "one stop, one start");
        CHECK(b.sent(C, 15) + b.sent(P, 15) + b.sent(C, 16) + b.sent(P, 16) + b.sent(C, 11) + b.sent(P, 11) == 0, "and nothing else");
        for (const btc_lmp_t &l : b.lmp) {
            CHECK(l.key_ticks < 2u && l.ep_state == BTC_EP_OFF && !l.ep_ours && !btc_lmp_link_useless(&l), "a new start");
        }
    }
    /* the E0 request in its place, from either side: refused, a link with AES has no IV in it */
    for (int from = 0; from < 2; from++) {
        Bench b(true, true);
        b.start();
        b.log.clear();
        Pdu no;
        b.say(from, { (uint8_t)((127u << 1) | (from == P ? 1u : 0u)), 23u });
        CHECK(b.sent(1 - from, 127, 2, &no) == 1 && no[2] == 127u && no[3] == 23u && no[4] == 0x24u && b.secure(), "E0's pause is refused");
    }
    /* AES's request on a link with E0, with and without Secure Connections of our own */
    for (int on = 0; on < 2; on++) {
        Bench b(on != 0, false);
        b.start();
        b.log.clear();
        Pdu q(17u, 0x77u), no;
        q[0] = (uint8_t)((66u << 1) | 1u);
        b.say(P, q);
        CHECK(b.sent(C, 4, 66, &no) == 1 && no[2] == (on ? 0x24u : 0x1Au) && b.plain() == false && b.lmp[C].encrypted, "refused");
    }
    /* a peer that cannot pause: the key gets old, and then the link ends; it is never in the clear */
    {
        Bench b(true, true);
        b.start();
        b.lmp[C].peer_pause = b.lmp[P].peer_pause = false;
        b.lmp[C].key_ticks = BTC_LMP_KEY_TICKS - 1u;
        btc_lmp_on_tick(&b.lmp[C]);
        CHECK(b.wire.empty() && b.lmp[C].encrypted && b.lmp[C].ep_state == BTC_EP_OFF && !btc_lmp_link_useless(&b.lmp[C]), "stays as it is");
    }
    std::printf("PASS: AES-CCM started, paused and resumed; never off\n");
    return 0;
}

static int test_wrong_mic_and_silence(void)
{
    Bench b(true, true);
    b.start();
    for (uint8_t k = 1; k < 5; k++) {
        b.log.clear();
        btc_lmp_on_mic_failed(&b.lmp[P], k);
        b.pump();
        CHECK(b.sent(P, 66) == (k == 3u ? 1 : 0) && b.secure(), "a new key after the third");
    }
    /* a quiet link is asked for something with a MIC, 20 s after the last */
    const auto ticks = [&](unsigned k) { for (unsigned i = 0; i < k; i++) btc_lmp_on_tick(&b.lmp[C]); };
    b.log.clear();
    b.lmp[C].sc_quiet = 0u;
    ticks(BTC_LMP_PING_TICKS - 1u);
    CHECK(b.wire.empty(), "not before");
    ticks(1u);
    CHECK(b.wire.size() == 1u && b.wire[0].second == (Pdu{ 127u << 1, 33u }), "LMP_ping_req");
    b.pump();
    CHECK(b.sent(P, 127, 34) == 1 && b.lmp[C].sc_quiet == 0u && b.secure(), "and its answer");
    /* music and the like are signs of life too */
    ticks(BTC_LMP_PING_TICKS - 1u);
    btc_lmp_sniff_work(&b.lmp[C], true, 5u, 1u);
    ticks(BTC_LMP_PING_TICKS - 1u);
    CHECK(b.wire.empty(), "data has a MIC as well");
    btc_lmp_sniff_work(&b.lmp[C], true, 5u, 0u);
    ticks(1u);
    CHECK(b.wire.size() == 1u, "what we send has not");
    /* no answer */
    b.wire.clear();
    ticks(BTC_LMP_QUIET_TICKS - BTC_LMP_PING_TICKS - 1u);
    CHECK(!btc_lmp_link_useless(&b.lmp[C]) && b.wire.empty(), "patient");
    ticks(1u);
    CHECK(btc_lmp_link_useless(&b.lmp[C]), "nobody there that has the key");
    ticks(1000u);
    CHECK(btc_lmp_link_useless(&b.lmp[C]), "and that stays");
    b.end();
    CHECK(!b.lmp[C].sc_quiet, "the next link starts anew");
    /* on a link with E0 nothing of the sort */
    {
        Bench e(true, false);
        e.start();
        e.wire.clear();
        for (unsigned i = 0; i < 300u; i++) btc_lmp_on_tick(&e.lmp[C]);
        CHECK(!btc_lmp_link_useless(&e.lmp[C]), "E0: no ping");
        e.log.clear();
        e.say(C, { 127u << 1, 33u });
        CHECK(e.sent(P, 127, 2) == 1, "unknown to a side without it");
    }
    std::printf("PASS: wrong MICs and a link gone quiet\n");
    return 0;
}

static int test_public_keys(void)
{
    /* no point of the curve; our own key; a key of the other kind; in every case no pairing */
    for (int from = 0; from < 2; from++) {
        for (int k = 0; k < 4; k++) {
            Bench b(true, true);
            int part = 0, mine = 0;
            uint8_t own[64];
            b.filter = [&](int f, Pdu &p) {
                const int op = p[0] >> 1;
                if (op == 62 && f != from) std::memcpy(&own[16 * mine++], &p[1], 16u);
                if (op == 62 && f == from) {
                    if (k == 0 && part == 3) p[9] ^= 1u;
                    if (k == 1 && from == P) std::memcpy(&p[1], &own[16 * part], 16u);          /* the central's key back */
                    if (k == 2 && from == P && part < 2) std::memcpy(&p[1], &own[16 * part], 16u); /* the same x alone */
                    part++;
                }
                if (op == 61 && f == from && k == 3) { p[2] = 1u; p[3] = 48u; }
                return true;
            };
            if (from == C && (k == 1 || k == 2)) continue; /* the peripheral's comes after it: nothing to send back yet */
            b.start();
            CHECK(!b.lmp[C].encrypted && !b.lmp[P].encrypted && !b.n[1 - from].lk, "no key (%d from %d)", k, from);
            CHECK(!b.lmp[1 - from].ssp_active || k == 3, "and no pairing left (%d from %d)", k, from);
        }
    }
    std::printf("PASS: public keys that are none\n");
    return 0;
}

static int test_voice(void)
{
    for (int on = 0; on < 2; on++) {
        for (int who = 0; who < 2; who++) {
            Bench b(on != 0, on != 0);
            btc_lmp_set_voice(&b.lmp[C], true);
            btc_lmp_set_voice(&b.lmp[P], true);
            b.start();
            CHECK(b.up(), "up");
            CHECK(btc_lmp_sync_open2(&b.lmp[who], BTC_SYNC_HV3, 2u) == (on == 0), "SCO only without AES (%d)", on);
            b.pump();
            CHECK(b.n[C].syncs == (on ? 0 : 1), "SCO (%d %d)", on, who);
            if (on) {
                /* asked for by the peer: refused */
                b.log.clear();
                Pdu q{ (uint8_t)((43u << 1) | (who == P ? 1u : 0u)), 1u, 0u, 0u, 6u, 2u, 2u };
                b.say(who, q);
                CHECK(b.sent(1 - who, 4, 43) == 1 && b.n[C].syncs == 0, "a request for SCO is refused");
                /* eSCO it takes, and no SCO in its place when that fails */
                CHECK(btc_lmp_sync_open2(&b.lmp[who], BTC_SYNC_EV3 | BTC_SYNC_HV3, 2u), "eSCO can be asked for");
                b.log.clear();
                b.filter = [&](int from, Pdu &p) {
                    if (from == 1 - who && (p[0] >> 1) == 127 && (p[1] == 1u || p[1] == 12u)) {
                        p = { (uint8_t)((127u << 1) | (who == P ? 1u : 0u)), 2u, 127u, 12u, 0x1Au };
                    }
                    return true;
                };
                b.pump();
                CHECK(b.sent(C, 43) + b.sent(P, 43) == 0 && b.n[who].sync_status == 0x1A, "refused: no SCO instead");
                b.filter = nullptr;
            }
        }
    }
    {
        Bench b(true, true);
        btc_lmp_set_voice(&b.lmp[C], true);
        btc_lmp_set_voice(&b.lmp[P], true);
        b.start();
        CHECK(btc_lmp_sync_open2(&b.lmp[C], BTC_SYNC_EV3 | BTC_SYNC_HV3, 3u), "eSCO");
        b.pump();
        CHECK(b.n[C].sync_status == 0 && b.n[C].esco && b.n[P].esco && b.secure(), "a call over AES-CCM");
    }
    std::printf("PASS: calls next to AES-CCM are eSCO\n");
    return 0;
}

static int test_slots(void)
{
    /* what the radio takes with a MIC counts on these links, and only there */
    for (int on = 0; on < 2; on++) {
        for (int with_mic = 1; with_mic <= 3; with_mic += 2) {
            Bench b(on != 0, true);
            for (btc_lmp_t &l : b.lmp) {
                btc_lmp_set_central_rx_slots(&l, 3u);
                btc_lmp_set_peripheral_rx_slots(&l, 3u);
                btc_lmp_set_secure_rx_slots(&l, (uint8_t)with_mic, (uint8_t)with_mic);
            }
            b.start();
            for (int k = 0; k < 4; k++) { btc_lmp_on_tick(&b.lmp[C]); btc_lmp_on_tick(&b.lmp[P]); b.pump(); }
            CHECK(b.up() && btc_lmp_link_secure(&b.lmp[C]) == (on != 0), "up");
            const unsigned want = on ? (unsigned)with_mic : 3u;
            CHECK(b.lmp[C].peer_max_slots_allowed == want && b.lmp[P].peer_max_slots_allowed == want, "%u slots (%d, %d): %u %u", want, on,
                  with_mic, b.lmp[C].peer_max_slots_allowed, b.lmp[P].peer_max_slots_allowed);
        }
    }
    std::printf("PASS: packet lengths with a MIC\n");
    return 0;
}

int main(void)
{
    int (*const tests[])(void) = { test_pairing, test_features, test_downgrade, test_authentication, test_encryption,
                                   test_wrong_mic_and_silence, test_public_keys, test_voice, test_slots };
    int bad = 0;
    for (auto t : tests) {
        bad += t();
    }
    std::printf(bad ? "secure link manager: %d FAILED\n" : "secure link manager: all passed\n", bad);
    return bad ? 1 : 0;
}
