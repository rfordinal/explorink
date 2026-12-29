#pragma once

#include <cstddef>
#include <cstdint>

#include "IFileSource.h"

// Streams a `.tin` name list: the settlements of one z7 cell, some 200 x 200 km,
// for finding a place whose map is not on the card.
//
// The format and its reasons are mapbuilder/tilegen/name_file.py. In short: a
// 48-byte header, then records of x, y, kind and the name itself, unaligned. One
// read front to back gives every name, and the checksum with it.
//
// Because the checksum is known only at the end, a record is a claim until
// next() has answered Passed. The caller keeps what it took aside until then.
class MapNameListReader {
 public:
  static constexpr size_t kHeaderBytes = 48;
  static constexpr size_t kRecordBytes = 10;  // without the name
  static constexpr uint16_t kFormatVersion = 1;

  struct Record {
    // Absolute Web Mercator metres, the .tip convention.
    int32_t x = 0;
    int32_t y = 0;
    // 0..3 is a tile's place rank. Anything higher is a place with no rank.
    uint8_t kind = 0;
    uint8_t nameLen = 0;
    // Not terminated, and good until the next call.
    const char* name = nullptr;
  };

  enum class Step : uint8_t {
    Record,  // `out` is filled
    Refill,  // the card was read, no record yet: a good moment to pause
    Passed,  // the list is over and its checksum holds
    Failed,
  };

  bool open(IFileSource& file, const char* path);
  void close();
  bool isOpen() const { return file_ != nullptr; }

  Step next(Record& out);

  uint32_t bytesRead() const { return bytesRead_; }

  // The z7 cell the header says the list is for. False for a list of no cell.
  // Kept past close(). From the header and never from the path: a list lying
  // under the wrong name would otherwise vouch for a region it does not hold.
  bool cell(uint32_t& col, uint32_t& row) const;

 private:
  // Two sectors a read. In front of them stays the record the last read cut.
  static constexpr size_t kReadBytes = 1024;
  static constexpr size_t kMaxRecord = kRecordBytes + 255;

  bool parseHeader();
  bool refill();

  IFileSource* file_ = nullptr;
  uint8_t zoom_ = 0;
  uint16_t col_ = 0;
  uint16_t row_ = 0;
  uint32_t count_ = 0;
  uint32_t bodyLen_ = 0;
  uint32_t bodyCrc32_ = 0;
  uint32_t bodyRead_ = 0;
  uint32_t recordsRead_ = 0;
  uint32_t crc_ = 0;
  uint32_t bytesRead_ = 0;
  size_t pos_ = 0;
  size_t fill_ = 0;
  uint8_t buffer_[kMaxRecord + kReadBytes];
};
