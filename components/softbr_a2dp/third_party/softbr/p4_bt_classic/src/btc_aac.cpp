/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * AAC pass-through: the A2DP codec element, LATM and the media packets (btc_aac.h).
 */
#include "btc_aac.h"

#include <string.h>

#if SOFTBR_WITH_AAC

namespace {

/* ISO/IEC 14496-3 Table 1.18, samplingFrequencyIndex 0..12. */
const uint32_t kAacRates[13] = { 96000u, 88200u, 64000u, 48000u, 44100u, 32000u, 24000u,
                                 22050u, 16000u, 12000u, 11025u, 8000u, 7350u };

/* A2DP 1.4.1 Table 4.16: the sampling frequency field from its top bit (octet 1 bit 7) down. */
const uint32_t kIeRates[12] = { 8000u, 11025u, 12000u, 16000u, 22050u, 24000u,
                                32000u, 44100u, 48000u, 64000u, 88200u, 96000u };

int rate_index(uint32_t sample_rate)
{
    for (int i = 0; i < 13; i++) {
        if (kAacRates[i] == sample_rate) {
            return i;
        }
    }
    return -1;
}

/* Bits into a buffer, most significant first. */
struct BitWriter {
    uint8_t *out;
    uint8_t  cap;
    uint8_t  bits;
};

void put_bits(BitWriter *w, uint32_t value, uint8_t n)
{
    while (n > 0u) {
        n--;
        const uint8_t byte = (uint8_t)(w->bits >> 3);
        if (byte >= w->cap) {
            return;
        }
        const uint8_t bit = (uint8_t)(7u - (w->bits & 7u));
        if ((value >> n) & 1u) {
            w->out[byte] = (uint8_t)(w->out[byte] | (1u << bit));
        }
        w->bits++;
    }
}

/* LatmGetValue() of a value below 256: bytesForValue 0, then the byte. */
void put_latm_value(BitWriter *w, uint8_t value)
{
    put_bits(w, 0u, 2u);
    put_bits(w, value, 8u);
}

uint16_t length_bytes(uint16_t unit_len)
{
    return (uint16_t)(unit_len / 255u + 1u);
}

} /* namespace */

extern "C" uint16_t btc_aac_rate_bits(uint32_t sample_rate)
{
    for (int i = 0; i < 12; i++) {
        if (kIeRates[i] == sample_rate) {
            return (uint16_t)(1u << (11 - i));
        }
    }
    return 0u;
}

extern "C" uint16_t btc_aac_ie_rates(const uint8_t ie[BTC_AAC_IE_LEN])
{
    return (uint16_t)(((uint16_t)ie[1] << 4) | (ie[2] >> 4));
}

extern "C" uint32_t btc_aac_ie_bitrate(const uint8_t ie[BTC_AAC_IE_LEN])
{
    return ((uint32_t)(ie[3] & 0x7Fu) << 16) | ((uint32_t)ie[4] << 8) | ie[5];
}

extern "C" uint32_t btc_aac_ie_rate(const uint8_t ie[BTC_AAC_IE_LEN])
{
    const uint16_t bits = btc_aac_ie_rates(ie);
    for (int i = 0; i < 12; i++) {
        if (bits == (uint16_t)(1u << (11 - i))) {
            return kIeRates[i];
        }
    }
    return 0u;
}

extern "C" uint8_t btc_aac_ie_channels(const uint8_t ie[BTC_AAC_IE_LEN])
{
    const uint8_t ch = (uint8_t)(ie[2] & 0x0Fu);
    return ch == BTC_AAC_CH_ONE ? 1u : (ch == BTC_AAC_CH_TWO ? 2u : 0u);
}

extern "C" bool btc_aac_pick(const uint8_t caps[BTC_AAC_IE_LEN], uint32_t sample_rate, uint8_t channels,
                               uint32_t peak_bitrate, uint8_t cfg[BTC_AAC_IE_LEN])
{
    if (!caps || !cfg) {
        return false;
    }
    const uint16_t rate_bit = btc_aac_rate_bits(sample_rate);
    const uint8_t  ch_bit   = channels == 1u ? BTC_AAC_CH_ONE : (channels == 2u ? BTC_AAC_CH_TWO : 0u);
    if (rate_bit == 0u || ch_bit == 0u || (btc_aac_ie_rates(caps) & rate_bit) == 0u || (caps[2] & ch_bit) == 0u) {
        return false;
    }
    uint8_t obj = 0u;
    if (caps[0] & BTC_AAC_OBJ_MPEG2_LC) {
        obj = BTC_AAC_OBJ_MPEG2_LC;
    } else if (caps[0] & BTC_AAC_OBJ_MPEG4_LC) {
        obj = BTC_AAC_OBJ_MPEG4_LC;
    } else {
        return false;
    }
    /* Some sinks give no bit rate (0, "not known"); then ours stands. */
    const uint32_t sink_max = btc_aac_ie_bitrate(caps);
    uint32_t       bitrate  = peak_bitrate;
    if (sink_max != 0u && (bitrate == 0u || bitrate > sink_max)) {
        bitrate = sink_max;
    }
    if (bitrate > 0x7FFFFFu) {
        bitrate = 0x7FFFFFu;
    }
    cfg[0] = obj;
    cfg[1] = (uint8_t)(rate_bit >> 4);
    cfg[2] = (uint8_t)(((rate_bit & 0x0Fu) << 4) | ch_bit);
    cfg[3] = (uint8_t)((caps[3] & BTC_AAC_VBR) | ((bitrate >> 16) & 0x7Fu));
    cfg[4] = (uint8_t)(bitrate >> 8);
    cfg[5] = (uint8_t)bitrate;
    return true;
}

extern "C" bool btc_latm_init(btc_latm_t *l, uint32_t sample_rate, uint8_t channels, uint8_t mux_version)
{
    const int sfi = rate_index(sample_rate);
    if (!l || sfi < 0 || channels < 1u || channels > 2u || mux_version > 1u) {
        return false;
    }
    memset(l, 0, sizeof(*l));
    BitWriter w = { l->head, (uint8_t)sizeof(l->head), 0u };
    put_bits(&w, 0u, 1u);          /* useSameStreamMux */
    put_bits(&w, mux_version, 1u); /* audioMuxVersion */
    if (mux_version == 1u) {
        put_bits(&w, 0u, 1u);      /* audioMuxVersionA */
        put_latm_value(&w, 0xFFu); /* taraBufferFullness: not given */
    }
    put_bits(&w, 1u, 1u); /* allStreamsSameTimeFraming */
    put_bits(&w, 0u, 6u); /* numSubFrames: one access unit an element */
    put_bits(&w, 0u, 4u); /* numProgram */
    put_bits(&w, 0u, 3u); /* numLayer */
    if (mux_version == 1u) {
        put_latm_value(&w, 16u); /* ascLen in bits */
    }
    /* AudioSpecificConfig: AAC LC, the rate's index, the channels; GASpecificConfig: 1024 samples, no core coder, no
     * extension. */
    put_bits(&w, 2u, 5u);
    put_bits(&w, (uint32_t)sfi, 4u);
    put_bits(&w, channels, 4u);
    put_bits(&w, 0u, 3u);
    put_bits(&w, 0u, 3u);    /* frameLengthType 0: lengths in bytes */
    put_bits(&w, 0xFFu, 8u); /* latmBufferFullness: variable rate */
    put_bits(&w, 0u, 1u);    /* otherDataPresent */
    put_bits(&w, 0u, 1u);    /* crcCheckPresent */
    l->head_bits = w.bits;
    return true;
}

extern "C" uint16_t btc_latm_len(const btc_latm_t *l, uint16_t unit_len)
{
    const uint32_t bits = (uint32_t)l->head_bits + 8u * ((uint32_t)length_bytes(unit_len) + unit_len);
    return (uint16_t)((bits + 7u) / 8u);
}

extern "C" void btc_latm_read(const btc_latm_t *l, const uint8_t *a, uint16_t a_len, const uint8_t *b,
                              uint16_t b_len, uint16_t from, uint16_t n, uint8_t *out)
{
    /* After the head come PayloadLengthInfo (255 while more follows, then the rest) and the unit's bytes: a byte
     * string `tail` that starts head_bits % 8 bits into a byte. */
    const uint16_t unit_len = (uint16_t)(a_len + b_len);
    const uint16_t lens     = length_bytes(unit_len);
    const uint16_t q        = (uint16_t)(l->head_bits >> 3);
    const uint8_t  s        = (uint8_t)(l->head_bits & 7u);
    auto tail = [&](int32_t j) -> uint8_t {
        if (j < 0) {
            return 0u;
        }
        if (j < (int32_t)lens) {
            return j + 1 < (int32_t)lens ? 255u : (uint8_t)(unit_len - 255u * (lens - 1u));
        }
        const int32_t k = j - (int32_t)lens;
        if (k < (int32_t)a_len) {
            return a[k];
        }
        return k < (int32_t)unit_len ? b[k - a_len] : 0u;
    };
    for (uint16_t i = 0u; i < n; i++) {
        const uint16_t at = (uint16_t)(from + i);
        if (at < q) {
            out[i] = l->head[at];
        } else if (s == 0u) {
            out[i] = tail((int32_t)(at - q));
        } else {
            const int32_t j  = (int32_t)(at - q);
            const uint8_t hi = (at == q) ? l->head[q] : (uint8_t)(tail(j - 1) << (8u - s));
            out[i]           = (uint8_t)(hi | (tail(j) >> s));
        }
    }
}

extern "C" bool btc_aac_tx_init(btc_aac_tx_t *t, uint32_t sample_rate, uint8_t channels, uint16_t media_mtu,
                                uint16_t pkt_max)
{
    if (!t) {
        return false;
    }
    memset(t, 0, sizeof(*t));
    uint16_t room = BTC_MEDIA_PKT_MAX;
    if (media_mtu < room) {
        room = media_mtu;
    }
    if (pkt_max < room) {
        room = pkt_max;
    }
    if (!btc_aac_mtu_ok(room) || !btc_latm_init(&t->latm, sample_rate, channels, BTC_AAC_MUX_VERSION)) {
        return false;
    }
    t->frag_max = (uint16_t)(room - BTC_AAC_RTP_HDR);
    t->ssrc     = 0x43594252u; /* as the SBC stream's (btc_upper_init) */
    return true;
}

extern "C" bool btc_aac_mtu_ok(uint16_t media_mtu)
{
    return media_mtu > BTC_AAC_RTP_HDR &&
           (uint32_t)(media_mtu - BTC_AAC_RTP_HDR) * BTC_MEDIA_QUEUE_DEPTH >= BTC_AAC_ELEMENT_MAX;
}

extern "C" uint8_t btc_aac_tx_packets(const btc_aac_tx_t *t, uint16_t unit_len)
{
    if (!t || t->frag_max == 0u) {
        return 0u;
    }
    const uint16_t el = btc_latm_len(&t->latm, unit_len);
    return (uint8_t)((el + t->frag_max - 1u) / t->frag_max);
}

extern "C" bool btc_aac_tx_queue(btc_aac_tx_t *t, btc_media_queue_t *q, const uint8_t *a, uint16_t a_len,
                                 const uint8_t *b, uint16_t b_len)
{
    if (!t || !q || t->frag_max == 0u || a_len > BTC_AAC_UNIT_MAX || b_len > BTC_AAC_UNIT_MAX - a_len ||
        a_len + b_len == 0) {
        return false;
    }
    const uint16_t unit_len = (uint16_t)(a_len + b_len);
    const uint16_t el = btc_latm_len(&t->latm, unit_len);
    const uint8_t  np = btc_aac_tx_packets(t, unit_len);
    if (np > btc_media_queue_room(q)) {
        return false;
    }
    for (uint8_t p = 0u; p < np; p++) {
        const uint16_t   off  = (uint16_t)(p * t->frag_max);
        const uint16_t   part = (uint16_t)((el - off) < t->frag_max ? (el - off) : t->frag_max);
        const bool       last = (p + 1u == np);
        btc_media_pkt_t *pkt  = btc_media_queue_tail(q);
        uint8_t         *h    = pkt->data;
        h[0]  = 0x80u;                                  /* RTP version 2 */
        h[1]  = (uint8_t)(0x60u | (last ? 0x80u : 0u)); /* payload type 96, marker on the end of the element */
        h[2]  = (uint8_t)(t->seq >> 8);
        h[3]  = (uint8_t)t->seq;
        h[4]  = (uint8_t)(t->ts >> 24);
        h[5]  = (uint8_t)(t->ts >> 16);
        h[6]  = (uint8_t)(t->ts >> 8);
        h[7]  = (uint8_t)t->ts;
        h[8]  = (uint8_t)(t->ssrc >> 24);
        h[9]  = (uint8_t)(t->ssrc >> 16);
        h[10] = (uint8_t)(t->ssrc >> 8);
        h[11] = (uint8_t)t->ssrc;
        btc_latm_read(&t->latm, a, a_len, b, b_len, off, part, &h[BTC_AAC_RTP_HDR]);
        pkt->len    = (uint16_t)(BTC_AAC_RTP_HDR + part);
        pkt->frames = last ? 1u : 0u;
        btc_media_queue_commit(q);
        t->seq++;
    }
    t->ts += BTC_AAC_UNIT_SAMPLES;
    t->units_sent++;
    if (np > 1u) {
        t->units_split++;
    }
    if (unit_len > t->largest) {
        t->largest = unit_len;
    }
    return true;
}

extern "C" void btc_aac_tx_skip(btc_aac_tx_t *t)
{
    if (!t) {
        return;
    }
    t->seq++;
    t->ts += BTC_AAC_UNIT_SAMPLES;
    t->units_lost++;
}

extern "C" uint32_t btc_aac_link_load_x10(uint32_t avg_bitrate, uint32_t sample_rate, uint16_t slot3_cap)
{
    if (sample_rate == 0u || slot3_cap == 0u) {
        return 0u;
    }
    /* The average unit, its LATM element (66 bits of head, the length bytes), and per media packet 4 bytes of L2CAP
     * and 12 of RTP; an element over a packet's worth (500 bytes here) pays those again. */
    const uint32_t unit = (uint32_t)((uint64_t)avg_bitrate * BTC_AAC_UNIT_SAMPLES / 8u / sample_rate);
    const uint32_t el   = 9u + unit / 255u + 1u + unit;
    const uint32_t pkt  = el + 16u * (1u + el / 500u);
    const uint32_t per_unit_x10 = pkt * 10u / slot3_cap + 5u;
    return (uint32_t)((uint64_t)per_unit_x10 * sample_rate / BTC_AAC_UNIT_SAMPLES);
}

#endif /* SOFTBR_WITH_AAC */
