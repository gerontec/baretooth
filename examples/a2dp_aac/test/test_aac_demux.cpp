/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
// The demuxer (../main/aac_demux), against MP4 and ADTS files made here and, optionally, real ones.
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include "aac_demux.h"
#include "btc_aac.h"
#include "test_aac_util.h"

namespace {

// ---- The demuxer ----

class MemReader : public aacdemux::Reader {
 public:
  explicit MemReader(Bytes data) : data_(std::move(data)) {}
  uint64_t size() override { return data_.size(); }
  bool readAt(const uint64_t offset, void* out, const size_t len) override {
    reads++;
    if (offset > data_.size() || len > data_.size() - offset) return false;
    std::memcpy(out, data_.data() + offset, len);
    return true;
  }
  int reads = 0;

 private:
  Bytes data_;
};

struct Out {
  Bytes b;
  void u8(const uint32_t v) { b.push_back(static_cast<uint8_t>(v)); }
  void u16(const uint32_t v) {
    u8(v >> 8);
    u8(v);
  }
  void u32(const uint32_t v) {
    u16(v >> 16);
    u16(v);
  }
  void u64(const uint64_t v) {
    u32(static_cast<uint32_t>(v >> 32));
    u32(static_cast<uint32_t>(v));
  }
  void str(const char* s) { b.insert(b.end(), s, s + std::strlen(s)); }
  void add(const Bytes& more) { b.insert(b.end(), more.begin(), more.end()); }
};

Bytes box(const char* type, const Bytes& body) {
  Out o;
  o.u32(static_cast<uint32_t>(8 + body.size()));
  o.str(type);
  o.add(body);
  return o.b;
}

Bytes ascLc(const uint32_t sfi, const uint32_t ch) {
  BitWriter w;
  w.put(2, 5);
  w.put(sfi, 4);
  w.put(ch, 4);
  w.put(0, 3);
  return w.out;
}

struct Mp4 {
  std::vector<uint16_t> sizes = std::vector<uint16_t>(50, 0);
  std::vector<uint32_t> perChunk = {7, 7, 7, 7, 7, 7, 8};  // samples in each chunk
  Bytes asc = ascLc(4, 2);
  uint8_t oti = 0x40;
  const char* entry = "mp4a";
  uint16_t soundVersion = 0;
  bool isoVersion1 = false;  // AudioSampleEntryV1: an entry of version 1 without QuickTime's fields, in a stsd of version 1
  bool wave = false;
  bool co64 = false;
  bool moovFirst = true;
  bool fixedSize = false;
  bool moof = false;
  bool textTrackFirst = false;
  bool badTrackFirst = false;  // an AAC track without sample sizes, 999 s long
  bool noMdhd = false;
  uint32_t avg = 96000, max = 128000;
  uint32_t timescale = 44100;

  Mp4() {
    for (size_t i = 0; i < sizes.size(); ++i) sizes[i] = static_cast<uint16_t>(100 + (i * 37) % 300);
  }
  Bytes unit(const size_t i) const { return unitOf(fixedSize ? 200 : sizes[i], static_cast<uint32_t>(i)); }

  Bytes esds() const {
    Out dsi;
    dsi.u8(0x05);
    dsi.u8(static_cast<uint32_t>(asc.size()));
    dsi.add(asc);
    Out dcd;
    dcd.u8(0x04);
    dcd.u8(static_cast<uint32_t>(13 + dsi.b.size()));
    dcd.u8(oti);
    dcd.u8(0x15);
    dcd.u8(0);
    dcd.u16(0);
    dcd.u32(max);
    dcd.u32(avg);
    dcd.add(dsi.b);
    Out es;
    es.u8(0x03);
    es.u8(0x80);  // a length in two bytes, as some muxers write it
    es.u8(static_cast<uint32_t>(3 + dcd.b.size()));
    es.u16(1);
    es.u8(0);
    es.add(dcd.b);
    es.u8(0x06);
    es.u8(1);
    es.u8(2);  // SLConfigDescriptor
    Out o;
    o.u32(0);
    o.add(es.b);
    return box("esds", o.b);
  }

  Bytes trak(const std::vector<uint64_t>& offsets) const {
    Out se;
    se.u32(0);
    se.u16(0);
    se.u16(1);
    se.u16(soundVersion);
    se.u16(0);
    se.u32(0);
    se.u16(2);
    se.u16(16);
    se.u16(0);
    se.u16(0);
    se.u32(44100u << 16);
    if (soundVersion == 1 && !isoVersion1) se.add(Bytes(16, 0));
    if (soundVersion == 2) se.add(Bytes(36, 0));
    se.add(wave ? box("wave", box("frma", {'m', 'p', '4', 'a'}) + esds()) : esds());
    Out stsd;
    stsd.u32(isoVersion1 ? 0x01000000u : 0);
    stsd.u32(1);
    stsd.add(box(entry, se.b));
    Out stsz;
    stsz.u32(0);
    stsz.u32(fixedSize ? 200 : 0);
    stsz.u32(static_cast<uint32_t>(sizes.size()));
    if (!fixedSize)
      for (const auto s : sizes) stsz.u32(s);
    // Chunks of the same length share an stsc entry.
    Out stsc;
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    for (size_t i = 0; i < perChunk.size(); ++i)
      if (runs.empty() || runs.back().second != perChunk[i])
        runs.push_back({static_cast<uint32_t>(i + 1), perChunk[i]});
    stsc.u32(0);
    stsc.u32(static_cast<uint32_t>(runs.size()));
    for (const auto& r : runs) {
      stsc.u32(r.first);
      stsc.u32(r.second);
      stsc.u32(1);
    }
    Out stco;
    stco.u32(0);
    stco.u32(static_cast<uint32_t>(offsets.size()));
    for (const auto off : offsets) co64 ? stco.u64(off) : stco.u32(static_cast<uint32_t>(off));
    Out stts;
    stts.u32(0);
    stts.u32(1);
    stts.u32(static_cast<uint32_t>(sizes.size()));
    stts.u32(1024);
    const Bytes stbl = box("stbl", box("stsd", stsd.b) + box("stts", stts.b) + box("stsc", stsc.b) +
                                       box("stsz", stsz.b) + box(co64 ? "co64" : "stco", stco.b));
    Out mdhd;
    mdhd.u32(0);
    mdhd.u32(0);
    mdhd.u32(0);
    mdhd.u32(timescale);
    mdhd.u32(static_cast<uint32_t>(sizes.size() * 1024));
    mdhd.u32(0);
    Out hdlr;
    hdlr.u32(0);
    hdlr.u32(0);
    hdlr.str("soun");
    hdlr.add(Bytes(13, 0));
    return box("trak", box("mdia", (noMdhd ? Bytes() : box("mdhd", mdhd.b)) + box("hdlr", hdlr.b) + box("minf", stbl)));
  }

  Bytes badTrak() const {
    Mp4 bad;
    bad.sizes.clear();
    bad.timescale = 1;
    bad.avg = 320000;
    Bytes t = bad.trak({0});
    const char name[] = "mdhd";
    const auto at = std::search(t.begin(), t.end(), name, name + 4);
    at[4 + 12 + 3] = 1;    // timescale 1
    at[4 + 16 + 2] = 999 >> 8;
    at[4 + 16 + 3] = 999 & 0xFF;
    return t;
  }

  Bytes textTrak() const {
    Out hdlr;
    hdlr.u32(0);
    hdlr.u32(0);
    hdlr.str("text");
    hdlr.add(Bytes(13, 0));
    return box("trak", box("mdia", box("hdlr", hdlr.b)));
  }

  Bytes build() const {
    Out data;
    std::vector<uint64_t> rel;  // chunk offsets inside mdat's payload
    size_t i = 0;
    for (const uint32_t n : perChunk) {
      rel.push_back(data.b.size());
      data.u8(0xEE);  // a byte between chunks, which only the offsets skip
      rel.back() += 1;
      for (uint32_t k = 0; k < n; ++k) data.add(unit(i++));
    }
    const Bytes ftyp = box("ftyp", {'M', '4', 'A', ' ', 0, 0, 0, 0});
    auto moovFor = [&](const uint64_t base) {
      std::vector<uint64_t> abs;
      for (const auto r : rel) abs.push_back(base + r);
      Bytes inner = textTrackFirst ? textTrak() : badTrackFirst ? badTrak() : Bytes();
      inner = inner + trak(abs);
      if (moof) inner = inner + box("mvex", {});
      return box("moov", inner);
    };
    const Bytes mdat = box("mdat", data.b);
    Bytes out = ftyp;
    if (moovFirst) {
      const size_t moovSize = moovFor(0).size();
      out = out + moovFor(ftyp.size() + moovSize + 8) + mdat;
    } else {
      out = out + mdat + moovFor(ftyp.size() + 8);
    }
    return out;
  }
};

void expectAllUnits(const Mp4& m, aacdemux::Demuxer& d) {
  uint8_t buf[1536];
  for (size_t i = 0; i < m.sizes.size(); ++i) {
    const int n = d.next(buf, sizeof(buf));
    ASSERT_GT(n, 0) << "unit " << i;
    const Bytes want = m.unit(i);
    ASSERT_EQ(static_cast<size_t>(n), want.size()) << "unit " << i;
    EXPECT_TRUE(std::equal(want.begin(), want.end(), buf)) << "unit " << i;
  }
  EXPECT_EQ(d.next(buf, sizeof(buf)), 0);
  EXPECT_EQ(d.unitsRead(), m.sizes.size());
}

TEST(Demux, Mp4Variants) {
  for (int variant = 0; variant < 8; ++variant) {
    Mp4 m;
    m.moovFirst = variant & 1;
    m.co64 = variant & 2;
    m.fixedSize = variant & 4;
    MemReader r(m.build());
    aacdemux::Demuxer d;
    ASSERT_EQ(d.open(r), aacdemux::Error::None) << "variant " << variant;
    EXPECT_EQ(d.info().sampleRate, 44100u);
    EXPECT_EQ(d.info().channels, 2);
    EXPECT_EQ(d.info().units, 50u);
    EXPECT_EQ(d.info().avgBitrate, 96000u);
    EXPECT_EQ(d.info().maxBitrate, 128000u);
    EXPECT_EQ(d.info().durationMs, 50u * 1024u * 1000u / 44100u);
    EXPECT_FALSE(d.info().sbr);
    expectAllUnits(m, d);
  }
}

TEST(Demux, LongTablesGoThroughTheCaches) {
  Mp4 m;
  m.sizes.assign(1000, 0);
  for (size_t i = 0; i < m.sizes.size(); ++i) m.sizes[i] = static_cast<uint16_t>(50 + (i * 131) % 1400);
  m.perChunk.assign(40, 25);  // 40 chunks of 25: past the 16-entry chunk cache and the 128-entry size cache
  m.perChunk[3] = 20;
  m.perChunk[4] = 30;
  MemReader r(m.build());
  aacdemux::Demuxer d;
  ASSERT_EQ(d.open(r), aacdemux::Error::None);
  expectAllUnits(m, d);
  // About one table read per unit for the data, and a few for the tables: never the whole table at once.
  EXPECT_LT(r.reads, 1000 + 100);
}

TEST(Demux, QuickTimeAndOtherLayouts) {
  for (const uint16_t version : {1, 2}) {
    Mp4 m;
    m.soundVersion = version;
    m.wave = version == 2;
    m.textTrackFirst = true;
    MemReader r(m.build());
    aacdemux::Demuxer d;
    ASSERT_EQ(d.open(r), aacdemux::Error::None) << "version " << version;
    expectAllUnits(m, d);
  }
}

TEST(Demux, HeAacPlaysItsLcCore) {
  // Explicit hierarchical signalling: object type 5, the core at 22.05 kHz, the output at 44.1 kHz.
  BitWriter w;
  w.put(5, 5);
  w.put(7, 4);  // 22050
  w.put(2, 4);
  w.put(4, 4);  // extension: 44100
  w.put(2, 5);  // core AAC-LC
  w.put(0, 3);
  Mp4 m;
  m.asc = w.out;
  MemReader r(m.build());
  aacdemux::Demuxer d;
  ASSERT_EQ(d.open(r), aacdemux::Error::None);
  EXPECT_EQ(d.info().sampleRate, 22050u);
  EXPECT_EQ(d.info().outputRate, 44100u);
  EXPECT_TRUE(d.info().sbr);
  EXPECT_EQ(d.info().objectType, 5);

  // HE-AAC v2: the core is mono.
  BitWriter v2;
  v2.put(29, 5);
  v2.put(6, 4);
  v2.put(2, 4);
  v2.put(3, 4);
  v2.put(2, 5);
  v2.put(0, 3);
  m.asc = v2.out;
  MemReader r2(m.build());
  ASSERT_EQ(d.open(r2), aacdemux::Error::None);
  EXPECT_EQ(d.info().sampleRate, 24000u);
  EXPECT_EQ(d.info().channels, 1);

  // Backward-compatible signalling after an LC config: sync 0x2B7, SBR, 0x548, PS.
  BitWriter bc;
  bc.put(2, 5);
  bc.put(6, 4);
  bc.put(1, 4);
  bc.put(0, 3);
  bc.put(0x2B7, 11);
  bc.put(5, 5);
  bc.put(1, 1);
  bc.put(3, 4);
  bc.put(0x548, 11);
  bc.put(1, 1);
  m.asc = bc.out;
  MemReader r3(m.build());
  ASSERT_EQ(d.open(r3), aacdemux::Error::None);
  EXPECT_TRUE(d.info().sbr);
  EXPECT_EQ(d.info().sampleRate, 24000u);
  EXPECT_EQ(d.info().outputRate, 48000u);
  EXPECT_EQ(d.info().channels, 1);
}

TEST(Demux, Refusals) {
  auto openWith = [](const Mp4& m) {
    MemReader r(m.build());
    aacdemux::Demuxer d;
    return d.open(r);
  };
  Mp4 m;
  m.entry = "enca";
  EXPECT_EQ(openWith(m), aacdemux::Error::Encrypted);
  m = Mp4();
  m.entry = "alac";
  EXPECT_EQ(openWith(m), aacdemux::Error::NotAac);
  m = Mp4();
  m.moof = true;
  EXPECT_EQ(openWith(m), aacdemux::Error::Fragmented);
  m = Mp4();
  m.asc = ascLc(4, 6);
  EXPECT_EQ(openWith(m), aacdemux::Error::Unsupported);  // 5.1
  m = Mp4();
  BitWriter main;
  main.put(1, 5);
  main.put(4, 4);
  main.put(2, 4);
  main.put(0, 3);
  m.asc = main.out;
  EXPECT_EQ(openWith(m), aacdemux::Error::Unsupported);  // AAC Main
  m = Mp4();
  BitWriter frames960;
  frames960.put(2, 5);
  frames960.put(4, 4);
  frames960.put(2, 4);
  frames960.put(4, 3);
  m.asc = frames960.out;
  EXPECT_EQ(openWith(m), aacdemux::Error::Unsupported);
  m = Mp4();
  m.oti = 0x6B;  // MP3 in MP4
  EXPECT_EQ(openWith(m), aacdemux::Error::NotAac);

  m = Mp4();
  BitWriter ps51;  // HE-AAC v2 with a 5.1 core
  ps51.put(29, 5);
  ps51.put(6, 4);
  ps51.put(6, 4);
  ps51.put(3, 4);
  ps51.put(2, 5);
  ps51.put(0, 3);
  m.asc = ps51.out;
  EXPECT_EQ(openWith(m), aacdemux::Error::Unsupported);
  m = Mp4();
  BitWriter cut;  // HE-AAC whose core's config ends a bit early
  cut.put(5, 5);
  cut.put(7, 4);
  cut.put(2, 4);
  cut.put(4, 4);
  cut.put(2, 5);
  cut.put(0, 2);
  m.asc = cut.out;
  EXPECT_EQ(openWith(m), aacdemux::Error::BadTable);

  MemReader junk(Bytes(64, 0x11));
  aacdemux::Demuxer d;
  EXPECT_EQ(d.open(junk), aacdemux::Error::NotAac);
  MemReader tooShort(Bytes(3, 0));
  EXPECT_EQ(d.open(tooShort), aacdemux::Error::Io);
  EXPECT_EQ(d.error(), aacdemux::Error::Io);
}

TEST(Demux, NothingOfATrackThatDidNotDo) {
  Mp4 m;
  m.badTrackFirst = true;
  m.noMdhd = true;
  m.avg = 0;
  MemReader r(m.build());
  aacdemux::Demuxer d;
  ASSERT_EQ(d.open(r), aacdemux::Error::None);
  EXPECT_EQ(d.info().durationMs, 50u * 1024000u / 44100u);
  expectAllUnits(m, d);
}

TEST(Demux, IsoVersion1Entry) {
  Mp4 m;
  m.soundVersion = 1;
  m.isoVersion1 = true;
  MemReader r(m.build());
  aacdemux::Demuxer d;
  ASSERT_EQ(d.open(r), aacdemux::Error::None);
  expectAllUnits(m, d);
}

Bytes adtsFrame(const Bytes& unit, const bool crc, const uint32_t sfi = 4, const uint32_t ch = 2) {
  const uint32_t head = crc ? 9 : 7;
  const uint32_t len = static_cast<uint32_t>(unit.size()) + head;
  BitWriter w;
  w.put(0xFFF, 12);
  w.put(0, 1);  // MPEG-4
  w.put(0, 2);
  w.put(crc ? 0 : 1, 1);
  w.put(1, 2);  // AAC-LC
  w.put(sfi, 4);
  w.put(0, 1);
  w.put(ch, 3);
  w.put(0, 4);
  w.put(len, 13);
  w.put(0x7FF, 11);
  w.put(0, 2);
  if (crc) w.put(0xBEEF, 16);
  return w.out + unit;
}

TEST(Demux, Adts) {
  for (const bool crc : {false, true}) {
    Bytes file = {'I', 'D', '3', 4, 0, 0, 0, 0, 0, 20};
    file.insert(file.end(), 20, 0);
    std::vector<Bytes> units;
    for (uint32_t i = 0; i < 100; ++i) {
      units.push_back(unitOf(150 + (i * 53) % 400, i));
      file = file + adtsFrame(units.back(), crc);
    }
    file = file + Bytes{'T', 'A', 'G'} + Bytes(125, 0);  // ID3v1 at the end
    MemReader r(file);
    aacdemux::Demuxer d;
    ASSERT_EQ(d.open(r), aacdemux::Error::None);
    EXPECT_EQ(d.info().sampleRate, 44100u);
    EXPECT_EQ(d.info().channels, 2);
    EXPECT_GT(d.info().avgBitrate, 0u);
    EXPECT_GT(d.info().durationMs, 0u);
    uint8_t buf[1536];
    for (const auto& u : units) {
      const int n = d.next(buf, sizeof(buf));
      ASSERT_EQ(n, static_cast<int>(u.size()));
      EXPECT_TRUE(std::equal(u.begin(), u.end(), buf));
    }
    EXPECT_EQ(d.next(buf, sizeof(buf)), 0);
  }
  for (uint32_t len = 0; len <= 9; ++len) {  // no longer than the header with its CRC
    Bytes f = adtsFrame(unitOf(20, 1), true);
    f[3] = static_cast<uint8_t>(f[3] & 0xFC);
    f[4] = static_cast<uint8_t>(len >> 3);
    f[5] = static_cast<uint8_t>((f[5] & 0x1F) | len << 5);
    MemReader cut(f);
    aacdemux::Demuxer e;
    EXPECT_EQ(e.open(cut), aacdemux::Error::BadTable);
  }
  Bytes main = adtsFrame(unitOf(100, 1), false);
  main[2] = static_cast<uint8_t>(main[2] & 0x3F);  // profile 0: AAC Main
  MemReader r(main);
  aacdemux::Demuxer d;
  EXPECT_EQ(d.open(r), aacdemux::Error::Unsupported);
}

// The player keeps one demuxer for track after track: open() must forget all of the last one, caches included.
TEST(Demux, ReopenedForTrackAfterTrack) {
  Mp4 longOne;
  longOne.sizes.assign(600, 0);
  for (size_t i = 0; i < longOne.sizes.size(); ++i) longOne.sizes[i] = static_cast<uint16_t>(60 + (i * 97) % 900);
  longOne.perChunk.assign(30, 20);
  MemReader longFile(longOne.build());
  Mp4 fixed;
  fixed.fixedSize = true;
  fixed.co64 = true;
  MemReader fixedFile(fixed.build());
  Bytes adts;
  std::vector<Bytes> units;
  for (uint32_t i = 0; i < 40; ++i) {
    units.push_back(unitOf(120 + (i * 31) % 300, i));
    adts = adts + adtsFrame(units.back(), true, 3, 1);
  }
  MemReader adtsFile(adts);

  aacdemux::Demuxer d;
  uint8_t buf[1536];
  ASSERT_EQ(d.open(longFile), aacdemux::Error::None);
  for (int i = 0; i < 300; ++i) ASSERT_GT(d.next(buf, sizeof(buf)), 0);  // left part-way, caches full
  ASSERT_EQ(d.open(adtsFile), aacdemux::Error::None);
  EXPECT_EQ(d.info().sampleRate, 48000u);
  EXPECT_EQ(d.info().channels, 1);
  EXPECT_EQ(d.info().units, 0u);
  for (const auto& u : units) {
    const int n = d.next(buf, sizeof(buf));
    ASSERT_EQ(n, static_cast<int>(u.size()));
    EXPECT_TRUE(std::equal(u.begin(), u.end(), buf));
  }
  EXPECT_EQ(d.next(buf, sizeof(buf)), 0);
  ASSERT_EQ(d.open(fixedFile), aacdemux::Error::None);
  EXPECT_EQ(d.info().units, 50u);
  expectAllUnits(fixed, d);
  ASSERT_EQ(d.open(longFile), aacdemux::Error::None);
  EXPECT_EQ(d.info().channels, 2);
  expectAllUnits(longOne, d);
}

// ---- Real files (optional): AAC_DEMUX_IN names files, AAC_DEMUX_OUT a folder for what they make ----
//
// For each file: <name>.loas, the units as the headphones would get them (media packets put back together, LATM in a
// LOAS stream), which `ffmpeg -f loas -i <name>.loas` decodes. Compared with decoding the file itself, that checks the
// demuxer and the packer end to end.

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

class FileReader : public aacdemux::Reader {
 public:
  explicit FileReader(FILE* f) : f_(f) {
    std::fseek(f_, 0, SEEK_END);
    size_ = static_cast<uint64_t>(std::ftell(f_));
  }
  uint64_t size() override { return size_; }
  bool readAt(const uint64_t offset, void* out, const size_t len) override {
    return std::fseek(f_, static_cast<long>(offset), SEEK_SET) == 0 && std::fread(out, 1, len, f_) == len;
  }

 private:
  FILE* f_;
  uint64_t size_ = 0;
};

TEST(RealFiles, LoasFromFiles) {
  const char* in = std::getenv("AAC_DEMUX_IN");
  const char* outDir = std::getenv("AAC_DEMUX_OUT");
  if (!in || !outDir) return;
  std::string list(in);
  size_t start = 0;
  while (start < list.size()) {
    size_t end = list.find(':', start);
    if (end == std::string::npos) end = list.size();
    const std::string path = list.substr(start, end - start);
    start = end + 1;
    FILE* f = std::fopen(path.c_str(), "rb");
    ASSERT_NE(f, nullptr) << path;
    FileReader r(f);
    aacdemux::Demuxer d;
    const aacdemux::Error err = d.open(r);
    const std::string name = path.substr(path.find_last_of('/') + 1);
    std::printf("%s: error %d, %u Hz (out %u), %u ch, aot %u, sbr %d, avg %u, max %u, %u units, %u ms\n", name.c_str(),
                static_cast<int>(err), d.info().sampleRate, d.info().outputRate, d.info().channels, d.info().objectType,
                d.info().sbr, d.info().avgBitrate, d.info().maxBitrate, d.info().units, d.info().durationMs);
    if (err != aacdemux::Error::None) {
      std::fclose(f);
      continue;
    }
    btc_aac_tx_t t;
    ASSERT_TRUE(btc_aac_tx_init(&t, d.info().sampleRate, d.info().channels, 672, BTC_MEDIA_PKT_MAX));
    btc_media_queue_t q;
    btc_media_queue_reset(&q);
    FILE* out = std::fopen((std::string(outDir) + "/" + name + ".loas").c_str(), "wb");
    ASSERT_NE(out, nullptr);
    uint8_t unit[1536];
    uint32_t units = 0, packets = 0;
    for (int n; (n = d.next(unit, sizeof(unit))) > 0; ++units) {
      ASSERT_TRUE(btc_aac_tx_queue(&t, &q, unit, static_cast<uint16_t>(n), nullptr, 0));
      Bytes el;
      for (const Packet& p : drain(q)) {
        el.insert(el.end(), p.payload.begin(), p.payload.end());
        ++packets;
      }
      const uint8_t sync[3] = {0x56, static_cast<uint8_t>(0xE0 | (el.size() >> 8)), static_cast<uint8_t>(el.size())};
      std::fwrite(sync, 1, 3, out);
      std::fwrite(el.data(), 1, el.size(), out);
    }
    EXPECT_EQ(d.error(), aacdemux::Error::None) << name;
    std::printf("%s: %u units, %u packets, %u split, largest %u\n", name.c_str(), units, packets, t.units_split,
                t.largest);
    std::fclose(out);
    std::fclose(f);
  }
}

}  // namespace

int main() { return runTests(); }
