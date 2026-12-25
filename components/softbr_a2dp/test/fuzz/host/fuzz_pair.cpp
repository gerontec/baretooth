/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for pairing with the user's yes (btc_lmp_set_confirm, btc_lmp.cpp).
 *
 * Two sides of the module talk to each other and the input decides what becomes of each PDU between them: delivered,
 * lost, sent twice, changed, held back, or an old one again; when ticks pass; and what the users answer. The link layer
 * would let none of that happen, but a peer can send whatever it likes, and this gets it past the public keys, which
 * bytes at random do not (fuzz_lmp).
 *
 * What must hold for the side under test, whatever the other sends:
 *  - a link key only when nobody had to be asked, or after a yes to the last question (a number to be typed on the
 *    peer: after the 20 rounds it takes; one typed here: after Enter and those rounds, and it was the peer's as well);
 *  - nothing that depends on the number goes out before Enter;
 *  - each question is settled (BTC_PAIR_DONE) once, before the next one, and none is left when the link is gone;
 *  - with data passed another way (btc_oob.h; the third byte says who has what of the other, right or not): no question,
 *    no key against data that is not the other side's, none without it while it is there (a pairing uses it up), and
 *    none without a question when neither has the other's data;
 *  - with a security level (btc_lmp_set_level; bits 4 to 7 of the first byte, one level for each side): no key that is
 *    worth less than the level, and a key counts as checked only when a person or the data has checked it.
 * With Secure Connections (fuzz_pair_sc; the second byte says which side has it) also:
 *  - a link where both have it is encrypted with AES-CCM, after an authentication, or not at all, and off only for a pause;
 *  - each start has another IV than the one before it.
 */
#include "btc_lmp.h"
#include "btc_oob.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <deque>
#include <vector>

namespace {

const uint8_t kAddr[2][6] = { { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u }, { 0xFFu, 0xEEu, 0xDDu, 0xCCu, 0xBBu, 0xAAu } };

#define MUST(c)                                                                                                        \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::fprintf(stderr, "fuzz_pair: not true: %s\n", #c);                                                     \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (0)

enum { kNone = 0u, kRight, kWrongHash, kWrongSecret };

struct Side {
    int        id   = 0;
    btc_lmp_t *lmp  = nullptr;
    std::deque<std::vector<uint8_t>> *out = nullptr;
    uint32_t   prng = 1u;
    bool       open = false;    /* a question is out */
    uint8_t    what = 0u;
    bool       yes  = false;    /* and was answered with yes */
    bool       peer_opened = false;
    bool       needs_yes = false;
    uint32_t   typed = 0u;      /* for the question that is out */
    std::vector<uint32_t> numbers; /* shown, or typed and entered */
    Side      *other = nullptr;
    uint8_t    has = 0u;        /* of the other's data: kNone... */
    bool       used = false;    /* and a pairing has used it up */
    uint8_t    pdu = 0u;        /* the one that is being taken in */
    bool       started = false; /* with AES */
    uint8_t    iv[8] = {};
};

void on_send(void *ctx, const uint8_t *pdu, uint8_t len)
{
    Side *s = static_cast<Side *>(ctx);
    MUST(len >= 1u && len <= 17u);
    MUST(!s->open || s->what != BTC_PAIR_TYPE || s->yes || (pdu[0] >> 1) < 63u || (pdu[0] >> 1) > 65u);
    if (s->out->size() < 64u) {
        s->out->emplace_back(pdu, pdu + len);
    }
}

void on_start_enc(void *ctx, const uint8_t en_rand[16], const uint8_t kc[16])
{
    (void)kc;
    MUST(!btc_lmp_link_secure(static_cast<Side *>(ctx)->lmp));
    uint8_t p[17] = { static_cast<uint8_t>(17u << 1) };
    std::memcpy(&p[1], en_rand, 16u);
    on_send(ctx, p, sizeof(p));
}

void on_periph_enc(void *ctx, bool on, const uint8_t kc[16])
{
    (void)kc;
    btc_lmp_t *lmp = static_cast<Side *>(ctx)->lmp;
    MUST(!btc_lmp_link_secure(lmp) || (!on && (lmp->ep_state == BTC_EP_STOPPING || lmp->ep_state == BTC_EP_ASKED)));
    btc_lmp_on_encryption_state(lmp, 0u, on);
}

#if SOFTBR_WITH_SECURE_CONNECTIONS
void aes_started(Side *s, const uint8_t iv[8])
{
    MUST(btc_lmp_link_secure(s->lmp) && s->lmp->sc_aco_ok);
    /* ours is new each time; the peer's is its own business, and an old one again is ours to send here */
    MUST(!s->started || !s->lmp->ep_ours || std::memcmp(s->iv, iv, 8u) != 0);
    s->started = true;
    std::memcpy(s->iv, iv, 8u);
}

void on_start_aes(void *ctx, const uint8_t en_rand[16], const uint8_t key[16], const uint8_t iv[8])
{
    (void)key;
    aes_started(static_cast<Side *>(ctx), iv);
    uint8_t p[17] = { static_cast<uint8_t>(17u << 1) };
    std::memcpy(&p[1], en_rand, 16u);
    on_send(ctx, p, sizeof(p));
}

void on_periph_aes(void *ctx, const uint8_t key[16], const uint8_t iv[8])
{
    (void)key;
    aes_started(static_cast<Side *>(ctx), iv);
    btc_lmp_on_encryption_state(static_cast<Side *>(ctx)->lmp, 0u, true);
}

void on_stop(void *ctx)
{
    MUST(static_cast<Side *>(ctx)->lmp->ep_state == BTC_EP_STOPPING);
    const uint8_t p[1] = { static_cast<uint8_t>(18u << 1) };
    on_send(ctx, p, sizeof(p));
}
#endif

void on_rand(void *ctx, uint8_t *out, size_t len)
{
    Side *s = static_cast<Side *>(ctx);
    for (size_t i = 0; i < len; i++) {
        s->prng = s->prng * 1103515245u + 12345u;
        out[i]  = static_cast<uint8_t>(s->prng >> 16);
    }
}

void on_pairing(void *ctx, uint8_t what, uint32_t number, bool ok)
{
    Side *s = static_cast<Side *>(ctx);
    MUST(number < 1000000u);
    if (what == BTC_PAIR_DONE) {
        MUST(s->open);
        MUST(!ok || s->yes || s->what == BTC_PAIR_SHOW);
        s->open = false;
    } else {
        MUST(!s->open && !s->lmp->oob_on);
        s->open  = true;
        s->what  = what;
        s->yes   = false;
        s->typed = 0u;
        if (what == BTC_PAIR_SHOW) {
            s->numbers.push_back(number);
        }
    }
}

void on_key(void *ctx, const uint8_t bd[6], const uint8_t key[16])
{
    (void)bd;
    (void)key;
    Side *s = static_cast<Side *>(ctx);
    bool by_data = false;
    MUST(!s->lmp->oob || s->lmp->oob->peer != BTC_OOB_FAILED); /* data that did not fit: not without it instead */
    if (s->pdu == 9u) { /* LMP_comb_key: with a PIN, which has no place where there is data */
        MUST(s->has == kNone || s->used);
    } else {
        by_data = s->lmp->local_iocap[1] != 0u || (s->lmp->oob && s->lmp->peer_iocap[1] == 1u);
        MUST(s->has != kWrongHash && s->other->has != kWrongSecret);
        MUST(by_data ? s->has != kNone || s->other->has == kRight : s->has == kNone || s->used);
        MUST(!by_data || !s->open);
        MUST(!s->used || s->lmp->local_iocap[1] == 0u);
        s->used = s->used || s->lmp->local_iocap[1] != 0u;
    }
    MUST(!s->needs_yes || s->open || by_data); /* a device that came to us: never without a question */
#if BTC_LMP_LEVELS
    /* what is asked for is there, and what is called checked was: by data, or by a number and a yes to it */
    MUST(!btc_lmp_key_checked(s->lmp) || by_data || (s->open && s->what != BTC_PAIR_ASK));
    MUST(s->lmp->level == BTC_LEVEL_ANY || btc_lmp_key_checked(s->lmp));
    MUST(s->lmp->level != BTC_LEVEL_SECURE || btc_lmp_key_secure(s->lmp));
#endif
    MUST(!s->open || s->yes || s->what == BTC_PAIR_SHOW);
    MUST(!s->open || (s->what != BTC_PAIR_SHOW && s->what != BTC_PAIR_TYPE) || s->lmp->passkey_round == 20u);
    if (s->open && s->what == BTC_PAIR_TYPE) {
        const std::vector<uint32_t> &n = s->other->numbers;
        MUST(std::find(n.begin(), n.end(), s->typed) != n.end());
    }
}

/* What each side has given out. It takes long to make: once is enough. */
struct Oob {
    btc_oob_t      own[2]  = {};
    btc_oob_data_t data[2] = {};
    Oob()
    {
        for (int i = 0; i < 2; i++) {
            Side s;
            s.prng = 77u + static_cast<uint32_t>(i);
            btc_oob_create(&own[i], SOFTBR_WITH_SECURE_CONNECTIONS != 0, on_rand, &s, &data[i]);
            std::memcpy(data[i].addr, kAddr[i], 6u);
        }
    }
};

} /* namespace */

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!data || size < 4u) {
        return 0;
    }
    static const Oob made;
    btc_oob_t     oob[2] = { made.own[0], made.own[1] };
    const uint8_t setup = data[0];
    btc_lmp_t     lmp[2] = {};
    std::deque<std::vector<uint8_t>> to[2]; /* what waits for each side */
    std::vector<std::vector<uint8_t>> seen;
    Side side[2];
    for (int i = 0; i < 2; i++) {
        side[i].id          = i;
        side[i].lmp         = &lmp[i];
        side[i].out         = &to[1 - i];
        side[i].prng        = static_cast<uint32_t>(data[1]) * 2654435761u + static_cast<uint32_t>(i) + 1u;
        side[i].peer_opened = i == 1;
        side[i].other       = &side[1 - i];
        btc_lmp_ops_t ops         = {};
        ops.ctx                   = &side[i];
        ops.send_lmp              = on_send;
        ops.start_encryption      = on_start_enc;
        ops.random_bytes          = on_rand;
        ops.on_link_key           = on_key;
        ops.on_pairing            = on_pairing;
        ops.peripheral_encryption = i == 1 ? on_periph_enc : nullptr;
#if SOFTBR_WITH_SECURE_CONNECTIONS
        ops.start_encryption_aes      = on_start_aes;
        ops.peripheral_encryption_aes = i == 1 ? on_periph_aes : nullptr;
        ops.stop_encryption           = on_stop;
#endif
        btc_lmp_init(&lmp[i], &ops, kAddr[i], i ? "peripheral" : "central", "0000");
        btc_lmp_set_secure(&lmp[i], (data[1] & 3u) == 0u || ((data[1] >> i) & 1u) != 0u);
        const uint8_t confirm = static_cast<uint8_t>((setup >> (2 * i)) & 3u);
        btc_lmp_set_confirm(&lmp[i], confirm);
        side[i].needs_yes = i == 1 && confirm != BTC_CONFIRM_NONE;
        btc_lmp_set_level(&lmp[i], static_cast<uint8_t>(((setup >> (4 + 2 * i)) & 3u) % 3u));
        side[i].has       = static_cast<uint8_t>((data[2] >> (2 * i)) & 3u);
        if (side[i].has != kNone) {
            btc_oob_data_t d   = made.data[1 - i];
            const uint8_t  bit = static_cast<uint8_t>(1u << (data[2] >> 5));
            if (side[i].has == kWrongHash) {
                d.p192.c[data[1] & 15u] ^= bit;
                d.p256.c[data[1] & 15u] ^= bit;
            } else if (side[i].has == kWrongSecret) {
                d.p192.r[data[1] & 15u] ^= bit;
                d.p256.r[data[1] & 15u] ^= bit;
            }
            btc_oob_accept(&oob[i], &d);
        }
        if ((data[2] & 0x1Fu) != 0u) { /* else as it is without any of it */
            btc_lmp_set_oob(&lmp[i], &oob[i]);
        }
    }
    btc_lmp_start_peripheral(&lmp[1], kAddr[0]);
    btc_lmp_start(&lmp[0], kAddr[1], BTC_LMP_GOAL_CONNECT);

    for (size_t i = 3u; i < size && i < 1024u; i++) {
        const uint8_t op  = data[i];
        const int     who = op & 1;
        std::deque<std::vector<uint8_t>> &q = to[who];
        switch ((op >> 1) & 0x0Fu) {
        case 1u: /* lost */
            if (!q.empty()) {
                q.pop_front();
            }
            break;
        case 2u: /* twice */
            if (!q.empty()) {
                q.push_front(q.front());
            }
            break;
        case 3u: /* changed */
            if (!q.empty() && i + 2u < size) {
                std::vector<uint8_t> &p = q.front();
                p[data[i + 1u] % p.size()] ^= data[i + 2u];
                i += 2u;
            }
            break;
        case 4u: /* later */
            if (q.size() > 1u) {
                q.push_back(q.front());
                q.pop_front();
            }
            break;
        case 5u: /* an old one again */
            if (!seen.empty() && i + 1u < size) {
                q.push_front(seen[data[++i] % seen.size()]);
            }
            break;
        case 6u:
            for (int t = 0; t <= (op >> 5); t++) {
                btc_lmp_on_tick(&lmp[who]);
            }
            break;
        case 7u:
        case 8u: {
            const bool yes = ((op >> 1) & 0x0Fu) == 7u;
            if (side[who].open && side[who].what != BTC_PAIR_SHOW && side[who].what != BTC_PAIR_TYPE &&
                lmp[who].pair_answer == BTC_ANSWER_WAIT) {
                side[who].yes = yes;
            }
            (void)btc_lmp_confirm(&lmp[who], yes);
            break;
        }
        case 11u: /* keys: the number of the other side as it should be, or one of them */
            if (side[who].open && side[who].what == BTC_PAIR_TYPE && !side[who].yes) {
                Side &s = side[who];
                char  keys[16] = { "0123456789\b\r"[(op >> 5) + (i & 7u) % 5u], 0 };
                if ((op >> 5) < 5u) {
                    (void)std::snprintf(keys, sizeof(keys), "%s%u\r", (op & 0x20u) ? "" : "7\b",
                                        static_cast<unsigned>(s.other->numbers.empty() ? 5u : s.other->numbers.back()));
                }
                for (const char *k = keys; *k != 0; k++) {
                    const uint32_t before = lmp[who].passkey;
                    if (*k == '\r' && lmp[who].passkey_digits != 0u) {
                        s.yes   = true; /* what goes out does so in the call */
                        s.typed = before;
                        s.numbers.push_back(before);
                    }
                    const bool took = btc_lmp_pair_key(&lmp[who], *k);
                    MUST(took || !s.yes || !s.open || *k != '\r');
                }
            }
            break;
        case 9u: /* one made up */
            if (i + 1u < size) {
#if SOFTBR_WITH_SECURE_CONNECTIONS
                static const uint8_t kOps[] = { 3u, 4u, 8u, 9u, 11u, 12u, 61u, 62u, 63u, 64u, 65u, 15u, 16u, 17u, 18u, 66u };
#else
                static const uint8_t kOps[] = { 3u, 4u, 8u, 9u, 11u, 12u, 61u, 62u, 63u, 64u, 65u };
#endif
                std::vector<uint8_t> p(17u, static_cast<uint8_t>(i));
                p[0] = static_cast<uint8_t>((kOps[data[i + 1u] % sizeof(kOps)] << 1) | (1 - who));
                p[1] = data[i + 1u];
                i++;
                q.push_front(p);
            }
            break;
#if SOFTBR_WITH_SECURE_CONNECTIONS
        case 10u: /* time for a new key */
            if (op & 0x20u) {
                btc_lmp_on_mic_failed(&lmp[who], 3u);
            } else if (lmp[who].encrypted) {
                lmp[who].key_ticks = BTC_LMP_KEY_PERIPH;
                lmp[who].key_next  = 0u;
                btc_lmp_on_tick(&lmp[who]);
            }
            break;
#endif
        default: { /* most of the time: on it goes, a few at once */
            for (int n = 0; n <= (op >> 6) && !q.empty(); n++) {
                std::vector<uint8_t> p = q.front();
                q.pop_front();
                if ((data[2] & 0x10u) && who == (data[1] >> 7) && p.size() >= 5u && (p[0] >> 1) == 127u &&
                    (p[1] == 25u || p[1] == 26u)) {
                    p[2] = 0x02u; /* a peer that says it has keys only: the number is to be typed there */
                }
                if (seen.size() < 64u) {
                    seen.push_back(p);
                }
                if (who == 0 && p.size() >= 2u && (p[0] >> 1) == 3u && p[1] == 17u) {
                    btc_lmp_on_encryption_state(&lmp[0], 0u, true);
                }
                side[who].pdu = p[0] >> 1;
                btc_lmp_on_pdu(&lmp[who], p.data(), static_cast<uint8_t>(p.size()));
                side[who].pdu = 0u;
#if SOFTBR_WITH_SECURE_CONNECTIONS
                if (who == 1 && p.size() == 1u && p[0] == static_cast<uint8_t>(18u << 1) && lmp[0].ep_state == BTC_EP_STOPPING) {
                    btc_lmp_on_encryption_state(&lmp[0], 0u, false); /* the central's controller, once it is through */
                }
#endif
            }
            break;
        }
        }
    }
    for (int i = 0; i < 2; i++) {
        btc_lmp_link_ended(&lmp[i]);
        MUST(!side[i].open);
    }
    return 0;
}
