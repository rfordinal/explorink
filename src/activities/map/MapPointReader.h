#pragma once

#include <cstddef>
#include <cstdint>

#include "IFileSource.h"
#include "MapPointTypes.h"

// Reads one .tip point shard -- ../../../docs/point-file-spec.md in the parent
// xteink repo. Header parse, crc32 validation, then streaming iteration over
// the fixed-size record array, with names fetched from the pool on demand.
//
// The point layer is the safety points (later landmarks) on their own z10 grid,
// separate from the base tile so it can be refreshed on its own
// (docs/map-data-spec.md, "The safety layer is its own file"). z10 because the
// Nearby menu searches a 25 km radius from the GPS fix, which touches 3x3
// shards instead of z11's 5x5.
//
// ## RAM is O(1) in point count
//
// Same rule MapTileReader and MapRouteReader follow. Records stream through a
// fixed kStreamBufferSize buffer; nothing accumulates.
//
// The buffer is 1 KB -- 51 version-2 records, so 51 reads for the densest shard
// measured (Bratislava, 2,602 points -- ../../../docs/point-file-spec.md's
// table). A rural shard is one or two reads. Sizing it for the city instead
// would cost 52 kB of DRAM for a screen that has 380 kB in total, so the read
// count is the right thing to pay.
//
// ## Names are a second read, on purpose
//
// A record is 20 bytes with a `name_off` into a pool that follows the array.
// The nearest-per-category pass reads only the array -- 100 points is 2 kB --
// and calls readName() for the handful of rows a screen actually prints. A
// reader that inlined names would make the distance pass carry every string it
// will not show.
//
// ## Positions are absolute Mercator metres, y growing north
//
// Not the tile-local i16 offsets a .tib way record carries, and **not
// tile-local y, which grows south** (MapProjection::projectTileLocal). A z10
// tile is 39 km of Mercator and an i16 offset covers 32.7 km, so the offset
// would overflow the very tile it was local to. Project with
// MapProjection::projectMercWide() and nothing else.
//
// Every multi-byte field is decoded with memcpy out of a raw byte buffer, never
// a cast-and-dereference -- ESP32-C3 (RISC-V) faults on unaligned multi-byte
// loads. Little endian on the wire; ESP32-C3 and x86 are both little endian, so
// no byte swap is ever needed here -- do not add one.
class MapPointReader {
 public:
  // 1 KB, held only while a shard is open -- shards are opened one at a time,
  // not all nine at once. 51 version-2 records per read, so a whole rural shard
  // in one read and 51 reads for the densest city one; see the class comment. A
  // record may straddle two fills and readRaw() stitches it, so the size does
  // not have to divide the stride.
  static constexpr size_t kStreamBufferSize = 1024;

  static constexpr size_t kHeaderBytes = 48;

  // The highest version this reader writes into NEED_POINTS and the lowest it
  // still walks. Version 2 widened `name_off` to u32 -- a u16 capped a shard's
  // name pool at 64 kB and central Barcelona passes that, so two areas
  // published no shard at all (../../../docs/BUGS.md, BUG-203) -- and added
  // `ele` and `rank`.
  //
  // Reading version 1 as well is not politeness. Every shard on every card and
  // on the CDN today is version 1, and a reader that refused them would blank
  // the point layer on the walk from the flash to the rebuild.
  static constexpr uint16_t kFormatVersion = 2;
  static constexpr uint16_t kMinFormatVersion = 1;

  // Stride per version, keyed off the header's version field and never off this
  // reader's own newest constant: walking version-1 records with a 20-byte
  // stride decodes into records that look plausible and fail no check, because
  // the crc is over bytes and not over meaning.
  static constexpr size_t kRecordBytesV1 = 16;
  static constexpr size_t kRecordBytesV2 = 20;
  static constexpr size_t kRecordBytes = kRecordBytesV2;  // the widest, for sizing a buffer

  static constexpr size_t kMaxNameBytes = kPointNameMaxBytes;

  // One record, decoded. Coordinates are absolute Mercator metres; the name is
  // not here -- readName() fetches it, because most records never need one.
  //
  // A version-1 shard has no `ele` and no `rank`, so they come back as
  // kPointEleUnknown and kPointRankNone -- the same values a version-2 record
  // that has neither carries, which is what lets a caller treat both the same.
  struct Record {
    int32_t x = 0;
    int32_t y = 0;
    uint32_t nameOffset = 0;
    MapPointKind kind = MapPointKind::Unknown;
    uint8_t category = 0;
    uint8_t flags = 0;
    uint8_t nameLen = 0;
    int16_t ele = kPointEleUnknown;
    uint8_t rank = kPointRankNone;
  };

  // Parses the header and validates header_crc32. Returns false and leaves the
  // file closed on bad magic, a version outside kMinFormatVersion..
  // kFormatVersion, a short read, a non-zero reserved byte, an inconsistent
  // size or a crc mismatch. `file` must outlive
  // this reader; it stays open so records and names can both be read.
  bool open(IFileSource& file, const char* path);
  void close();
  bool isOpen() const { return file_ != nullptr; }

  uint32_t pointCount() const { return pointCount_; }
  uint32_t buildEpoch() const { return buildEpoch_; }
  // The shard's own version, not this reader's. A caller that reports what is
  // on the card -- a diagnostic screen, a sync decision -- wants this one.
  uint16_t formatVersion() const { return formatVersion_; }
  size_t recordBytes() const { return recordBytes_; }
  // Bitmask of MapPointKind values present, straight out of the header: bit N
  // set means kind N is in this file. Lets a caller skip a whole shard when it
  // is drawing safety only and the shard holds landmarks only.
  uint8_t kindsPresent() const { return kindsPresent_; }

  int32_t bboxMinX() const { return bboxMinX_; }
  int32_t bboxMinY() const { return bboxMinY_; }
  int32_t bboxMaxX() const { return bboxMaxX_; }
  int32_t bboxMaxY() const { return bboxMaxY_; }

  // One streaming pass over the records and the name pool, checking
  // body_crc32. Call once per shard open, before trusting a record.
  //
  // A shard that fails this must not be drawn: a corrupt record is a hospital
  // in the wrong place, which is worse on this layer than on any other -- the
  // same honesty rule that hatches a missing tile instead of drawing white.
  bool verifyBody();

  // The same check, one buffer per call, for a caller that may not stay away
  // that long -- and that wants to look at the name pool while it goes by, so
  // the file is read once and not twice.
  enum class BodyStep : uint8_t { More, Passed, Failed };
  // The part of the name pool this step read: `offset` counts like a record's
  // nameOffset. Empty while the step was still inside the records. Good until
  // the next call on this reader, and not yet verified -- only Passed says that.
  struct PoolBytes {
    const uint8_t* bytes = nullptr;
    size_t len = 0;
    uint32_t offset = 0;
  };
  bool beginBody();
  BodyStep nextBody(PoolBytes& pool);
  uint32_t namesLen() const { return namesLen_; }

  // Rewinds to the first record. Rewindable and cheap: one seek.
  bool beginRecords();
  // Fills the next record; false at the end of the array or on a short read.
  bool nextRecord(Record& out);
  uint32_t recordsRead() const { return recordsRead_; }

  // Copies a record's name into `out` as a null-terminated string, empty when
  // the record has none. False on a seek/read failure or a name that runs past
  // the pool -- corruption a crc can miss when the crc field was the damage.
  //
  // Seeks, and then seeks back to the next unread record, so it is safe to
  // call in the middle of a walk -- what the Nearby list does per printed row.
  // It costs one extra card access, so call it for rows a screen prints and
  // never inside a distance pass.
  bool readName(const Record& record, char* out, size_t outLen);

  uint32_t bytesRead() const { return bytesRead_; }

 private:
  bool parseHeader();
  bool refill();
  bool readRaw(void* dst, size_t len);
  int readCounted(void* dst, size_t len);

  IFileSource* file_ = nullptr;

  uint32_t pointCount_ = 0;
  uint32_t namesLen_ = 0;
  uint32_t bodyCrc32_ = 0;
  uint32_t buildEpoch_ = 0;
  uint16_t formatVersion_ = 0;
  size_t recordBytes_ = kRecordBytesV2;
  uint8_t kindsPresent_ = 0;
  int32_t bboxMinX_ = 0;
  int32_t bboxMinY_ = 0;
  int32_t bboxMaxX_ = 0;
  int32_t bboxMaxY_ = 0;

  uint8_t streamBuffer_[kStreamBufferSize];
  size_t bufferPos_ = 0;
  size_t bufferFill_ = 0;
  uint32_t cursorAbs_ = 0;
  uint32_t endAbs_ = 0;
  uint32_t recordsRead_ = 0;
  uint32_t bytesRead_ = 0;
  uint32_t bodyPos_ = 0;
  uint32_t bodyCrc_ = 0;
};
