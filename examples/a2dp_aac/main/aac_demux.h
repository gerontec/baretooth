/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
#pragma once

#include <cstddef>
#include <cstdint>

// AAC access units out of .m4a / .m4b (MP4) and .aac (ADTS) files, as they are, for AAC pass-through over A2DP
// (softbr_a2dp_write_aac). Nothing is decoded and no table is loaded: the MP4 sample tables are read from the file as
// playback goes, through small block caches, so a long recording costs the same RAM as a song (sizeof(Demuxer), about
// 0.8 KB). Plain C++, without Arduino or ESP-IDF: tested on a computer by ../test/run.sh.
namespace aacdemux {

// Random access to the file's bytes.
class Reader {
 public:
  virtual ~Reader() = default;
  virtual uint64_t size() = 0;
  // Exactly `len` bytes at `offset`; false on a short read.
  virtual bool readAt(uint64_t offset, void* out, size_t len) = 0;
};

enum class Error : uint8_t {
  None,
  Io,           // a read failed or ran past the end
  NotAac,       // no AAC track, or not MP4 or ADTS at all
  Fragmented,   // fragmented MP4 (moof): not handled
  Encrypted,    // protected (enca, drms)
  Unsupported,  // AAC that is not plain AAC-LC: Main, SSR, LTP, 960-sample frames, more than two channels
  BadTable,     // sample tables that contradict themselves
};

struct Info {
  uint32_t sampleRate = 0;  // the AAC-LC core's: what the A2DP stream is set up for
  uint32_t outputRate = 0;  // what a full decoder makes of it: twice the core's with SBR
  uint8_t channels = 0;     // the core's, 1 or 2 (a parametric stereo core is mono)
  uint8_t objectType = 0;   // as the file signals it: 2 AAC-LC, 5 with SBR (HE-AAC), 29 with PS (HE-AAC v2)
  bool sbr = false;         // SBR signalled: only the LC core is heard, without the top octave
  uint32_t avgBitrate = 0;  // bit/s, from the file or estimated from its size
  uint32_t maxBitrate = 0;  // bit/s, 0 when the file does not say
  uint32_t units = 0;       // access units (0 for ADTS: not known without reading it all)
  uint32_t durationMs = 0;
};

class Demuxer {
 public:
  // Reads the headers. The reader must stay valid while the demuxer is used.
  Error open(Reader& reader);
  const Info& info() const { return info_; }
  // The next access unit into `dst`: its length, 0 at the end of the track, -1 on an error (error()). A unit is at
  // most 1536 bytes for AAC-LC at two channels (6144 bits a channel); one longer than `cap` is an error.
  int next(uint8_t* dst, size_t cap);
  uint32_t unitsRead() const { return unit_; }
  Error error() const { return error_; }

 private:
  static constexpr size_t SIZE_CACHE = 128;  // stsz entries: 512 bytes, about 3 s of 44.1 kHz
  static constexpr size_t CHUNK_CACHE = 16;  // stco/co64 entries

  bool fail(Error e) {
    error_ = e;
    return false;
  }
  void reset();  // a new field needs a line there too
  bool openMp4();
  bool openAdts(uint64_t start);
  bool parseTrak(uint64_t pos, uint64_t end);
  bool parseStsd(uint64_t pos, uint64_t end);
  bool parseEsds(uint64_t pos, uint64_t end);
  bool parseAsc(const uint8_t* asc, size_t len);
  bool sampleSize(uint32_t index, uint32_t& size);
  bool chunkOffset(uint32_t index, uint64_t& offset);
  bool loadStsc(uint32_t entry);
  int nextMp4(uint8_t* dst, size_t cap);
  int nextAdts(uint8_t* dst, size_t cap);

  Reader* reader_ = nullptr;
  Info info_;
  Error error_ = Error::None;
  bool adts_ = false;
  uint32_t unit_ = 0;

  // MP4: where the tables are, and a cursor through them.
  uint64_t stsz_ = 0;  // the first entry (0: every sample is `fixedSize_` bytes)
  uint32_t fixedSize_ = 0;
  uint64_t stco_ = 0;  // the first entry
  bool co64_ = false;
  uint32_t chunks_ = 0;
  uint64_t stsc_ = 0;  // the first entry
  uint32_t stscEntries_ = 0;
  uint32_t stscIndex_ = 0;
  uint32_t perChunk_ = 0;            // samples in the chunks of the current stsc entry
  uint32_t nextFirst_ = 0;           // the first chunk (1-based) of the next entry, UINT32_MAX after the last
  uint32_t chunk_ = 0;               // the current chunk (0-based)
  uint32_t inChunk_ = 0;             // samples of it read
  uint64_t pos_ = 0;                 // the next sample's offset (MP4) or the next frame's (ADTS)
  uint32_t sizeBase_ = UINT32_MAX;   // index of sizes_[0]
  uint32_t chunkBase_ = UINT32_MAX;  // index of offsets_[0]
  uint32_t sizes_[SIZE_CACHE] = {};
  uint64_t offsets_[CHUNK_CACHE] = {};

  // ADTS: the first frame's fields, which every frame must repeat.
  uint8_t adtsHead_[4] = {};
};

}  // namespace aacdemux
