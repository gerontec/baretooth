/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for the Classic LMP and security engine (btc_lmp.cpp).
 *
 * Caller contract (from btc_host.cpp evt_worker_task and br_ll/br_engine.c):
 *  - btc_lmp_init() is called before btc_lmp_start() or btc_lmp_start_peripheral().
 *  - btc_lmp_on_pdu(lmp, pdu, len): lmp and pdu are non-NULL; br_engine.c send_vendor_lmp_rx() enforces
 *    1 <= len <= BR_MAX_DM1_BYTES (17 bytes). We pass len in 0..17 in an exact-sized heap buffer so ASan catches
 *    any out-of-bounds read.
 *  - btc_lmp_on_encryption_state(lmp, status, enc_on): called on BR_VSEVT_ENC_STATE.
 *  - btc_lmp_on_role_change(lmp, status, central): called on BR_HCI_EVT_ROLE_CHANGE.
 *  - btc_lmp_on_tick(lmp): called about twice a second while the ACL link is up.
 *  - btc_lmp_sync_open2() / btc_lmp_sync_close() / btc_lmp_sync_add_failed() / btc_lmp_request_switch(): called from
 *    the host event task.
 *  - No mutable static state exists in btc_lmp.cpp; br_crypto.c initialises constant lookup tables once.
 *  - Built both with default BTC_RX_HOLDS_NEXT_SLOT=0 and with -DBTC_RX_HOLDS_NEXT_SLOT=1 (fuzz_lmp_hold), and with
 *    Secure Connections on every link (fuzz_lmp_sc). A link that has it must never be encrypted with E0, nor with a key
 *    that no authentication went before.
 */
#include "btc_lmp.h"

#include <cstdlib>
#include <cstring>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <deque>
#include <utility>
#include <vector>

namespace {

constexpr uint8_t kMaxLmpLen = 17u; /* BR_MAX_DM1_BYTES */
constexpr size_t  kMaxSteps  = 256u;

const uint8_t kLocalAddr[6] = { 0xFFu, 0xEEu, 0xDDu, 0xCCu, 0xBBu, 0xAAu }; /* AA:BB:CC:DD:EE:FF */
const uint8_t kPeerAddr[6]  = { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u };
const uint8_t kLinkKey[16]  = {
    0x10u, 0x21u, 0x32u, 0x43u, 0x54u, 0x65u, 0x76u, 0x87u,
    0x98u, 0xA9u, 0xBAu, 0xCBu, 0xDCu, 0xEDu, 0xFEu, 0x0Fu,
};

struct ExactBuf {
    uint8_t *heap = nullptr;
    uint8_t  zero = 0u;
    bool     ok   = true;

    ExactBuf(const uint8_t *src, size_t n)
    {
        heap = static_cast<uint8_t *>(std::malloc(n));
        if (n > 0u) {
            if (!heap) {
                ok = false;
                return;
            }
            std::memcpy(heap, src, n);
        }
    }
    ~ExactBuf() { std::free(heap); }
    const uint8_t *data() const { return heap ? heap : &zero; }

    ExactBuf(const ExactBuf &)            = delete;
    ExactBuf &operator=(const ExactBuf &) = delete;
};

struct Reader {
    const uint8_t *p;
    size_t         n;
    size_t         pos = 0u;

    bool has(size_t k) const { return pos <= n && (n - pos) >= k; }

    uint8_t u8()
    {
        if (!has(1u)) {
            return 0u;
        }
        return p[pos++];
    }

    size_t rem() const { return pos < n ? (n - pos) : 0u; }
};

struct FuzzCtx {
    uint32_t       prng          = 0x13572468u;
    bool           take_sync_req = true;
    bool           take_sync_add = true;
    volatile uint8_t sink        = 0u;
    const btc_lmp_t *lmp         = nullptr;

    uint8_t next_rand()
    {
        prng ^= prng << 13;
        prng ^= prng >> 17;
        prng ^= prng << 5;
        return static_cast<uint8_t>(prng & 0xFFu);
    }
};

void cb_send_lmp(void *ctx, const uint8_t *pdu, uint8_t len)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    uint8_t  acc = 0u;
    for (uint8_t i = 0u; i < len; i++) {
        acc ^= pdu[i];
    }
    f->sink ^= acc;
}

void no_e0_here(const FuzzCtx *f)
{
    if (f->lmp && (btc_lmp_link_secure(f->lmp) || f->lmp->link_over)) {
        std::abort();
    }
}

#if SOFTBR_WITH_SECURE_CONNECTIONS
void cb_aes(FuzzCtx *f, const uint8_t key[16], const uint8_t iv[8])
{
    if (f->lmp && (!btc_lmp_link_secure(f->lmp) || !f->lmp->sc_aco_ok || f->lmp->link_over)) {
        std::abort();
    }
    f->sink ^= key[0] ^ key[15] ^ iv[0] ^ iv[7];
}

void cb_start_aes(void *ctx, const uint8_t en_rand[16], const uint8_t key[16], const uint8_t iv[8])
{
    static_cast<FuzzCtx *>(ctx)->sink ^= en_rand[0] ^ en_rand[15];
    cb_aes(static_cast<FuzzCtx *>(ctx), key, iv);
}

void cb_periph_aes(void *ctx, const uint8_t key[16], const uint8_t iv[8])
{
    cb_aes(static_cast<FuzzCtx *>(ctx), key, iv);
}
#endif

void cb_start_enc(void *ctx, const uint8_t en_rand[16], const uint8_t kc_prime[16])
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    no_e0_here(f);
    uint8_t  acc = 0u;
    for (int i = 0; i < 16; i++) {
        acc ^= en_rand[i] ^ kc_prime[i];
    }
    f->sink ^= acc;
}

void cb_rand(void *ctx, uint8_t *out, size_t len)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    for (size_t i = 0u; i < len; i++) {
        out[i] = f->next_rand();
    }
}

void cb_remote_name(void *ctx, const char *name_utf8)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    if (name_utf8) {
        f->sink ^= static_cast<uint8_t>(std::strlen(name_utf8));
    }
}

void cb_link_key(void *ctx, const uint8_t peer_bdaddr[6], const uint8_t link_key[16])
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    f->sink ^= peer_bdaddr[0] ^ link_key[0];
}

void cb_setup_done(void *ctx, bool ok, uint8_t err)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    f->sink ^= static_cast<uint8_t>((ok ? 1u : 0u) ^ err);
}

void cb_peer_max_slots(void *ctx, uint8_t slots, uint8_t why, uint8_t err)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    f->sink ^= static_cast<uint8_t>(slots ^ why ^ err);
}

void cb_periph_enc(void *ctx, bool on, const uint8_t kc_prime[16])
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    f->sink ^= static_cast<uint8_t>(on ? 1u : 0u);
    if (on) {
        no_e0_here(f);
    }
    if (kc_prime) {
        f->sink ^= kc_prime[0] ^ kc_prime[15];
    }
}

void cb_rx_slots(void *ctx, uint8_t slots)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= slots;
}

void cb_slot_offset(void *ctx, uint8_t tid)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= tid;
}

void cb_request_switch(void *ctx, uint8_t tid)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= tid;
}

void cb_role_switch(void *ctx, uint32_t instant27, uint16_t slot_offset)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>(instant27 ^ slot_offset);
}

void cb_stop_enc(void *ctx)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= 0x5Au;
}

bool cb_sync_req(void *ctx, const btc_lmp_sync_t *p)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    if (p) {
        f->sink ^= static_cast<uint8_t>(p->handle ^ p->lt_addr ^ p->air_mode);
    }
    return f->take_sync_req;
}

bool cb_sync_add(void *ctx, const btc_lmp_sync_t *p)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    if (p) {
        f->sink ^= static_cast<uint8_t>(p->t_slots ^ p->d_slots ^ p->w_slots);
    }
    return f->take_sync_add;
}

void cb_sync_remove(void *ctx)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= 0x33u;
}

void cb_on_sync(void *ctx, uint8_t status, const btc_lmp_sync_t *p)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    f->sink ^= status;
    if (p) {
        f->sink ^= p->len;
    }
}

void cb_on_sync_removed(void *ctx, uint8_t reason)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= reason;
}

void cb_supervision(void *ctx, uint16_t slots)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>(slots ^ (slots >> 8));
}

void cb_pairing(void *ctx, uint8_t what, uint32_t number, bool ok)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>(what ^ number ^ (ok ? 0x80u : 0u));
}

/* The parameters go to the controller as they are: always ones that LMP_sniff_req may have. */
void cb_sniff(void *ctx, uint8_t what, uint8_t tid, const btc_lmp_sniff_t *p)
{
    if (p && (p->t < BTC_SNIFF_T_MIN || p->t > BTC_SNIFF_T_MAX || (p->t & 1u) != 0u || (p->d & 1u) != 0u ||
              p->d >= p->t || p->attempt == 0u)) {
        std::abort();
    }
    if (what > BTC_SNIFF_ACTIVE_WHEN_SENT || (what == BTC_SNIFF_ASK && !p)) {
        std::abort();
    }
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>(what ^ tid);
}

void cb_on_sniff(void *ctx, uint16_t t_slots)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>(t_slots);
}

btc_lmp_ops_t make_fuzz_ops(FuzzCtx *f)
{
    btc_lmp_ops_t ops         = {};
    ops.ctx                   = f;
    ops.send_lmp              = cb_send_lmp;
    ops.start_encryption      = cb_start_enc;
    ops.random_bytes          = cb_rand;
    ops.on_remote_name        = cb_remote_name;
    ops.on_link_key           = cb_link_key;
    ops.on_setup_done         = cb_setup_done;
    ops.on_peer_max_slots     = cb_peer_max_slots;
    ops.peripheral_encryption = cb_periph_enc;
    ops.on_rx_slots           = cb_rx_slots;
    ops.send_slot_offset      = cb_slot_offset;
    ops.request_switch        = cb_request_switch;
    ops.role_switch           = cb_role_switch;
    ops.stop_encryption       = cb_stop_enc;
    ops.sync_request          = cb_sync_req;
    ops.sync_add              = cb_sync_add;
    ops.sync_remove           = cb_sync_remove;
    ops.on_sync               = cb_on_sync;
    ops.on_sync_removed       = cb_on_sync_removed;
    ops.on_supervision_timeout = cb_supervision;
    ops.on_pairing            = cb_pairing;
    ops.sniff                 = cb_sniff;
    ops.on_sniff              = cb_on_sniff;
#if SOFTBR_WITH_SECURE_CONNECTIONS
    ops.start_encryption_aes      = cb_start_aes;
    ops.peripheral_encryption_aes = cb_periph_aes;
#endif
    return ops;
}

/* Temporary pair pump used only to drive a real, valid post-setup or active-sync starting state. */
struct PairWire {
    btc_lmp_t *node[2] = {};
    uint32_t   prng    = 0x0BADC0DEu;
    std::deque<std::pair<int, std::vector<uint8_t>>> q;
};

struct PairSide {
    PairWire *w;
    int       id;
};

void pair_send(void *ctx, const uint8_t *pdu, uint8_t len)
{
    PairSide *s = static_cast<PairSide *>(ctx);
    s->w->q.emplace_back(s->id, std::vector<uint8_t>(pdu, pdu + len));
}

void pair_start_enc(void *ctx, const uint8_t en_rand[16], const uint8_t kc_prime[16])
{
    (void)kc_prime;
    uint8_t p[17] = { static_cast<uint8_t>(17u << 1) };
    std::memcpy(&p[1], en_rand, 16u);
    pair_send(ctx, p, 17u);
}

void pair_rand(void *ctx, uint8_t *out, size_t len)
{
    PairWire *w = static_cast<PairSide *>(ctx)->w;
    for (size_t i = 0u; i < len; i++) {
        w->prng ^= w->prng << 13;
        w->prng ^= w->prng >> 17;
        w->prng ^= w->prng << 5;
        out[i] = static_cast<uint8_t>(w->prng & 0xFFu);
    }
}

void pair_periph_enc(void *ctx, bool on, const uint8_t kc_prime[16])
{
    (void)kc_prime;
    PairSide *s = static_cast<PairSide *>(ctx);
    btc_lmp_on_encryption_state(s->w->node[s->id], 0x00u, on);
}

#if SOFTBR_WITH_SECURE_CONNECTIONS
void pair_start_aes(void *ctx, const uint8_t en_rand[16], const uint8_t key[16], const uint8_t iv[8])
{
    (void)iv;
    pair_start_enc(ctx, en_rand, key);
}

void pair_periph_aes(void *ctx, const uint8_t key[16], const uint8_t iv[8])
{
    (void)iv;
    pair_periph_enc(ctx, true, key);
}
#endif

void pair_pump(PairWire &w)
{
    int guard = 0;
    while (!w.q.empty() && guard++ < 256) {
        auto item = std::move(w.q.front());
        w.q.pop_front();
        const int to = 1 - item.first;
        const std::vector<uint8_t> &b = item.second;
        if (b.size() >= 2u && (b[0] >> 1) == 3u && b[1] == 17u) {
            btc_lmp_on_encryption_state(w.node[to], 0x00u, true);
        }
        btc_lmp_on_pdu(w.node[to], b.data(), static_cast<uint8_t>(b.size()));
    }
}

void setup_connected_pair(btc_lmp_t *dut, FuzzCtx *fctx, bool dut_is_periph, bool open_sync, bool esco)
{
    btc_lmp_t peer = {};
    PairWire  w;
    PairSide  sides[2] = { { &w, 0 }, { &w, 1 } };
    w.node[0]          = dut;
    w.node[1]          = &peer;

    for (int k = 0; k < 2; k++) {
        btc_lmp_ops_t ops         = {};
        ops.ctx                   = &sides[k];
        ops.send_lmp              = pair_send;
        ops.start_encryption      = pair_start_enc;
        ops.random_bytes          = pair_rand;
        ops.peripheral_encryption = pair_periph_enc;
#if SOFTBR_WITH_SECURE_CONNECTIONS
        ops.start_encryption_aes      = pair_start_aes;
        ops.peripheral_encryption_aes = pair_periph_aes;
#endif
        btc_lmp_init(w.node[k], &ops, k == 0 ? kLocalAddr : kPeerAddr, k == 0 ? "Local" : "Peer", "0000");
        btc_lmp_set_secure(w.node[k], true);
        btc_lmp_set_link_key(w.node[k], kLinkKey);
        btc_lmp_set_role_switch(w.node[k], true, false);
        btc_lmp_set_voice(w.node[k], true);
    }
    btc_lmp_set_central_rx_slots(dut, 3u);

    if (dut_is_periph) {
        btc_lmp_start_peripheral(dut, kPeerAddr);
        btc_lmp_set_peripheral(&peer, false);
        btc_lmp_start(&peer, kLocalAddr, BTC_LMP_GOAL_CONNECT);
    } else {
        btc_lmp_start_peripheral(&peer, kLocalAddr);
        btc_lmp_set_peripheral(dut, false);
        btc_lmp_start(dut, kPeerAddr, BTC_LMP_GOAL_CONNECT);
    }
    pair_pump(w);

    if (open_sync) {
        (void)btc_lmp_sync_open(dut, esco, esco ? 3u : 2u);
        pair_pump(w);
    }

    dut->ops = make_fuzz_ops(fctx);
}

void init_state(btc_lmp_t *lmp, FuzzCtx *fctx, uint8_t mode)
{
    const btc_lmp_ops_t ops = make_fuzz_ops(fctx);
    switch (mode % 10u) {
    case 0u:
        btc_lmp_init(lmp, &ops, kLocalAddr, "SoftBR", "0000");
        btc_lmp_set_secure(lmp, true);
        btc_lmp_set_role_switch(lmp, true, false);
        btc_lmp_set_voice(lmp, true);
        btc_lmp_start(lmp, kPeerAddr, BTC_LMP_GOAL_CONNECT);
        break;
    case 1u:
        btc_lmp_init(lmp, &ops, kLocalAddr, "SoftBR", "0000");
        btc_lmp_set_secure(lmp, true);
        btc_lmp_set_link_key(lmp, kLinkKey);
        btc_lmp_set_role_switch(lmp, true, false);
        btc_lmp_set_voice(lmp, true);
        btc_lmp_start(lmp, kPeerAddr, BTC_LMP_GOAL_CONNECT);
        break;
    case 2u:
        btc_lmp_init(lmp, &ops, kLocalAddr, "SoftBR", "0000");
        btc_lmp_set_secure(lmp, true);
        btc_lmp_start(lmp, kPeerAddr, BTC_LMP_GOAL_NAME_ONLY);
        break;
    case 3u:
        btc_lmp_init(lmp, &ops, kLocalAddr, "SoftBR", "0000");
        btc_lmp_set_secure(lmp, true);
        btc_lmp_set_role_switch(lmp, true, true);
        btc_lmp_set_voice(lmp, true);
        btc_lmp_start_peripheral(lmp, kPeerAddr);
        break;
    case 4u:
        btc_lmp_init(lmp, &ops, kLocalAddr, "SoftBR", "0000");
        btc_lmp_set_secure(lmp, true);
        btc_lmp_set_link_key(lmp, kLinkKey);
        btc_lmp_set_peripheral_rx_slots(lmp, 1u);
        btc_lmp_set_role_switch(lmp, true, false);
        btc_lmp_set_voice(lmp, true);
        btc_lmp_start_peripheral(lmp, kPeerAddr);
        break;
    case 5u: {
        /* Central ready for SSP responder PDUs (after features + host connection accepted). */
        btc_lmp_init(lmp, &ops, kLocalAddr, "SoftBR", "0000");
        btc_lmp_set_secure(lmp, true);
        btc_lmp_set_role_switch(lmp, true, false);
        btc_lmp_set_voice(lmp, true);
        btc_lmp_start(lmp, kPeerAddr, BTC_LMP_GOAL_CONNECT);
        static const uint8_t kVer[]  = { static_cast<uint8_t>(38u << 1), 0x09u, 0xE5u, 0x02u, 0x50u, 0x01u };
        static const uint8_t kFeat[] = { static_cast<uint8_t>(40u << 1), 0x2Du, 0x28u, 0x09u, 0xC0u, 0x08u, 0x1Cu, 0x18u, 0x80u };
        static const uint8_t kExt[]  = { static_cast<uint8_t>(127u << 1), 4u, 1u, 1u, 0x01u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
        static const uint8_t kAcc[]  = { static_cast<uint8_t>(3u << 1), 51u };
        btc_lmp_on_pdu(lmp, kVer, sizeof(kVer));
        btc_lmp_on_pdu(lmp, kFeat, sizeof(kFeat));
        btc_lmp_on_pdu(lmp, kExt, sizeof(kExt));
        btc_lmp_on_pdu(lmp, kAcc, sizeof(kAcc));
        break;
    }
    case 6u:
        setup_connected_pair(lmp, fctx, false, false, false);
        break;
    case 7u:
        setup_connected_pair(lmp, fctx, true, false, false);
        break;
    case 8u:
        setup_connected_pair(lmp, fctx, false, true, true);
        break;
    default:
        setup_connected_pair(lmp, fctx, true, true, false);
        break;
    }
}

} /* namespace */

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!data || size < 1u) {
        return 0;
    }

    Reader    r{ data, size, 0u };
    const uint8_t mode = r.u8();

    FuzzCtx   fctx;
    fctx.prng ^= static_cast<uint32_t>(mode) * 0x01010101u;
    btc_lmp_t lmp = {};
    init_state(&lmp, &fctx, mode);
    fctx.lmp = &lmp;
    btc_lmp_set_sniff(&lmp, true, 0u, 800u); /* after the setup's features: nothing asks for it before a step below does */

    for (size_t step = 0u; step < kMaxSteps && r.has(1u); step++) {
        const uint8_t op = static_cast<uint8_t>(r.u8() & 0x0Fu);
        if (op <= 7u) {
            if (!r.has(1u)) {
                break;
            }
            size_t len = static_cast<size_t>(r.u8() % (kMaxLmpLen + 1u));
            if (len > r.rem()) {
                len = r.rem();
            }
            ExactBuf buf(r.p + r.pos, len);
            r.pos += len;
            if (!buf.ok) {
                return 0;
            }
            btc_lmp_on_pdu(&lmp, buf.data(), static_cast<uint8_t>(len));
            continue;
        }

        switch (op) {
        case 8u:
            btc_lmp_on_tick(&lmp);
            break;
        case 9u: {
            const uint8_t st = r.u8();
            const uint8_t on = r.u8();
            btc_lmp_on_encryption_state(&lmp, st, (on & 1u) != 0u);
            break;
        }
        case 10u: {
            const uint8_t st      = r.u8();
            const uint8_t central = r.u8();
            btc_lmp_on_role_change(&lmp, st, (central & 1u) != 0u);
            break;
        }
        case 11u:
            (void)btc_lmp_request_switch(&lmp);
            break;
        case 12u: {
            const uint8_t types = static_cast<uint8_t>(r.u8() & 0x03u);
            const uint8_t air   = r.u8();
            (void)btc_lmp_sync_open2(&lmp, types, air);
            break;
        }
        case 13u:
            (void)btc_lmp_sync_close(&lmp, r.u8());
            break;
        case 14u:
            btc_lmp_sync_add_failed(&lmp, r.u8());
            break;
        default: {
            const uint8_t sub = static_cast<uint8_t>(r.u8() & 0x0Fu);
            const uint8_t arg = r.u8();
            switch (sub) {
            case 8u:
                btc_lmp_set_sniff(&lmp, (arg & 1u) == 0u, static_cast<uint16_t>((arg >> 1) & 7u),
                                  static_cast<uint16_t>(arg * 8u));
                lmp.peer_sniff = lmp.peer_sniff || (arg & 0x40u) != 0u;
                break;
            case 9u:
                btc_lmp_sniff_work(&lmp, (arg & 1u) != 0u, (arg >> 1) & 7u, (arg >> 4) & 3u);
                fctx.sink ^= static_cast<uint8_t>(btc_lmp_sniff_slots(&lmp));
                break;
            case 10u:
                (void)btc_lmp_sniff_leave(&lmp);
                break;
            case 11u:
                btc_lmp_link_ended(&lmp);
                break;
            case 12u:
                btc_lmp_on_mic_failed(&lmp, static_cast<uint8_t>(arg & 7u));
                btc_lmp_set_secure_rx_slots(&lmp, static_cast<uint8_t>((arg >> 3) & 3u), static_cast<uint8_t>((arg >> 5) & 3u));
                break;
            case 0u:
                fctx.take_sync_req = (arg & 1u) != 0u;
                fctx.take_sync_add = (arg & 2u) != 0u;
                break;
            case 1u:
                btc_lmp_set_peripheral_rx_slots(&lmp, (arg & 1u) ? 3u : 1u);
                btc_lmp_set_central_rx_slots(&lmp, (arg & 2u) ? 3u : 1u);
                break;
            case 2u:
                btc_lmp_set_role_switch(&lmp, (arg & 1u) != 0u, (arg & 2u) != 0u);
                break;
            case 3u:
                btc_lmp_set_voice(&lmp, (arg & 1u) != 0u);
                btc_lmp_set_confirm(&lmp, static_cast<uint8_t>(arg >> 6));
                if (arg & 2u) {
                    (void)btc_lmp_confirm(&lmp, (arg & 4u) != 0u);
                }
                break;
            case 4u: {
                btc_lmp_rec_t rec[BTC_LMP_TRACE];
                const uint8_t n = btc_lmp_trace_read(&lmp, rec, static_cast<uint8_t>(arg % (BTC_LMP_TRACE + 1u)));
                if (n > 0u) {
                    fctx.sink ^= rec[n - 1u].d[0];
                }
                break;
            }
            case 5u:
                if (arg & 1u) {
                    btc_lmp_set_link_key(&lmp, kLinkKey);
                    btc_lmp_set_key_secure(&lmp, (arg & 2u) != 0u);
                } else {
                    btc_lmp_clear_link_key(&lmp);
                }
                break;
            case 6u:
                if (arg & 1u) {
                    btc_lmp_start_peripheral(&lmp, kPeerAddr);
                } else {
                    btc_lmp_set_peripheral(&lmp, false);
                    btc_lmp_start(&lmp, kPeerAddr, (arg & 2u) ? BTC_LMP_GOAL_NAME_ONLY : BTC_LMP_GOAL_CONNECT);
                }
                break;
            default:
                (void)btc_lmp_sync_open(&lmp, (arg & 1u) != 0u, (arg & 2u) ? 3u : 2u);
                break;
            }
            break;
        }
        }
    }
    return 0;
}
