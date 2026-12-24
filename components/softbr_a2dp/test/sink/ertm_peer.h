/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The scripted peer's side of a channel in L2CAP's enhanced retransmission mode, for the tests of browsing and cover art.
 */
#pragma once

#include <algorithm>
#include "sink_harness.h"

static const uint16_t kCtrl = 0x0072, kTheirs = 0x0074;

inline Bytes be16(uint32_t v) { return { (uint8_t)(v >> 8), (uint8_t)v }; }
inline Bytes be32(uint32_t v) { return { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; }
inline Bytes operator+(Bytes a, const Bytes &b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}
inline Bytes str(const std::string &s) { return Bytes(s.begin(), s.end()); }

/* ---- the scripted peer's end of the channel: enhanced retransmission mode without anything going wrong ---- */

struct Line {
    uint16_t cid = 0; /* the host's */
    uint8_t  tx = 0, rx = 0;
    uint16_t mps = 662;
    bool     bad = false;

    Bytes frame(uint16_t control, const Bytes &p) const
    {
        const uint16_t c = (uint16_t)(control | (rx << 8));
        Bytes b = Bytes{ (uint8_t)c, (uint8_t)(c >> 8) } + p;
        const Bytes whole = Bytes{ (uint8_t)(b.size() + 2), (uint8_t)((b.size() + 2) >> 8), (uint8_t)cid,
                                   (uint8_t)(cid >> 8) } + b;
        const uint16_t crc = btc_ertm_crc(0, whole.data(), (uint16_t)whole.size());
        return b + Bytes{ (uint8_t)crc, (uint8_t)(crc >> 8) };
    }
    void send(Host &h, const Bytes &sdu)
    {
        size_t at = 0;
        do {
            const bool   first = at == 0, cut = sdu.size() > mps;
            const size_t n     = std::min(sdu.size() - at, (size_t)(first && cut ? mps - 2u : mps));
            const uint16_t sar = !cut ? 0u : first ? 1u : at + n == sdu.size() ? 2u : 3u;
            Bytes p = first && cut ? Bytes{ (uint8_t)sdu.size(), (uint8_t)(sdu.size() >> 8) } : Bytes();
            p.insert(p.end(), sdu.begin() + (long)at, sdu.begin() + (long)(at + n));
            to_host(h, cid, frame((uint16_t)((sar << 14) | (tx << 1)), p));
            tx = (uint8_t)((tx + 1) & 63);
            at += n;
        } while (at < sdu.size());
    }
    /* What has come, acknowledged. */
    std::vector<Bytes> sdus(Host &h)
    {
        std::vector<Bytes> out;
        Bytes  part;
        size_t want = 0;
        bool   any  = false;
        uint8_t acked = tx;
        for (const Bytes &f : take(kTheirs)) {
            const Bytes head = { (uint8_t)f.size(), (uint8_t)(f.size() >> 8), (uint8_t)kTheirs, (uint8_t)(kTheirs >> 8) };
            const Bytes all  = head + Bytes(f.begin(), f.end() - 2);
            bad |= f.size() < 4 || btc_ertm_crc(0, all.data(), (uint16_t)all.size()) != rd_le(f, f.size() - 2);
            const uint16_t c = rd_le(f, 0);
            acked = (uint8_t)((c >> 8) & 63);
            if (c & 1) continue;
            bad |= ((c >> 1) & 63) != rx;
            rx  = (uint8_t)((rx + 1) & 63);
            any = true;
            const uint16_t sar  = c >> 14;
            const size_t   from = sar == 1 ? 4 : 2;
            if (sar == 0 || sar == 1) part.clear();
            if (sar == 1) want = rd_le(f, 2);
            part.insert(part.end(), f.begin() + (long)from, f.end() - 2);
            if (sar == 0 || sar == 2) {
                bad |= sar == 2 && part.size() != want;
                out.push_back(part);
            }
        }
        bad |= acked != tx;
        if (any) to_host(h, cid, frame(0x0001, {}));
        bad |= !take(kTheirs).empty();
        return out;
    }
};

inline Bytes rfc(uint8_t mode, uint8_t window, uint8_t tries, uint16_t rtx, uint16_t mon, uint16_t mps)
{
    return { 0x04, 0x09, mode, window, tries, (uint8_t)rtx, (uint8_t)(rtx >> 8), (uint8_t)mon, (uint8_t)(mon >> 8),
             (uint8_t)mps, (uint8_t)(mps >> 8) };
}
inline Bytes sig(uint8_t code, uint8_t ident, const Bytes &d)
{
    return Bytes{ code, ident, (uint8_t)d.size(), (uint8_t)(d.size() >> 8) } + d;
}
inline Bytes le16(uint16_t v) { return { (uint8_t)v, (uint8_t)(v >> 8) }; }

inline Bytes mtu(uint16_t v) { return Bytes{ 0x01, 0x02 } + le16(v); }


inline Bytes features_of(Host &h)
{
    to_host(h, 1, sig(0x0A, 0x61, le16(2)));
    const std::vector<Bytes> r = take(1);
    return r.size() == 1 ? r[0] : Bytes();
}
inline bool holds(const Bytes &b, const Bytes &what)
{
    return std::search(b.begin(), b.end(), what.begin(), what.end()) != b.end();
}
