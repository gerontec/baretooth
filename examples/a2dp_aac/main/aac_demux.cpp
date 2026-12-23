/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
#include "aac_demux.h"

#include <cstring>

namespace aacdemux {
namespace {

// The longest AAC-LC access unit: 6144 bits for each of two channels (ISO/IEC 14496-3, 4.5.3.2).
constexpr uint32_t UNIT_MAX = 1536;
// Sampling frequency index (ISO/IEC 14496-3, Table 1.18).
constexpr uint32_t RATES[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                22050, 16000, 12000, 11025, 8000,  7350};
// Box nesting the walk follows at most; boxes past the file's end or under 8 bytes end it.
constexpr int MAX_BOXES = 4096;
// ADTS frames read at open() for the bit rate.
constexpr int ADTS_PROBE_FRAMES = 64;

constexpr uint32_t fourcc(const char (&s)[5]) {
  return static_cast<uint32_t>(static_cast<uint8_t>(s[0])) << 24 |
         static_cast<uint32_t>(static_cast<uint8_t>(s[1])) << 16 |
         static_cast<uint32_t>(static_cast<uint8_t>(s[2])) << 8 | static_cast<uint8_t>(s[3]);
}

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 |
         p[3];
}
uint64_t be64(const uint8_t* p) { return static_cast<uint64_t>(be32(p)) << 32 | be32(p + 4); }

uint32_t rateOf(const uint32_t index) { return index < 13 ? RATES[index] : 0; }

// A box: its type, where its payload starts and where the next box starts.
struct Box {
  uint32_t type = 0;
  uint64_t body = 0;
  uint64_t end = 0;
};

bool readBox(Reader& r, const uint64_t pos, const uint64_t limit, Box& box) {
  uint8_t h[16];
  if (pos + 8 > limit || !r.readAt(pos, h, 8)) return false;
  uint64_t size = be32(h);
  box.type = be32(h + 4);
  box.body = pos + 8;
  if (size == 1) {
    if (pos + 16 > limit || !r.readAt(pos + 8, h + 8, 8)) return false;
    size = be64(h + 8);
    box.body = pos + 16;
  } else if (size == 0) {
    size = limit - pos;  // to the end of the file (or of the parent)
  }
  if (size < box.body - pos || size > limit - pos) return false;
  box.end = pos + size;
  return true;
}

// The first child of type `type` in [pos, end).
bool findBox(Reader& r, uint64_t pos, const uint64_t end, const uint32_t type, Box& found) {
  for (int n = 0; n < MAX_BOXES; ++n) {
    Box box;
    if (!readBox(r, pos, end, box)) return false;
    if (box.type == type) {
      found = box;
      return true;
    }
    pos = box.end;
  }
  return false;
}

// Bits of an AudioSpecificConfig, most significant first; reads past the end give zeros and clear `ok`.
struct Bits {
  const uint8_t* p;
  size_t bits;
  size_t at = 0;
  bool ok = true;

  uint32_t get(const int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; ++i) {
      uint32_t bit = 0;
      if (at < bits) {
        bit = (p[at >> 3] >> (7 - (at & 7))) & 1u;
      } else {
        ok = false;
      }
      v = v << 1 | bit;
      ++at;
    }
    return v;
  }
  size_t left() const { return at < bits ? bits - at : 0; }
};

uint32_t objectType(Bits& b) {
  const uint32_t aot = b.get(5);
  return aot == 31 ? 32 + b.get(6) : aot;
}

uint32_t rateField(Bits& b) {
  const uint32_t index = b.get(4);
  return index == 15 ? b.get(24) : rateOf(index);
}

// One descriptor's tag and length (ISO/IEC 14496-1, 8.3.3: up to four bytes of seven bits).
bool descriptor(const uint8_t* b, const size_t n, size_t& i, uint8_t& tag, size_t& len) {
  if (i >= n) return false;
  tag = b[i++];
  len = 0;
  for (int k = 0; k < 4; ++k) {
    if (i >= n) return false;
    const uint8_t c = b[i++];
    len = len << 7 | (c & 0x7Fu);
    if (!(c & 0x80u)) break;
  }
  return true;
}

}  // namespace

// Every field to its start, one by one: `*this = Demuxer()` would build a whole Demuxer, caches and all (about
// 0.8 KB), on the caller's stack. The caches keep their bytes; sizeBase_ and chunkBase_ mark them empty.
void Demuxer::reset() {
  reader_ = nullptr;
  info_ = Info();
  error_ = Error::None;
  adts_ = false;
  unit_ = 0;
  stsz_ = 0;
  fixedSize_ = 0;
  stco_ = 0;
  co64_ = false;
  chunks_ = 0;
  stsc_ = 0;
  stscEntries_ = 0;
  stscIndex_ = 0;
  perChunk_ = 0;
  nextFirst_ = 0;
  chunk_ = 0;
  inChunk_ = 0;
  pos_ = 0;
  sizeBase_ = UINT32_MAX;
  chunkBase_ = UINT32_MAX;
  memset(adtsHead_, 0, sizeof(adtsHead_));
}

Error Demuxer::open(Reader& reader) {
  reset();
  reader_ = &reader;
  uint8_t head[10];
  const uint64_t size = reader.size();
  if (size < 10 || !reader.readAt(0, head, sizeof(head))) return error_ = Error::Io;
  const uint32_t second = be32(head + 4);
  bool ok = false;
  if (second == fourcc("ftyp") || second == fourcc("moov") || second == fourcc("mdat") || second == fourcc("free") ||
      second == fourcc("skip") || second == fourcc("wide")) {
    ok = openMp4();
  } else if (head[0] == 'I' && head[1] == 'D' && head[2] == '3') {
    // An ID3v2 tag before the frames: ten bytes, the size in four 7-bit bytes, ten more with a footer.
    const uint64_t tag = 10u +
                         (static_cast<uint64_t>(head[6] & 0x7F) << 21 | (head[7] & 0x7F) << 14 | (head[8] & 0x7F) << 7 |
                          (head[9] & 0x7F)) +
                         ((head[5] & 0x10) ? 10u : 0u);
    ok = openAdts(tag);
  } else if (head[0] == 0xFF && (head[1] & 0xF6) == 0xF0) {
    ok = openAdts(0);
  } else {
    error_ = Error::NotAac;
  }
  if (!ok && error_ == Error::None) error_ = Error::NotAac;
  return ok ? Error::None : error_;
}

bool Demuxer::openMp4() {
  Reader& r = *reader_;
  const uint64_t size = r.size();
  Box moov;
  bool haveMoov = false;
  uint64_t mdatBytes = 0;
  uint64_t pos = 0;
  for (int n = 0; n < MAX_BOXES && pos + 8 <= size; ++n) {
    Box box;
    if (!readBox(r, pos, size, box)) break;  // trailing bytes that are no box
    if (box.type == fourcc("moof")) return fail(Error::Fragmented);
    if (box.type == fourcc("moov") && !haveMoov) {
      moov = box;
      haveMoov = true;
    } else if (box.type == fourcc("mdat")) {
      mdatBytes += box.end - box.body;
    }
    pos = box.end;
  }
  if (!haveMoov) return fail(Error::NotAac);
  Box mvex;
  if (findBox(r, moov.body, moov.end, fourcc("mvex"), mvex)) return fail(Error::Fragmented);

  // The first sound track with AAC in it; otherwise the reason the sound tracks did not do.
  pos = moov.body;
  bool found = false;
  Error why = Error::NotAac;
  for (int n = 0; n < MAX_BOXES && !found; ++n) {
    Box trak;
    if (!findBox(r, pos, moov.end, fourcc("trak"), trak)) break;
    error_ = Error::None;
    info_ = Info();  // nothing of a track that did not do
    found = parseTrak(trak.body, trak.end);
    if (!found && error_ != Error::None && error_ != Error::NotAac) why = error_;
    pos = trak.end;
  }
  error_ = Error::None;
  if (!found) return fail(why);
  if (!loadStsc(0)) return false;
  if (info_.avgBitrate == 0 && info_.durationMs > 0) {
    info_.avgBitrate = static_cast<uint32_t>(mdatBytes * 8000u / info_.durationMs);
  }
  return true;
}

bool Demuxer::parseTrak(const uint64_t pos, const uint64_t end) {
  Reader& r = *reader_;
  Box mdia, hdlr, mdhd, minf, stbl, box;
  if (!findBox(r, pos, end, fourcc("mdia"), mdia) || !findBox(r, mdia.body, mdia.end, fourcc("hdlr"), hdlr)) {
    return false;
  }
  uint8_t b[32];
  if (hdlr.end - hdlr.body < 12 || !r.readAt(hdlr.body, b, 12)) return fail(Error::Io);
  if (be32(b + 8) != fourcc("soun")) return false;
  if (!findBox(r, mdia.body, mdia.end, fourcc("minf"), minf) ||
      !findBox(r, minf.body, minf.end, fourcc("stbl"), stbl)) {
    return fail(Error::BadTable);
  }
  if (!findBox(r, stbl.body, stbl.end, fourcc("stsd"), box) || !parseStsd(box.body, box.end)) {
    return false;
  }

  // Duration from the media header: version 0 has 32-bit times, version 1 64-bit.
  if (findBox(r, mdia.body, mdia.end, fourcc("mdhd"), mdhd) && r.readAt(mdhd.body, b, 1)) {
    const bool v1 = b[0] == 1;
    if (mdhd.end - mdhd.body >= (v1 ? 32u : 20u) && r.readAt(mdhd.body, b, v1 ? 32 : 20)) {
      const uint32_t timescale = be32(b + (v1 ? 20 : 12));
      const uint64_t duration = v1 ? be64(b + 24) : be32(b + 16);
      if (timescale != 0) info_.durationMs = static_cast<uint32_t>(duration * 1000u / timescale);
    }
  }

  // Sample sizes: one for all, or a table.
  if (findBox(r, stbl.body, stbl.end, fourcc("stz2"), box)) return fail(Error::Unsupported);
  if (!findBox(r, stbl.body, stbl.end, fourcc("stsz"), box) || box.end - box.body < 12 || !r.readAt(box.body, b, 12)) {
    return fail(Error::BadTable);
  }
  fixedSize_ = be32(b + 4);
  info_.units = be32(b + 8);
  stsz_ = fixedSize_ ? 0 : box.body + 12;
  if (info_.units == 0 || (!fixedSize_ && box.end - stsz_ < 4ull * info_.units)) return fail(Error::BadTable);

  // Chunk offsets, 32 or 64 bits.
  co64_ = !findBox(r, stbl.body, stbl.end, fourcc("stco"), box);
  if (co64_ && !findBox(r, stbl.body, stbl.end, fourcc("co64"), box)) return fail(Error::BadTable);
  if (box.end - box.body < 8 || !r.readAt(box.body, b, 8)) return fail(Error::BadTable);
  chunks_ = be32(b + 4);
  stco_ = box.body + 8;
  if (chunks_ == 0 || box.end - stco_ < (co64_ ? 8ull : 4ull) * chunks_) return fail(Error::BadTable);

  // Samples per chunk.
  if (!findBox(r, stbl.body, stbl.end, fourcc("stsc"), box) || box.end - box.body < 8 || !r.readAt(box.body, b, 8)) {
    return fail(Error::BadTable);
  }
  stscEntries_ = be32(b + 4);
  stsc_ = box.body + 8;
  if (stscEntries_ == 0 || box.end - stsc_ < 12ull * stscEntries_) return fail(Error::BadTable);

  if (info_.durationMs == 0 && info_.sampleRate != 0) {
    info_.durationMs = static_cast<uint32_t>(static_cast<uint64_t>(info_.units) * 1024000u / info_.sampleRate);
  }
  return true;
}

bool Demuxer::parseStsd(const uint64_t pos, const uint64_t end) {
  Reader& r = *reader_;
  uint8_t b[36];
  // Version and flags, the entry count, then the first entry: an AudioSampleEntry (ISO/IEC 14496-12, 12.2.3), whose
  // QuickTime sound description version 1 and 2 forms are 16 and 36 bytes longer. In a box of version 1 the entry's
  // version 1 is ISO's own (AudioSampleEntryV1), which is no longer than version 0.
  uint8_t boxVersion = 0;
  if (end - pos < 8 + 36 || !r.readAt(pos, &boxVersion, 1) || !r.readAt(pos + 8, b, 36)) return fail(Error::NotAac);
  const uint32_t type = be32(b + 4);
  if (type == fourcc("enca") || type == fourcc("drms")) return fail(Error::Encrypted);
  if (type != fourcc("mp4a")) return fail(Error::NotAac);
  const uint64_t entry = pos + 8;
  const uint64_t entryEnd = entry + be32(b);
  if (entryEnd > end) return fail(Error::BadTable);
  const uint16_t version = be16(b + 16);
  const uint64_t children = entry + (version == 1 && boxVersion == 0 ? 52 : (version == 2 ? 72 : 36));
  if (children > entryEnd) return fail(Error::BadTable);

  Box box;
  if (findBox(r, children, entryEnd, fourcc("esds"), box)) return parseEsds(box.body, box.end);
  Box wave;
  if (findBox(r, children, entryEnd, fourcc("wave"), wave) && findBox(r, wave.body, wave.end, fourcc("esds"), box)) {
    return parseEsds(box.body, box.end);
  }
  return fail(Error::NotAac);
}

bool Demuxer::parseEsds(const uint64_t pos, const uint64_t end) {
  // Version and flags, then ES_Descriptor > DecoderConfigDescriptor > DecoderSpecificInfo (the AudioSpecificConfig).
  uint8_t b[128];
  const size_t n = static_cast<size_t>(end - pos < sizeof(b) ? end - pos : sizeof(b));
  if (n < 4 || !reader_->readAt(pos, b, n)) return fail(Error::Io);
  size_t i = 4;
  uint8_t oti = 0;
  const uint8_t* asc = nullptr;
  size_t ascLen = 0;
  uint8_t tag = 0;
  size_t len = 0;
  while (descriptor(b, n, i, tag, len)) {
    if (tag == 0x03) {  // ES_Descriptor: ES_ID, flags, then what the flags announce
      if (i + 3 > n) break;
      const uint8_t flags = b[i + 2];
      i += 3;
      if (flags & 0x80) i += 2;                       // dependsOn_ES_ID
      if (flags & 0x40) i += 1 + (i < n ? b[i] : 0);  // URL
      if (flags & 0x20) i += 2;                       // OCR_ES_Id
    } else if (tag == 0x04) {                         // DecoderConfigDescriptor
      if (i + 13 > n) break;
      oti = b[i];
      info_.maxBitrate = be32(b + i + 5);
      info_.avgBitrate = be32(b + i + 9);
      i += 13;
    } else if (tag == 0x05) {  // DecoderSpecificInfo
      asc = b + i;
      ascLen = len < n - i ? len : n - i;
      break;
    } else {
      i += len;
    }
  }
  if (oti == 0x66 || oti == 0x68) return fail(Error::Unsupported);  // MPEG-2 AAC Main, SSR
  if (oti != 0x40 && oti != 0x67) return fail(Error::NotAac);       // 0x67: MPEG-2 AAC LC
  if (!asc || ascLen < 2) return fail(Error::NotAac);
  return parseAsc(asc, ascLen);
}

bool Demuxer::parseAsc(const uint8_t* asc, const size_t len) {
  Bits bits{asc, len * 8};
  uint32_t aot = objectType(bits);
  const uint32_t rate = rateField(bits);
  uint32_t channels = bits.get(4);
  uint32_t core = aot;
  uint32_t extRate = 0;
  bool sbr = false, ps = false;
  if (aot == 5 || aot == 29) {  // explicit, hierarchical: the extension's rate, then the core's object type
    sbr = true;
    ps = aot == 29;
    extRate = rateField(bits);
    core = objectType(bits);
  }
  if (core != 2) return fail(Error::Unsupported);  // Main, SSR, LTP, the ER and low-delay types
  // GASpecificConfig: 1024-sample frames only, no core coder.
  if (bits.get(1) != 0 || bits.get(1) != 0) return fail(Error::Unsupported);
  bits.get(1);  // extensionFlag: 0 for AAC-LC
  if (!bits.ok) return fail(Error::BadTable);
  // Backward-compatible explicit signalling after the core's config: sync 0x2B7, SBR (5), then sync 0x548 and PS.
  if (!sbr && bits.left() >= 16 && bits.get(11) == 0x2B7 && objectType(bits) == 5 && bits.get(1) == 1) {
    sbr = true;
    extRate = rateField(bits);
    if (bits.left() >= 12 && bits.get(11) == 0x548) ps = bits.get(1) == 1;
  }
  if (channels < 1 || channels > 2 || rate == 0) return fail(Error::Unsupported);
  if (ps) channels = 1;  // parametric stereo carries a mono core
  info_.sampleRate = rate;
  info_.outputRate = sbr ? (extRate ? extRate : 2 * rate) : rate;
  info_.channels = static_cast<uint8_t>(channels);
  info_.objectType = static_cast<uint8_t>(aot);
  info_.sbr = sbr;
  return true;
}

bool Demuxer::openAdts(const uint64_t start) {
  Reader& r = *reader_;
  const uint64_t size = r.size();
  uint8_t h[7];
  if (start + 7 > size || !r.readAt(start, h, 7)) return fail(Error::Io);
  if (h[0] != 0xFF || (h[1] & 0xF6) != 0xF0) return fail(Error::NotAac);
  if (((h[2] >> 6) & 3) != 1) return fail(Error::Unsupported);  // profile: object type - 1, so 1 is AAC-LC
  const uint32_t rate = rateOf((h[2] >> 2) & 0x0F);
  const uint8_t channels = static_cast<uint8_t>((h[2] & 1) << 2 | h[3] >> 6);
  if (rate == 0 || channels < 1 || channels > 2) return fail(Error::Unsupported);
  adtsHead_[0] = h[0];
  adtsHead_[1] = h[1];
  adtsHead_[2] = static_cast<uint8_t>(h[2] & 0xFD);  // all but the private bit
  adtsHead_[3] = static_cast<uint8_t>(h[3] & 0xC0);
  adts_ = true;

  // The first frames give the bit rate, and the size the duration.
  uint64_t at = start, bytes = 0;
  uint32_t frames = 0, largest = 0;
  for (; frames < ADTS_PROBE_FRAMES && at + 7 <= size && r.readAt(at, h, 7); ++frames) {
    if (h[0] != adtsHead_[0] || h[1] != adtsHead_[1] || (h[2] & 0xFD) != adtsHead_[2] ||
        (h[3] & 0xC0) != adtsHead_[3]) {
      break;
    }
    if ((h[6] & 3) != 0) return fail(Error::Unsupported);  // several raw data blocks in a frame
    const uint32_t frameLen = static_cast<uint32_t>((h[3] & 3) << 11 | h[4] << 3 | h[5] >> 5);
    if (frameLen <= ((h[1] & 1) ? 7u : 9u)) return fail(Error::BadTable);  // the header, with its CRC
    if (frameLen > largest) largest = frameLen;
    bytes += frameLen;
    at += frameLen;
  }
  if (frames == 0) return fail(Error::BadTable);
  info_.sampleRate = rate;
  info_.outputRate = rate;  // SBR in ADTS is implicit: not known without decoding
  info_.channels = channels;
  info_.objectType = 2;
  info_.avgBitrate = static_cast<uint32_t>(bytes * 8u * rate / (1024u * frames));
  info_.maxBitrate = static_cast<uint32_t>(static_cast<uint64_t>(largest) * 8u * rate / 1024u);
  if (info_.avgBitrate != 0) {
    info_.durationMs = static_cast<uint32_t>((size - start) * 8000u / info_.avgBitrate);
  }
  pos_ = start;
  return true;
}

bool Demuxer::sampleSize(const uint32_t index, uint32_t& size) {
  if (stsz_ == 0) {
    size = fixedSize_;
    return true;
  }
  if (sizeBase_ == UINT32_MAX || index < sizeBase_ || index - sizeBase_ >= SIZE_CACHE) {
    const uint32_t n = info_.units - index < SIZE_CACHE ? info_.units - index : SIZE_CACHE;
    if (!reader_->readAt(stsz_ + 4ull * index, sizes_, 4u * n)) return fail(Error::Io);
    auto* raw = reinterpret_cast<uint8_t*>(sizes_);
    for (uint32_t i = 0; i < n; ++i) sizes_[i] = be32(raw + 4 * i);
    sizeBase_ = index;
  }
  size = sizes_[index - sizeBase_];
  return true;
}

bool Demuxer::chunkOffset(const uint32_t index, uint64_t& offset) {
  if (chunkBase_ == UINT32_MAX || index < chunkBase_ || index - chunkBase_ >= CHUNK_CACHE) {
    const uint32_t n = chunks_ - index < CHUNK_CACHE ? chunks_ - index : CHUNK_CACHE;
    const uint32_t width = co64_ ? 8 : 4;
    if (!reader_->readAt(stco_ + static_cast<uint64_t>(width) * index, offsets_, width * n)) return fail(Error::Io);
    auto* raw = reinterpret_cast<uint8_t*>(offsets_);
    // From the last entry down: entry i is read before the 8 bytes at 8 * i overwrite entries i and above.
    for (uint32_t i = n; i-- > 0;) {
      const uint64_t v = co64_ ? be64(raw + 8 * i) : be32(raw + 4 * i);
      offsets_[i] = v;
    }
    chunkBase_ = index;
  }
  offset = offsets_[index - chunkBase_];
  return true;
}

bool Demuxer::loadStsc(const uint32_t entry) {
  if (entry >= stscEntries_) return fail(Error::BadTable);
  uint8_t b[16];
  const bool last = entry + 1 >= stscEntries_;
  if (!reader_->readAt(stsc_ + 12ull * entry, b, last ? 12 : 16)) return fail(Error::Io);
  const uint32_t first = be32(b);
  perChunk_ = be32(b + 4);
  nextFirst_ = last ? UINT32_MAX : be32(b + 12);
  stscIndex_ = entry;
  // Entries go up from chunk 1, and a chunk holds at least one sample.
  if (perChunk_ == 0 || (entry == 0 && first != 1) || nextFirst_ <= first) return fail(Error::BadTable);
  return true;
}

int Demuxer::next(uint8_t* dst, const size_t cap) {
  if (!reader_ || error_ != Error::None) return -1;
  return adts_ ? nextAdts(dst, cap) : nextMp4(dst, cap);
}

int Demuxer::nextMp4(uint8_t* dst, const size_t cap) {
  if (unit_ >= info_.units) return 0;
  if (inChunk_ == 0) {
    while (chunk_ + 1 >= nextFirst_) {
      if (!loadStsc(stscIndex_ + 1)) return -1;
    }
    if (chunk_ >= chunks_) {
      fail(Error::BadTable);
      return -1;
    }
    if (!chunkOffset(chunk_, pos_)) return -1;
  }
  uint32_t size = 0;
  if (!sampleSize(unit_, size)) return -1;
  if (size == 0 || size > UNIT_MAX || size > cap) {
    fail(Error::BadTable);
    return -1;
  }
  if (!reader_->readAt(pos_, dst, size)) {
    fail(Error::Io);
    return -1;
  }
  pos_ += size;
  ++unit_;
  if (++inChunk_ >= perChunk_) {
    ++chunk_;
    inChunk_ = 0;
  }
  return static_cast<int>(size);
}

int Demuxer::nextAdts(uint8_t* dst, const size_t cap) {
  uint8_t h[9];
  const uint64_t size = reader_->size();
  if (pos_ + 7 > size || !reader_->readAt(pos_, h, 7)) return 0;
  if (h[0] != adtsHead_[0] || h[1] != adtsHead_[1] || (h[2] & 0xFD) != adtsHead_[2] || (h[3] & 0xC0) != adtsHead_[3]) {
    return 0;  // no frame here: a trailing tag (ID3v1, APE) or junk ends the track
  }
  const uint32_t headLen = (h[1] & 1) ? 7 : 9;  // protection_absent, or a CRC after the header
  const uint32_t frameLen = static_cast<uint32_t>((h[3] & 3) << 11 | h[4] << 3 | h[5] >> 5);
  if ((h[6] & 3) != 0 || frameLen <= headLen || frameLen - headLen > UNIT_MAX || frameLen - headLen > cap) {
    fail((h[6] & 3) != 0 ? Error::Unsupported : Error::BadTable);
    return -1;
  }
  if (pos_ + frameLen > size) return 0;  // a frame cut short at the end
  const uint32_t unitLen = frameLen - headLen;
  if (!reader_->readAt(pos_ + headLen, dst, unitLen)) {
    fail(Error::Io);
    return -1;
  }
  pos_ += frameLen;
  ++unit_;
  return static_cast<int>(unitLen);
}

}  // namespace aacdemux
