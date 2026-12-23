/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for AVRCP (btc_avrcp.cpp): the sink's controller and volume target, and the source's player target
 * and volume controller, with a player whose fields the input fills.
 *
 * Caller contract (from btc_l2cap_avdtp.cpp and btc_host.cpp):
 *  - btc_avrcp_opened(u), btc_avrcp_on_pdu(u, p, len), btc_avrcp_tick(u) and btc_avrcp_volume_changed(u) are called
 *    while an L2CAP AVCTP channel (PSM 0x0017) is BTC_CHAN_OPEN.
 *  - btc_player_t: texts terminated, status and mode values as btc_player.cpp lets them be set, or anything.
 *  - p is non-NULL; len is the L2CAP payload length, at most BTC_L2CAP_LOCAL_MTU (668 bytes, from btc_host.cpp
 *    kRxItemMax).
 *  - Each peer PDU is copied into an exact-sized heap buffer before passing to btc_avrcp_on_pdu() so ASan
 *    catches any out-of-bounds read.
 *  - No mutable static state exists in btc_avrcp.cpp or btc_l2cap_avdtp.cpp.
 */
#include "btc_avrcp.h"
#include "btc_l2cap_avdtp.h"

#include <stddef.h>
#include <stdint.h>
#include <cstdlib>
#include <cstring>

namespace {

constexpr uint16_t kMaxAvctpLen = static_cast<uint16_t>(BTC_L2CAP_LOCAL_MTU); /* 668 B */
constexpr size_t   kMaxSteps    = 256u;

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

    uint16_t u16_le()
    {
        const uint8_t lo = u8();
        const uint8_t hi = u8();
        return static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8));
    }

    size_t rem() const { return pos < n ? (n - pos) : 0u; }
};

struct FuzzCtx {
    bool             send_fail = false;
    uint8_t          last_ident = 0u;
    int              taken      = 0; /* player_take without its player_give */
    btc_player_t     player     = {};
    volatile uint8_t sink      = 0u;
};

void touch(FuzzCtx *f, const uint8_t *p, uint16_t len)
{
    uint8_t acc = 0u;
    for (uint16_t i = 0u; i < len; i++) {
        acc ^= p[i];
    }
    f->sink ^= acc;
}

bool cb_send_l2cap(void *ctx, const uint8_t *sdu, uint16_t len)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    touch(f, sdu, len);
    if (len >= 6u && sdu[2] == 0x01u && sdu[3] == 0x00u && sdu[4] == 0x04u) {
        f->last_ident = sdu[5];
    }
    return !f->send_fail;
}

void cb_avrcp_event(void *ctx, const btc_avrcp_event_t *ev)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    if (!ev) {
        return;
    }
    f->sink ^= static_cast<uint8_t>(ev->id ^ ev->attr ^ ev->value ^ ev->charset);
    if (ev->text && ev->len > 0u) {
        touch(f, ev->text, ev->len);
    }
}

void cb_peer_vol(void *ctx, uint8_t vol)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= vol;
}

void cb_media_cmd(void *ctx, bt_classic_media_cmd_t cmd)
{
    static_cast<FuzzCtx *>(ctx)->sink ^= static_cast<uint8_t>(cmd);
}

const btc_player_t *cb_player_take(void *ctx)
{
    FuzzCtx *f = static_cast<FuzzCtx *>(ctx);
    if (f->taken++ != 0) {
        std::abort(); /* a mutex in the firmware */
    }
    return &f->player;
}

void cb_player_give(void *ctx)
{
    if (--static_cast<FuzzCtx *>(ctx)->taken != 0) {
        std::abort();
    }
}

/* Another player: numbers, modes and texts of any length that fits. */
void change_player(btc_player_t *p, Reader *r)
{
    static const uint8_t kStatus[8] = { 0u, 1u, 2u, 3u, 4u, BTC_PLAYER_AUTO, 0xFFu, 7u };
    const uint8_t what = r->u8();
    p->status  = kStatus[what & 7u];
    p->battery = (what & 8u) ? static_cast<uint8_t>(r->u8() % 5u) : 0xFFu;
    for (uint32_t i = 0u; i < BTC_PLAYER_MODES; i++) {
        p->allowed[i] = r->u8();
        p->mode[i]    = r->u8();
    }
    p->track_serial = static_cast<uint8_t>(p->track_serial + ((what >> 4) & 1u));
    p->jump_serial  = static_cast<uint8_t>(p->jump_serial + ((what >> 5) & 1u));
    p->has_track    = (what & 0x40u) != 0u;
    p->position_ms  = (what & 0x80u) ? 0xFFFFFFFFu : static_cast<uint32_t>(r->u16_le()) * 1000u;
    p->track        = r->u16_le() * 65537u;
    p->tracks       = r->u8();
    p->duration_ms  = r->u16_le() * 65537u;
    char *const  text[4] = { p->title, p->artist, p->album, p->genre };
    const size_t cap[4]  = { sizeof(p->title), sizeof(p->artist), sizeof(p->album), sizeof(p->genre) };
    for (uint32_t i = 0u; i < 4u; i++) {
        const size_t n = r->u8() % cap[i];
        std::memset(text[i], 'a' + static_cast<int>(i), n);
        text[i][n] = '\0';
    }
}

void open_avctp_channel(btc_upper_t *u, FuzzCtx *fctx)
{
    /* Open an incoming L2CAP AVCTP channel via the real L2CAP signalling frames. */
    static const uint8_t kConnReq[] = { 0x08u, 0x00u, 0x01u, 0x00u, 0x02u, 0x11u, 0x04u, 0x00u, 0x17u, 0x00u, 0x72u, 0x00u };
    btc_upper_on_l2cap_pdu(u, kConnReq, sizeof(kConnReq));
    const uint8_t conf_req[] = { 0x0Cu, 0x00u, 0x01u, 0x00u, 0x04u, 0x12u, 0x08u, 0x00u,
                                 0x40u, 0x00u, 0x00u, 0x00u, 0x01u, 0x02u, 0xA0u, 0x02u };
    btc_upper_on_l2cap_pdu(u, conf_req, sizeof(conf_req));
    const uint8_t conf_rsp[] = { 0x0Au, 0x00u, 0x01u, 0x00u, 0x05u, fctx->last_ident, 0x06u, 0x00u,
                                 0x40u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    btc_upper_on_l2cap_pdu(u, conf_rsp, sizeof(conf_rsp));
}

void init_state(btc_upper_t *u, FuzzCtx *fctx, uint8_t mode)
{
    btc_upper_ops_t ops = {};
    ops.ctx             = fctx;
    ops.send_l2cap_pdu  = cb_send_l2cap;
    ops.on_avrcp_event  = cb_avrcp_event;
    ops.on_peer_volume  = cb_peer_vol;
    ops.on_media_cmd    = cb_media_cmd;
    ops.player_take     = cb_player_take;
    ops.player_give     = cb_player_give;

    btc_upper_init(u, &ops, 53u, true);
    btc_upper_set_role(u, (mode & 4u) ? BTC_UPPER_SOURCE : BTC_UPPER_SINK);
    open_avctp_channel(u, fctx);

    const uint8_t m = static_cast<uint8_t>(mode % 4u);
    if (m >= 1u) {
        /* Target responds to GetCapabilities(EVENTS) -> controller registers for status, track, position. */
        static const uint8_t kCapsRsp[] = {
            0x02u, 0x11u, 0x0Eu, 0x0Cu, 0x48u, 0x00u, 0x00u, 0x19u, 0x58u,
            0x10u, 0x00u, 0x00u, 0x06u, 0x03u, 0x04u, 0x01u, 0x02u, 0x05u, 0x0Du,
        };
        btc_avrcp_on_pdu(u, kCapsRsp, sizeof(kCapsRsp));
    }
    if (m >= 2u) {
        /* Peer controller registers for EVENT_VOLUME_CHANGED on our volume target. */
        static const uint8_t kVolReg[] = {
            0x60u, 0x11u, 0x0Eu, 0x03u, 0x48u, 0x00u, 0x00u, 0x19u, 0x58u,
            0x31u, 0x00u, 0x00u, 0x05u, 0x0Du, 0x00u, 0x00u, 0x00u, 0x00u,
        };
        btc_avrcp_on_pdu(u, kVolReg, sizeof(kVolReg));
    }
    if (m == 3u) {
        fctx->send_fail = true;
    }
}

} /* namespace */

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!data || size < 1u) {
        return 0;
    }

    Reader        r{ data, size, 0u };
    const uint8_t mode = r.u8();

    btc_upper_t u = {};
    FuzzCtx     fctx;
    init_state(&u, &fctx, mode);

    for (size_t step = 0u; step < kMaxSteps && r.has(1u); step++) {
        const uint8_t op = static_cast<uint8_t>(r.u8() & 0x0Fu);
        if (op <= 9u) {
            if (!r.has(2u)) {
                break;
            }
            size_t len = static_cast<size_t>(r.u16_le() % (kMaxAvctpLen + 1u));
            if (len > r.rem()) {
                len = r.rem();
            }
            ExactBuf buf(r.p + r.pos, len);
            r.pos += len;
            if (!buf.ok) {
                return 0;
            }
            btc_avrcp_on_pdu(&u, buf.data(), static_cast<uint16_t>(len));
            continue;
        }

        switch (op) {
        case 10u:
            btc_avrcp_opened(&u);
            break;
        case 11u:
            btc_upper_set_volume(&u, r.u8());
            break;
        case 12u:
            (void)btc_upper_avrcp_key(&u, static_cast<bt_classic_media_cmd_t>(r.u8()));
            break;
        case 13u:
            (void)btc_upper_avrcp_get_track(&u);
            break;
        case 14u:
            fctx.send_fail = !fctx.send_fail;
            break;
        default:
            switch (r.u8() & 7u) {
            case 0u:
                btc_avrcp_volume_changed(&u);
                break;
            case 1u:
                change_player(&fctx.player, &r);
                btc_upper_player_changed(&u);
                break;
            case 2u:
                (void)btc_upper_avrcp_set_mode(&u, r.u8(), r.u8());
                break;
            case 3u:
                (void)btc_upper_avrcp_battery(&u, r.u8());
                break;
            case 4u:
                u.avdtp_streaming = !u.avdtp_streaming;
                break;
            default:
                btc_upper_on_tick(&u);
                break;
            }
            break;
        }
    }
    return 0;
}
