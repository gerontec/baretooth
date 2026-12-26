/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
// AAC pass-through: the LATM packer and media packets (btc_aac), and the change of codec in the AVDTP layer
// (btc_l2cap_avdtp) against a simulated pair of headphones. Built with SOFTBR_WITH_AAC=1 (run.sh).
#include <algorithm>
#include <cstring>
#include <deque>

#include "btc_aac.h"
#include "btc_l2cap_avdtp.h"
#include "test_aac_util.h"

namespace {

struct BitReader {
  const Bytes& in;
  size_t at = 0;
  uint32_t get(const int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; ++i, ++at) {
      const uint32_t bit = at / 8 < in.size() ? (in[at / 8] >> (7 - at % 8)) & 1u : 0u;
      v = v << 1 | bit;
    }
    return v;
  }
  uint32_t latmValue() {
    const int bytes = static_cast<int>(get(2)) + 1;
    return get(8 * bytes);
  }
};

// An AudioMuxElement(1) read back as RFC 6416 and ISO/IEC 14496-3 (1.7.3) define it.
struct Element {
  uint32_t version = 0;
  uint32_t aot = 0, sfi = 0, channels = 0;
  uint32_t frameLengthType = 0, fullness = 0;
  bool ok = false;
  Bytes payload;
};

Element readElement(const Bytes& el) {
  Element e;
  BitReader r{el};
  if (r.get(1) != 0) return e;  // useSameStreamMux
  e.version = r.get(1);
  if (e.version == 1) {
    if (r.get(1) != 0) return e;  // audioMuxVersionA
    r.latmValue();                // taraBufferFullness
  }
  if (r.get(1) != 1 || r.get(6) != 0 || r.get(4) != 0 || r.get(3) != 0) return e;
  uint32_t ascLen = 0;
  if (e.version == 1) ascLen = r.latmValue();
  const size_t ascStart = r.at;
  e.aot = r.get(5);
  e.sfi = r.get(4);
  e.channels = r.get(4);
  r.get(3);  // GASpecificConfig
  if (e.version == 1 && r.at - ascStart != ascLen) return e;
  e.frameLengthType = r.get(3);
  e.fullness = r.get(8);
  if (r.get(1) != 0 || r.get(1) != 0) return e;  // otherDataPresent, crcCheckPresent
  uint32_t len = 0;
  for (uint32_t b = 255; b == 255;) {
    b = r.get(8);
    len += b;
  }
  for (uint32_t i = 0; i < len; ++i) e.payload.push_back(static_cast<uint8_t>(r.get(8)));
  // Only byte alignment may follow.
  e.ok = (el.size() * 8 - r.at) < 8;
  return e;
}

Bytes elementOf(const btc_latm_t& l, const Bytes& unit, const size_t split) {
  const uint16_t n = btc_latm_len(&l, static_cast<uint16_t>(unit.size()));
  Bytes el(n);
  const uint8_t* a = unit.data();
  const uint8_t* b = unit.data() + split;
  btc_latm_read(&l, a, static_cast<uint16_t>(split), b, static_cast<uint16_t>(unit.size() - split), 0, n, el.data());
  return el;
}

// ---- btc_aac: codec element, LATM, media packets ----

TEST(AacElement, PicksLcAtTheTrackRate) {
  // A sink with MPEG-2 and MPEG-4 AAC-LC, 44.1 and 48 kHz, one or two channels, VBR up to 256 kbit/s.
  const uint8_t caps[6] = {0xC0, 0x01, 0x8C, 0x83, 0xE8, 0x00};
  uint8_t cfg[6];
  ASSERT_TRUE(btc_aac_pick(caps, 44100, 2, 128000, cfg));
  EXPECT_EQ(cfg[0], BTC_AAC_OBJ_MPEG2_LC);
  EXPECT_EQ(cfg[1], 0x01);
  EXPECT_EQ(cfg[2], 0x04);
  EXPECT_EQ(cfg[3] & 0x80, 0x80);
  EXPECT_EQ(btc_aac_ie_bitrate(cfg), 128000u);
  EXPECT_EQ(btc_aac_ie_rate(cfg), 44100u);
  EXPECT_EQ(btc_aac_ie_channels(cfg), 2);

  ASSERT_TRUE(btc_aac_pick(caps, 48000, 1, 0, cfg));
  EXPECT_EQ(cfg[1], 0x00);
  EXPECT_EQ(cfg[2], 0x88);
  EXPECT_EQ(btc_aac_ie_bitrate(cfg), 256000u);  // not known: the sink's own peak
  EXPECT_EQ(btc_aac_ie_rate(cfg), 48000u);

  ASSERT_TRUE(btc_aac_pick(caps, 44100, 2, 900000, cfg));
  EXPECT_EQ(btc_aac_ie_bitrate(cfg), 256000u);  // no higher than the sink takes

  EXPECT_FALSE(btc_aac_pick(caps, 22050, 2, 0, cfg));  // a rate the sink does not list
  EXPECT_FALSE(btc_aac_pick(caps, 44100, 6, 0, cfg));
  const uint8_t heOnly[6] = {0x08, 0x01, 0x8C, 0x00, 0x00, 0x00};
  EXPECT_FALSE(btc_aac_pick(heOnly, 44100, 2, 0, cfg));
  const uint8_t mpeg4Only[6] = {0x40, 0x01, 0x84, 0x00, 0x00, 0x00};
  ASSERT_TRUE(btc_aac_pick(mpeg4Only, 44100, 2, 64000, cfg));
  EXPECT_EQ(cfg[0], BTC_AAC_OBJ_MPEG4_LC);
  EXPECT_EQ(cfg[3] & 0x80, 0);  // no VBR offered, none asked for
  EXPECT_EQ(btc_aac_ie_bitrate(cfg), 64000u);
}

TEST(AacLatm, Version0MatchesRfc6416Example) {
  // RFC 6416, 7.3: StreamMuxConfig "400026203fc0" for AAC-LC, 24 kHz, two channels. In an element with the
  // configuration in band it follows useSameStreamMux = 0, one bit.
  btc_latm_t l;
  ASSERT_TRUE(btc_latm_init(&l, 24000, 2, 0));
  EXPECT_EQ(l.head_bits, 45);
  const uint8_t rfc[6] = {0x40, 0x00, 0x26, 0x20, 0x3F, 0xC0};
  BitWriter w;
  w.put(0, 1);
  for (int i = 0; i < 44; ++i) w.put((rfc[i / 8] >> (7 - i % 8)) & 1u, 1);
  ASSERT_EQ(w.out.size(), 6u);
  for (size_t i = 0; i < 6; ++i) EXPECT_EQ(l.head[i], w.out[i]) << "byte " << i;
}

TEST(AacLatm, Version1ElementsReadBack) {
  btc_latm_t l;
  ASSERT_TRUE(btc_latm_init(&l, 44100, 2, 1));
  EXPECT_EQ(l.head_bits, 66);
  const size_t lens[] = {1, 6, 200, 254, 255, 256, 509, 510, 511, 1024, 1535, 1536};
  for (const size_t len : lens) {
    const Bytes unit = unitOf(len, static_cast<uint32_t>(len));
    for (const size_t split : {len, len / 2, static_cast<size_t>(0), len > 1 ? len - 1 : 0}) {
      const Element e = readElement(elementOf(l, unit, split));
      ASSERT_TRUE(e.ok) << "len " << len << " split " << split;
      EXPECT_EQ(e.version, 1u);
      EXPECT_EQ(e.aot, 2u);
      EXPECT_EQ(e.sfi, 4u);
      EXPECT_EQ(e.channels, 2u);
      EXPECT_EQ(e.frameLengthType, 0u);
      EXPECT_EQ(e.fullness, 0xFFu);
      EXPECT_EQ(e.payload, unit) << "len " << len << " split " << split;
    }
  }
  ASSERT_TRUE(btc_latm_init(&l, 48000, 1, 0));
  const Bytes unit = unitOf(300, 9);
  const Element e = readElement(elementOf(l, unit, 100));
  ASSERT_TRUE(e.ok);
  EXPECT_EQ(e.sfi, 3u);
  EXPECT_EQ(e.channels, 1u);
  EXPECT_EQ(e.payload, unit);

  EXPECT_FALSE(btc_latm_init(&l, 44000, 2, 1));
  EXPECT_FALSE(btc_latm_init(&l, 44100, 3, 1));
}

TEST(AacLatm, PartsOfAnElementMatchTheWhole) {
  btc_latm_t l;
  ASSERT_TRUE(btc_latm_init(&l, 44100, 2, 1));
  const Bytes unit = unitOf(777, 3);
  const Bytes whole = elementOf(l, unit, 400);
  for (uint16_t from = 0; from < whole.size(); from = static_cast<uint16_t>(from + 37)) {
    const uint16_t n = static_cast<uint16_t>(std::min<size_t>(53, whole.size() - from));
    Bytes part(n);
    btc_latm_read(&l, unit.data(), 400, unit.data() + 400, 377, from, n, part.data());
    EXPECT_TRUE(std::equal(part.begin(), part.end(), whole.begin() + from)) << "from " << from;
  }
}

struct Packet {
  uint16_t seq;
  uint32_t ts;
  bool marker;
  uint8_t frames;
  Bytes payload;
};

std::vector<Packet> drain(btc_media_queue_t& q) {
  std::vector<Packet> out;
  for (const btc_media_pkt_t* p = btc_media_queue_front(&q); p; p = btc_media_queue_front(&q)) {
    Packet k;
    EXPECT_EQ(p->data[0], 0x80);
    EXPECT_EQ(p->data[1] & 0x7F, 96);
    k.marker = (p->data[1] & 0x80) != 0;
    k.seq = static_cast<uint16_t>(p->data[2] << 8 | p->data[3]);
    k.ts = static_cast<uint32_t>(p->data[4]) << 24 | p->data[5] << 16 | p->data[6] << 8 | p->data[7];
    k.frames = p->frames;
    k.payload.assign(p->data + BTC_AAC_RTP_HDR, p->data + p->len);
    out.push_back(k);
    btc_media_queue_pop(&q);
  }
  return out;
}

TEST(AacPackets, LargeUnitsAreCutWithTheMarkerOnTheLast) {
  btc_aac_tx_t t;
  ASSERT_TRUE(btc_aac_tx_init(&t, 44100, 2, 672, BTC_MEDIA_PKT_MAX));
  EXPECT_EQ(t.frag_max, BTC_MEDIA_PKT_MAX - BTC_AAC_RTP_HDR);
  btc_media_queue_t q;
  btc_media_queue_reset(&q);

  const Bytes small = unitOf(180, 1), large = unitOf(1536, 2);
  ASSERT_TRUE(btc_aac_tx_queue(&t, &q, small.data(), 100, small.data() + 100, 80));
  ASSERT_TRUE(btc_aac_tx_queue(&t, &q, large.data(), 1536, nullptr, 0));
  std::vector<Packet> pk = drain(q);
  ASSERT_EQ(pk.size(), 1u + btc_aac_tx_packets(&t, 1536));
  EXPECT_EQ(btc_aac_tx_packets(&t, 1536), 3);
  EXPECT_TRUE(pk[0].marker);
  EXPECT_EQ(pk[0].frames, 1);
  EXPECT_EQ(pk[0].ts, 0u);
  Bytes el;
  for (size_t i = 1; i < pk.size(); ++i) {
    EXPECT_EQ(pk[i].seq, i);
    EXPECT_EQ(pk[i].ts, 1024u);  // every part has the unit's timestamp
    EXPECT_EQ(pk[i].marker, i + 1 == pk.size());
    EXPECT_EQ(pk[i].frames, i + 1 == pk.size() ? 1 : 0);
    EXPECT_LE(pk[i].payload.size() + BTC_AAC_RTP_HDR, static_cast<size_t>(BTC_MEDIA_PKT_MAX));
    el.insert(el.end(), pk[i].payload.begin(), pk[i].payload.end());
  }
  const Element e = readElement(el);
  ASSERT_TRUE(e.ok);
  EXPECT_EQ(e.payload, large);
  EXPECT_EQ(readElement(pk[0].payload).payload, small);
  EXPECT_EQ(t.units_sent, 2u);
  EXPECT_EQ(t.units_split, 1u);
  EXPECT_EQ(t.largest, 1536);

  // A unit given up leaves a gap in the numbers.
  btc_aac_tx_skip(&t);
  ASSERT_TRUE(btc_aac_tx_queue(&t, &q, small.data(), 180, nullptr, 0));
  pk = drain(q);
  ASSERT_EQ(pk.size(), 1u);
  EXPECT_EQ(pk[0].seq, 5);
  EXPECT_EQ(pk[0].ts, 3u * 1024u);
  EXPECT_EQ(t.units_lost, 1u);
}

TEST(AacPackets, NothingIsQueuedWithoutRoomForTheWholeUnit) {
  btc_aac_tx_t t;
  ASSERT_TRUE(btc_aac_tx_init(&t, 48000, 2, 672, BTC_MEDIA_PKT_MAX));
  btc_media_queue_t q;
  btc_media_queue_reset(&q);
  const Bytes small = unitOf(100, 1), large = unitOf(1400, 2);
  for (unsigned i = 0; i + 2 < BTC_MEDIA_QUEUE_DEPTH; ++i)
    ASSERT_TRUE(btc_aac_tx_queue(&t, &q, small.data(), 100, nullptr, 0));
  const uint16_t count = q.count;
  const uint16_t seq = t.seq;
  EXPECT_FALSE(btc_aac_tx_queue(&t, &q, large.data(), 1400, nullptr, 0));  // three packets, two slots
  EXPECT_EQ(q.count, count);
  EXPECT_EQ(t.seq, seq);
  EXPECT_FALSE(btc_aac_tx_queue(&t, &q, small.data(), 0, nullptr, 0));
  const Bytes tooLong = unitOf(1537, 3);
  EXPECT_FALSE(btc_aac_tx_queue(&t, &q, tooLong.data(), 1537, nullptr, 0));
  EXPECT_FALSE(btc_aac_tx_queue(&t, &q, tooLong.data(), 65500, tooLong.data(), 100));  // 64 in 16 bits
}

TEST(AacPackets, SmallMtuGivesSmallerPackets) {
  btc_aac_tx_t t;
  ASSERT_TRUE(btc_aac_tx_init(&t, 44100, 2, 200, BTC_MEDIA_PKT_MAX));
  EXPECT_EQ(t.frag_max, 200 - BTC_AAC_RTP_HDR);
  EXPECT_FALSE(btc_aac_tx_init(&t, 44100, 2, 40, BTC_MEDIA_PKT_MAX));
  EXPECT_EQ(btc_aac_tx_packets(&t, 100), 0);
}

TEST(AacPackets, AnyMtuThatIsTakenCarriesTheLargestUnit) {
  const Bytes large = unitOf(BTC_AAC_UNIT_MAX, 1);
  bool taken = false;
  for (uint16_t mtu = 1; mtu <= 700; ++mtu) {
    btc_aac_tx_t t;
    if (!btc_aac_tx_init(&t, 44100, 2, mtu, BTC_MEDIA_PKT_MAX)) {
      EXPECT_FALSE(taken);  // refused from some length down
      continue;
    }
    taken = true;
    btc_media_queue_t q;
    btc_media_queue_reset(&q);
    ASSERT_TRUE(btc_aac_tx_queue(&t, &q, large.data(), BTC_AAC_UNIT_MAX, nullptr, 0));
  }
  EXPECT_TRUE(taken);
  EXPECT_TRUE(btc_aac_mtu_ok(335));
}

TEST(AacLinkLoad, Estimates) {
  // Tenths of 3-slot packets a second; SBC at bitpool 16 takes about 984.
  EXPECT_EQ(btc_aac_link_load_x10(64000, 44100, 168), 732u);
  EXPECT_EQ(btc_aac_link_load_x10(96000, 44100, 168), 990u);
  EXPECT_EQ(btc_aac_link_load_x10(128000, 44100, 168), 1205u);
  EXPECT_EQ(btc_aac_link_load_x10(0, 0, 168), 0u);
}

// ---- The change of codec, against simulated headphones ----

// The stream's codec, 0xFF without one; `ie` gets AAC's configuration.
uint8_t codecOf(const btc_upper_t* u, uint8_t* ie) {
  btc_stream_cfg_t cfg{};
  if (!btc_upper_stream_config(u, &cfg)) return 0xFF;
  if (ie && cfg.codec == BTC_CODEC_AAC) std::memcpy(ie, cfg.aac_ie, sizeof(cfg.aac_ie));
  return cfg.codec;
}

uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }

struct Sink {
  btc_upper_t up{};
  std::deque<Bytes> fromSource;
  struct Chan {
    uint16_t src, snk;
    bool media;
  };
  std::vector<Chan> chans;
  uint16_t nextCid = 0x0100;
  uint8_t ident = 1;

  // What the headphones are.
  bool hasAac = true;
  bool aacFirst = false;
  bool rejectAacConfig = false;
  bool silentClose = false;
  uint8_t aacCaps[6] = {0x80, 0x01, 0x8C, 0x83, 0xE8, 0x00};
  Bytes aacCapsAnswer;             // the whole answer for the AAC end point, when not made of aacCaps
  std::vector<Bytes> moreAac;      // codec elements of further AAC end points (AAC_SEID + 1 on)
  uint16_t mediaMtu = 895;
  bool holdSuspend = false;        // answers SUSPEND only at releaseSuspend()
  Bytes heldAnswer;
  uint16_t heldCid = 0;
  static constexpr uint8_t SBC_SEID = 1, AAC_SEID = 3;

  // What they saw.
  std::vector<uint8_t> commands;
  Bytes lastConfig;
  bool streaming = false;
  int ready = 0;
  int switches = 0;
  uint8_t lastSwitch = 0xFF;
  int peerCodecs = 0;

  static bool send(void* ctx, const uint8_t* sdu, const uint16_t len) {
    static_cast<Sink*>(ctx)->fromSource.emplace_back(sdu, sdu + len);
    return true;
  }
  static void onReady(void* ctx, const sbc_params_t*, uint16_t) { static_cast<Sink*>(ctx)->ready++; }
  static void onSwitch(void* ctx, const uint8_t result) {
    static_cast<Sink*>(ctx)->switches++;
    static_cast<Sink*>(ctx)->lastSwitch = result;
  }
  static void onPeerCodec(void* ctx, uint8_t, uint8_t, const uint8_t*, uint8_t) {
    static_cast<Sink*>(ctx)->peerCodecs++;
  }

  Sink() {
    btc_upper_ops_t ops{};
    ops.ctx = this;
    ops.send_l2cap_pdu = send;
    ops.on_avdtp_ready = onReady;
    ops.on_codec_switch = onSwitch;
    ops.on_peer_codec = onPeerCodec;
    btc_upper_init(&up, &ops, 35, true);
  }

  Chan* bySnk(const uint16_t cid) {
    for (auto& c : chans)
      if (c.snk == cid) return &c;
    return nullptr;
  }

  void toSource(const uint16_t cid, const Bytes& payload) {
    Bytes sdu = {static_cast<uint8_t>(payload.size()), static_cast<uint8_t>(payload.size() >> 8),
                 static_cast<uint8_t>(cid), static_cast<uint8_t>(cid >> 8)};
    sdu.insert(sdu.end(), payload.begin(), payload.end());
    btc_upper_on_l2cap_pdu(&up, sdu.data(), static_cast<uint16_t>(sdu.size()));
  }
  void sig(const uint8_t code, const uint8_t id, const Bytes& data) {
    Bytes p = {code, id, static_cast<uint8_t>(data.size()), static_cast<uint8_t>(data.size() >> 8)};
    p.insert(p.end(), data.begin(), data.end());
    toSource(0x0001, p);
  }
  static Bytes cids(const uint16_t a, const uint16_t b) {
    return {static_cast<uint8_t>(a), static_cast<uint8_t>(a >> 8), static_cast<uint8_t>(b),
            static_cast<uint8_t>(b >> 8)};
  }
  void configure(const uint16_t srcCid, const uint16_t mtu = 895) {
    Bytes req = cids(srcCid, 0);
    req.insert(req.end(), {0x01, 0x02, static_cast<uint8_t>(mtu), static_cast<uint8_t>(mtu >> 8)});
    sig(0x04, ident++, req);
  }

  void connect() {
    chans.push_back({0, nextCid++, false});
    sig(0x02, ident++, cids(0x0019, chans.back().snk));
    pump();
    // The source first gives headphones that connect the time to set up the stream themselves.
    for (unsigned i = 0; i <= BTC_UPPER_ACP_WAIT_TICKS && ready == 0; ++i) {
      btc_upper_on_tick(&up);
      pump();
    }
  }

  void pump() {
    while (!fromSource.empty()) {
      const Bytes sdu = fromSource.front();
      fromSource.pop_front();
      const uint16_t cid = le16(&sdu[2]);
      if (cid == 0x0001) {
        signalling(&sdu[4], sdu.size() - 4);
      } else if (Chan* c = bySnk(cid); c && !c->media) {
        avdtp(*c, &sdu[4], sdu.size() - 4);
      }
    }
  }

  void signalling(const uint8_t* p, const size_t n) {
    for (size_t pos = 0; pos + 4 <= n;) {
      const uint8_t code = p[pos], id = p[pos + 1];
      const uint16_t len = le16(&p[pos + 2]);
      const uint8_t* d = &p[pos + 4];
      if (code == 0x02) {  // CONN_REQ: AVDTP only (no AVRCP here)
        const uint16_t psm = le16(d), scid = le16(d + 2);
        if (psm != 0x0019) {
          Bytes rsp = cids(0, scid);
          rsp.insert(rsp.end(), {0x02, 0x00, 0x00, 0x00});
          sig(0x03, id, rsp);
        } else {
          chans.push_back({scid, nextCid++, !chans.empty()});
          Bytes rsp = cids(chans.back().snk, scid);
          rsp.insert(rsp.end(), {0, 0, 0, 0});
          sig(0x03, id, rsp);
          configure(scid, chans.back().media ? mediaMtu : 895);
        }
      } else if (code == 0x03) {  // CONN_RSP to ours
        const uint16_t dcid = le16(d), scid = le16(d + 2);
        if (Chan* c = bySnk(scid)) {
          c->src = dcid;
          configure(dcid);
        }
      } else if (code == 0x04) {  // CONF_REQ
        if (Chan* c = bySnk(le16(d))) {
          Bytes rsp = cids(c->src, 0);
          rsp.insert(rsp.end(), {0, 0});
          sig(0x05, id, rsp);
        }
      } else if (code == 0x06) {  // DISCONN_REQ
        const uint16_t dcid = le16(d), scid = le16(d + 2);
        for (size_t i = 0; i < chans.size(); ++i) {
          if (chans[i].snk == dcid) {
            chans.erase(chans.begin() + static_cast<long>(i));
            break;
          }
        }
        sig(0x07, id, cids(dcid, scid));
      }
      pos += 4 + len;
    }
  }

  void avdtp(const Chan& c, const uint8_t* p, const size_t n) {
    if (n < 2 || (p[0] & 0x03) != 0) return;  // only commands
    const uint8_t label = p[0] >> 4, sigId = p[1] & 0x3F;
    const uint8_t* body = p + 2;
    commands.push_back(sigId);
    auto answer = [&](const uint8_t type, const Bytes& params) {
      Bytes r = {static_cast<uint8_t>(label << 4 | type), sigId};
      r.insert(r.end(), params.begin(), params.end());
      toSource(c.src, r);
    };
    switch (sigId) {
      case 0x01: {  // DISCOVER
        Bytes seps;
        const Bytes sbc = {SBC_SEID << 2, 0x08}, aac = {AAC_SEID << 2, 0x08};
        if (hasAac && aacFirst) seps.insert(seps.end(), aac.begin(), aac.end());
        seps.insert(seps.end(), sbc.begin(), sbc.end());
        if (hasAac && !aacFirst) seps.insert(seps.end(), aac.begin(), aac.end());
        for (size_t i = 0; i < moreAac.size(); ++i) {
          seps.push_back(static_cast<uint8_t>((AAC_SEID + 1 + i) << 2));
          seps.push_back(0x08);
        }
        answer(0x02, seps);
        break;
      }
      case 0x02:
      case 0x0C: {  // GET_CAPABILITIES, GET_ALL_CAPABILITIES
        const uint8_t seid = body[0] >> 2;
        if (seid == SBC_SEID) {
          answer(0x02, {0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0xFF, 0xFF, 2, 53});
        } else if (seid > AAC_SEID) {
          answer(0x02, Bytes{0x01, 0x00, 0x07, 0x08, 0x00, 0x02} + moreAac[seid - AAC_SEID - 1]);
        } else if (!aacCapsAnswer.empty()) {
          answer(0x02, aacCapsAnswer);
        } else {
          Bytes caps = {0x01, 0x00, 0x07, 0x08, 0x00, 0x02};
          caps.insert(caps.end(), aacCaps, aacCaps + 6);
          answer(0x02, caps);
        }
        break;
      }
      case 0x03:  // SET_CONFIGURATION
        lastConfig.assign(body, p + n);
        if (rejectAacConfig && lastConfig.size() > 7 && lastConfig[7] == 0x02) {
          answer(0x03, {0x07, 0x29});
        } else {
          answer(0x02, {});
        }
        break;
      case 0x07:  // START
        streaming = true;
        answer(0x02, {});
        break;
      case 0x09:  // SUSPEND
        streaming = false;
        if (holdSuspend) {
          heldAnswer = {static_cast<uint8_t>(label << 4 | 0x02), sigId};
          heldCid = c.src;
          break;
        }
        answer(0x02, {});
        break;
      case 0x08:  // CLOSE
        if (!silentClose) answer(0x02, {});
        break;
      default:
        answer(0x02, {});
        break;
    }
  }

  void releaseSuspend() {
    holdSuspend = false;
    toSource(heldCid, heldAnswer);
    pump();
  }

  uint8_t request(const uint8_t codec, const uint32_t rate = 44100, const uint8_t ch = 2) {
    const uint8_t r = btc_upper_request_codec(&up, codec, rate, ch, 128000);
    pump();
    return r;
  }
};

TEST(CodecSwitch, SbcToAacAndBackWhileStreaming) {
  Sink s;
  s.connect();
  ASSERT_EQ(s.ready, 1);
  ASSERT_EQ(codecOf(&s.up, nullptr), BTC_CODEC_SBC);
  btc_upper_request_start(&s.up);
  s.pump();
  ASSERT_TRUE(s.streaming);
  ASSERT_TRUE(btc_upper_can_send_media(&s.up));

  // The AAC endpoint comes after the SBC one: asked for on the first request.
  bool all = true;
  EXPECT_FALSE(btc_upper_aac_caps(&s.up, nullptr, &all));
  EXPECT_FALSE(all);
  s.commands.clear();
  EXPECT_EQ(s.request(BTC_CODEC_AAC), BTC_SWITCH_PENDING);
  EXPECT_EQ(s.switches, 1);
  EXPECT_EQ(s.lastSwitch, BTC_SWITCH_OK);
  EXPECT_EQ(s.commands, (std::vector<uint8_t>{0x02, 0x09, 0x08, 0x03, 0x06}));  // caps, suspend, close, config, open
  uint8_t cfg[6];
  ASSERT_EQ(codecOf(&s.up, cfg), BTC_CODEC_AAC);
  EXPECT_EQ(cfg[0], 0x80);
  EXPECT_EQ(btc_aac_ie_rate(cfg), 44100u);
  ASSERT_EQ(s.lastConfig.size(), 14u);
  EXPECT_EQ(s.lastConfig[0], Sink::AAC_SEID << 2);
  EXPECT_EQ(s.lastConfig[1], 0x02 << 2);  // our AAC endpoint
  EXPECT_EQ(s.lastConfig[5], 0x08);
  EXPECT_EQ(s.lastConfig[7], 0x02);
  EXPECT_EQ(s.ready, 2);
  EXPECT_FALSE(s.streaming);  // it does not start by itself
  EXPECT_TRUE(btc_upper_aac_caps(&s.up, nullptr, &all));
  EXPECT_TRUE(all);

  btc_upper_request_start(&s.up);
  s.pump();
  ASSERT_TRUE(s.streaming);
  const uint8_t rtp[20] = {0x80, 0xE0};
  EXPECT_TRUE(btc_upper_send_rtp(&s.up, rtp, sizeof(rtp)));

  // The same configuration again: nothing to do.
  s.commands.clear();
  EXPECT_EQ(s.request(BTC_CODEC_AAC), BTC_SWITCH_OK);
  EXPECT_TRUE(s.commands.empty());

  // Back to SBC, on the endpoint and configuration of the connection.
  EXPECT_EQ(s.request(BTC_CODEC_SBC), BTC_SWITCH_PENDING);
  EXPECT_EQ(s.lastSwitch, BTC_SWITCH_OK);
  EXPECT_EQ(codecOf(&s.up, nullptr), BTC_CODEC_SBC);
  ASSERT_EQ(s.lastConfig.size(), 12u);
  EXPECT_EQ(s.lastConfig[0], Sink::SBC_SEID << 2);
  EXPECT_EQ(s.lastConfig[7], 0x00);
  EXPECT_EQ(s.ready, 3);
  EXPECT_EQ(s.request(BTC_CODEC_SBC), BTC_SWITCH_OK);
}

TEST(CodecSwitch, AacEndpointBeforeSbcIsKnownFromTheConnection) {
  Sink s;
  s.aacFirst = true;
  s.connect();
  bool all = true;
  EXPECT_TRUE(btc_upper_aac_caps(&s.up, nullptr, &all));
  EXPECT_EQ(s.peerCodecs, 2);
  s.commands.clear();
  EXPECT_EQ(s.request(BTC_CODEC_AAC, 48000, 1), BTC_SWITCH_PENDING);
  EXPECT_EQ(s.lastSwitch, BTC_SWITCH_OK);
  EXPECT_EQ(s.commands, (std::vector<uint8_t>{0x08, 0x03, 0x06}));  // not streaming: close, config, open
  uint8_t cfg[6];
  ASSERT_EQ(codecOf(&s.up, cfg), BTC_CODEC_AAC);
  EXPECT_EQ(btc_aac_ie_rate(cfg), 48000u);
  EXPECT_EQ(btc_aac_ie_channels(cfg), 1);
}

TEST(CodecSwitch, NoAacMeansRefusedWithoutTouchingTheStream) {
  Sink s;
  s.hasAac = false;
  s.connect();
  btc_upper_request_start(&s.up);
  s.pump();
  s.commands.clear();
  EXPECT_EQ(s.request(BTC_CODEC_AAC), BTC_SWITCH_REFUSED);
  EXPECT_TRUE(s.commands.empty());
  EXPECT_TRUE(s.streaming);
  EXPECT_EQ(codecOf(&s.up, nullptr), BTC_CODEC_SBC);

  // A rate the sink does not list: refused the same way.
  Sink t;
  t.connect();
  EXPECT_EQ(t.request(BTC_CODEC_AAC, 22050), BTC_SWITCH_PENDING);  // the probe first
  EXPECT_EQ(t.lastSwitch, BTC_SWITCH_REFUSED);
  EXPECT_EQ(codecOf(&t.up, nullptr), BTC_CODEC_SBC);
  t.commands.clear();
  EXPECT_EQ(t.request(BTC_CODEC_AAC, 22050), BTC_SWITCH_REFUSED);
  EXPECT_TRUE(t.commands.empty());
}

TEST(CodecSwitch, AacConfigurationRefusedComesBackOnSbc) {
  Sink s;
  s.rejectAacConfig = true;
  s.connect();
  s.commands.clear();
  EXPECT_EQ(s.request(BTC_CODEC_AAC), BTC_SWITCH_PENDING);
  EXPECT_EQ(s.lastSwitch, BTC_SWITCH_REFUSED);
  EXPECT_EQ(s.commands, (std::vector<uint8_t>{0x02, 0x08, 0x03, 0x03, 0x06}));
  EXPECT_EQ(codecOf(&s.up, nullptr), BTC_CODEC_SBC);
  EXPECT_EQ(s.lastConfig[0], Sink::SBC_SEID << 2);
  EXPECT_EQ(s.ready, 2);
}

TEST(CodecSwitch, StopJustBeforeTheChangeSuspendsOnce) {
  Sink s;
  s.aacFirst = true;
  s.connect();
  btc_upper_request_start(&s.up);
  s.pump();
  s.commands.clear();
  s.holdSuspend = true;
  btc_upper_request_suspend(&s.up);
  s.pump();
  EXPECT_EQ(s.request(BTC_CODEC_AAC), BTC_SWITCH_PENDING);  // SUSPEND is not answered yet
  s.releaseSuspend();
  EXPECT_EQ(s.commands, (std::vector<uint8_t>{0x09, 0x08, 0x03, 0x06}));  // not a second one after CLOSE
  EXPECT_EQ(s.lastSwitch, BTC_SWITCH_OK);
  EXPECT_EQ(codecOf(&s.up, nullptr), BTC_CODEC_AAC);
}

TEST(CodecSwitch, CommandsThatWaitedGoBeforeLaterOnes) {
  Sink s;
  s.connect();
  btc_upper_request_start(&s.up);
  s.pump();
  s.commands.clear();
  s.holdSuspend = true;
  btc_upper_request_suspend(&s.up);
  s.pump();
  btc_upper_request_start(&s.up);  // still streaming: nothing to do, or START after the SUSPEND
  EXPECT_EQ(btc_upper_request_codec(&s.up, BTC_CODEC_AAC, 44100, 2, 128000), BTC_SWITCH_PENDING);
  s.pump();
  s.releaseSuspend();
  EXPECT_EQ(s.lastSwitch, BTC_SWITCH_OK);
  size_t close = s.commands.size(), config = s.commands.size();
  for (size_t i = 0; i < s.commands.size(); ++i) {
    if (s.commands[i] == 0x08) close = i;
    if (s.commands[i] == 0x03) config = i;
  }
  EXPECT_EQ(config, close + 1);  // nothing of the old stream between them
}

TEST(CodecSwitch, TheAacEndpointThatTakesTheTrackIsUsed) {
  Sink s;
  const Bytes only48k = {0xC0, 0x00, 0x84, 0x83, 0xE8, 0x00}, only44k = {0xC0, 0x01, 0x04, 0x83, 0xE8, 0x00};
  std::copy(only48k.begin(), only48k.end(), s.aacCaps);
  s.moreAac = {only44k};
  s.connect();
  EXPECT_EQ(s.request(BTC_CODEC_AAC, 44100), BTC_SWITCH_PENDING);
  EXPECT_EQ(s.lastSwitch, BTC_SWITCH_OK);
  EXPECT_EQ(s.lastConfig[0], (Sink::AAC_SEID + 1) << 2);
  EXPECT_EQ(s.request(BTC_CODEC_AAC, 48000), BTC_SWITCH_PENDING);  // and the other one for another track
  EXPECT_EQ(s.lastSwitch, BTC_SWITCH_OK);
  EXPECT_EQ(s.lastConfig[0], Sink::AAC_SEID << 2);

  // An end point without AAC-LC in front of one that has it.
  Sink t;
  std::fill(t.aacCaps, t.aacCaps + 6, uint8_t{0});
  t.moreAac = {only44k};
  t.connect();
  EXPECT_EQ(t.request(BTC_CODEC_AAC), BTC_SWITCH_PENDING);
  EXPECT_EQ(t.lastSwitch, BTC_SWITCH_OK);
  EXPECT_EQ(t.lastConfig[0], (Sink::AAC_SEID + 1) << 2);
}

TEST(CodecSwitch, DelayReportingBeforeTheCodecIsSeen) {
  Sink s;
  btc_upper_set_delay_reporting(&s.up, true);
  s.aacCapsAnswer = {0x01, 0x00, 0x08, 0x00, 0x07, 0x08, 0x00, 0x02, 0x80, 0x01, 0x8C, 0x83, 0xE8, 0x00};
  s.connect();
  EXPECT_EQ(s.request(BTC_CODEC_AAC), BTC_SWITCH_PENDING);
  ASSERT_EQ(s.lastSwitch, BTC_SWITCH_OK);
  btc_stream_cfg_t cfg{};
  ASSERT_TRUE(btc_upper_stream_config(&s.up, &cfg));
  EXPECT_TRUE(cfg.delay_reporting);
}

TEST(CodecSwitch, MediaChannelTooShortForAacComesBackOnSbc) {
  Sink s;
  s.mediaMtu = 48;  // the least L2CAP allows
  s.connect();
  ASSERT_EQ(s.ready, 1);
  EXPECT_EQ(s.request(BTC_CODEC_AAC), BTC_SWITCH_PENDING);
  EXPECT_EQ(s.lastSwitch, BTC_SWITCH_REFUSED);
  EXPECT_EQ(codecOf(&s.up, nullptr), BTC_CODEC_SBC);
  EXPECT_EQ(s.ready, 2);  // the host never heard of an AAC stream
}

TEST(CodecSwitch, UnansweredCloseFailsAfterTheTicks) {
  Sink s;
  s.silentClose = true;
  s.connect();
  EXPECT_EQ(s.request(BTC_CODEC_AAC), BTC_SWITCH_PENDING);
  EXPECT_EQ(s.switches, 0);
  EXPECT_EQ(btc_upper_request_codec(&s.up, BTC_CODEC_SBC, 0, 0, 0), BTC_SWITCH_FAILED);  // one at a time
  for (unsigned i = 0; i < BTC_SWITCH_TICKS; ++i) btc_upper_on_tick(&s.up);
  EXPECT_EQ(s.switches, 1);
  EXPECT_EQ(s.lastSwitch, BTC_SWITCH_FAILED);
}

TEST(CodecSwitch, NothingToSwitchBeforeTheStreamIsSetUp) {
  Sink s;
  EXPECT_EQ(btc_upper_request_codec(&s.up, BTC_CODEC_AAC, 44100, 2, 0), BTC_SWITCH_FAILED);
}

}  // namespace

int main() { return runTests(); }
