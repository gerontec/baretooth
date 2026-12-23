/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The source against a scripted speaker, every frame it sends printed: its own setup, streaming, AVRCP, ticks (flow 1),
 * and a speaker that configures it without answering its DISCOVER (flow 2). Uses upstream's API only, so it builds
 * against upstream's btc_l2cap_avdtp.cpp too: source_upstream_frames.txt is what that one printed (the initial
 * release, before the sink role), and run.sh compares the present code's output with it.
 *
 * Not compared, as the present code does more than upstream's: its question which events the speaker notifies (left
 * out, and not counted in the labels of the commands after it), its answers to GetCapabilities and
 * GetElementAttributes, and to a short command for another profile (test_avrcp.cpp has them).
 */
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>
#include "btc_l2cap_avdtp.h"

using Bytes = std::vector<uint8_t>;
static std::deque<Bytes> q;
static btc_upper_t src;
static int step;

static int left_out;
static bool snd(void *, const uint8_t *p, uint16_t n)
{
    const bool avctp = n >= 5 && p[2] == 0x64 && p[3] == 0, vendor = avctp && n >= 14 && p[9] == 0x00;
    const bool ours  = avctp && (p[4] & 2) == 0;
    if (vendor && (p[13] == 0x10 || p[13] == 0x20)) {
        left_out += ours ? 1 : 0;
        q.emplace_back(p, p + n);
        return true;
    }
    if (avctp && n == 7 && (p[4] & 3) == 3) {
        return true;
    }
    std::printf("%3d S", step);
    for (uint16_t i = 0; i < n; i++) std::printf(" %02x", i == 4 && ours ? p[i] - 0x10 * left_out : p[i]);
    std::printf("\n");
    q.emplace_back(p, p + n);
    return true;
}
static void cb_ready(void *, const sbc_params_t *p, uint16_t m)
{
    std::printf("    ready %d %d %d %d mtu %u\n", p->freq, p->mode, p->blocks, p->bitpool, m);
}
static void cb_stream(void *, bool s) { std::printf("    stream %d\n", s); }
static void cb_avrcp(void *, bool s) { std::printf("    avrcp %d\n", s); }
static void cb_cmd(void *, bt_classic_media_cmd_t c) { std::printf("    cmd %d\n", c); }
static void cb_vol(void *, uint8_t v) { std::printf("    vol %d\n", v); }

static void to_src(uint16_t cid, const Bytes &pay)
{
    Bytes f = { (uint8_t)pay.size(), (uint8_t)(pay.size() >> 8), (uint8_t)cid, (uint8_t)(cid >> 8) };
    f.insert(f.end(), pay.begin(), pay.end());
    step++;
    btc_upper_on_l2cap_pdu(&src, f.data(), (uint16_t)f.size());
}

/* The speaker: channels 0x60 SDP, 0x62 AVDTP signalling, 0x63 media, 0x64 AVCTP. answer_avdtp: whether it answers the
 * source's AVDTP commands. */
static bool answer_avdtp = true;
static uint16_t cid_of[0x70];
static void speaker(const Bytes &f)
{
    const uint16_t cid = (uint16_t)(f[2] | (f[3] << 8));
    const uint8_t *p = &f[4];
    if (cid == 1) {
        if (p[0] == 0x02) {
            const uint16_t psm = (uint16_t)(p[4] | (p[5] << 8)), scid = (uint16_t)(p[6] | (p[7] << 8));
            uint16_t d = psm == 1 ? 0x60 : psm == 0x17 ? 0x64 : (cid_of[0x62] ? 0x63 : 0x62);
            cid_of[d] = scid;
            to_src(1, { 0x03, p[1], 8, 0, (uint8_t)d, 0, (uint8_t)scid, (uint8_t)(scid >> 8), 0, 0, 0, 0 });
            to_src(1, { 0x04, 0x21, 8, 0, (uint8_t)scid, (uint8_t)(scid >> 8), 0, 0, 0x01, 0x02, 0xA0, 0x02 });
        } else if (p[0] == 0x04) {
            const uint16_t d = (uint16_t)(p[4] | (p[5] << 8));
            to_src(1, { 0x05, p[1], 6, 0, (uint8_t)cid_of[d], (uint8_t)(cid_of[d] >> 8), 0, 0, 0, 0 });
        } else if (p[0] == 0x06) {
            to_src(1, { 0x07, p[1], 4, 0, p[4], p[5], p[6], p[7] });
        }
    } else if (cid == 0x60) {
        to_src(cid_of[0x60], { 0x07, p[1], p[2], 0x00, 0x04, 0x00, 0x01, 0x00, 0x00 });
    } else if (cid == 0x62 && answer_avdtp && (p[0] & 3) == 0) {
        const uint8_t l = (uint8_t)(p[0] & 0xF0), s = (uint8_t)(p[1] & 0x3F);
        if (s == 0x01) to_src(cid_of[0x62], { (uint8_t)(l | 2), 0x01, 0x08, 0x08, 0x0C, 0x08 });
        else if (s == 0x02 || s == 0x0C)
            to_src(cid_of[0x62], { (uint8_t)(l | 2), s, 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0xFF, 0xFF, 0x02, 0x35,
                                   0x08, 0x00 });
        else to_src(cid_of[0x62], { (uint8_t)(l | 2), s });
    }
}

static void pump()
{
    while (!q.empty()) {
        Bytes f = q.front();
        q.pop_front();
        speaker(f);
    }
}

static uint16_t our(btc_chan_role_t r)
{
    for (auto &c : src.chans) if (c.state == BTC_CHAN_OPEN && c.role == r) return c.local_cid;
    return 0;
}

int main()
{
    btc_upper_ops_t ops = {};
    ops.send_l2cap_pdu = snd;
    ops.on_avdtp_ready = cb_ready;
    ops.on_stream_state = cb_stream;
    ops.on_avrcp_state = cb_avrcp;
    ops.on_media_cmd = cb_cmd;
    ops.on_peer_volume = cb_vol;

    std::printf("== flow 1: the source sets up a stream with a speaker\n");
    btc_upper_init(&src, &ops, 35, true);
    btc_upper_start_initiator(&src);
    pump();
    btc_upper_request_start(&src);
    pump();
    uint8_t sbc[83 * 3] = {};
    btc_upper_send_media_packet(&src, sbc, sizeof(sbc), 3, 128);
    pump();
    btc_upper_set_volume(&src, 128);
    pump();
    const uint16_t av = our(BTC_CHAN_ROLE_AVCTP), sig = our(BTC_CHAN_ROLE_AVDTP_SIG);
    to_src(av, { 0x10, 0x11, 0x0E, 0x00, 0x48, 0x7C, 0x4B, 0x00 });
    to_src(av, { 0x20, 0x11, 0x0E, 0x03, 0x48, 0x00, 0x00, 0x19, 0x58, 0x31, 0x00, 0x00, 0x05, 0x0D, 0, 0, 0, 0 });
    to_src(av, { 0x30, 0x11, 0x0E, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x01, 0x03 });
    to_src(av, { 0x40, 0x11, 0x0E, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x20, 0x00, 0x00, 0x01, 0x00 });
    to_src(av, { 0x50, 0x11, 0x0E, 0x00, 0x48, 0x00, 0x00, 0x19, 0x58, 0x50, 0x00, 0x00, 0x01, 0x33 });
    to_src(av, { 0x60, 0x11, 0x0F, 0x01 });
    btc_upper_set_volume(&src, 64);
    pump();
    to_src(av, { 0x72, 0x11, 0x0E, 0x09, 0x48, 0x00, 0x00, 0x19, 0x58, 0x50, 0x00, 0x00, 0x01, 0x20 });
    std::printf("    peer sets volume %d\n", btc_upper_peer_sets_volume(&src));
    to_src(sig, { 0x80, 0x0D, 0x04, 0x05, 0xDC }); /* the speaker's delay report */
    btc_upper_request_suspend(&src);
    pump();
    for (int i = 0; i < 12; i++) { btc_upper_on_tick(&src); pump(); }
    btc_upper_request_start(&src);
    pump();

    std::printf("== flow 2: the speaker configures the source itself\n");
    left_out = 0;
    q.clear();
    std::memset(cid_of, 0, sizeof(cid_of));
    answer_avdtp = false;
    btc_upper_reset(&src);
    btc_upper_start_initiator(&src);
    pump();
    const uint16_t s2 = our(BTC_CHAN_ROLE_AVDTP_SIG);
    to_src(s2, { 0x00, 0x01 });
    to_src(s2, { 0x10, 0x02, 0x04 });
    to_src(s2, { 0x20, 0x0C, 0x04 });
    to_src(s2, { 0x30, 0x03, 0x04, 0x08, 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0x11, 0x15, 0x02, 0x35 });
    to_src(s2, { 0x40, 0x06, 0x04 });
    pump();
    to_src(1, { 0x02, 0x55, 4, 0, 0x19, 0x00, 0x63, 0x00 });
    cid_of[0x63] = 0x63;
    pump();
    for (auto &c : src.chans) if (c.role == BTC_CHAN_ROLE_AVDTP_MEDIA) {
        to_src(1, { 0x04, 0x56, 8, 0, (uint8_t)c.local_cid, 0, 0, 0, 0x01, 0x02, 0xA0, 0x02 });
        to_src(1, { 0x05, 0x01, 6, 0, (uint8_t)c.local_cid, 0, 0, 0, 0, 0 });
    }
    pump();
    to_src(s2, { 0x50, 0x07, 0x04 });
    to_src(s2, { 0x60, 0x0D, 0x04, 0x01, 0x00 });
    to_src(s2, { 0x70, 0x09, 0x04 });
    btc_upper_request_start(&src);
    pump();
    to_src(s2, { 0x80, 0x07, 0x04 });
    to_src(s2, { 0x90, 0x08, 0x04 });
    pump();
    std::printf("    can send %d\n", btc_upper_can_send_media(&src));
    return 0;
}
