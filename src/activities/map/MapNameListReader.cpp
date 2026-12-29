#include "MapNameListReader.h"

#include <cstring>

#include "MapCrc32.h"

namespace {

// name_file.py's "<4sHBBHHIIII", 16 bytes of zero, header_crc32.
constexpr uint8_t kMagic[4] = {'T', 'I', 'N', '1'};
constexpr size_t kOffVersion = 4;
constexpr size_t kOffZoom = 6;
constexpr size_t kOffReserved = 7;
constexpr size_t kOffCol = 8;
constexpr size_t kOffRow = 10;
constexpr size_t kOffCount = 12;
constexpr size_t kOffBodyLen = 16;
constexpr size_t kOffBodyCrc32 = 24;
constexpr size_t kOffPad = 28;
constexpr size_t kOffHeaderCrc32 = 44;

// name_file.py's CELL_ZOOM.
constexpr uint8_t kCellZoom = 7;

}  // namespace

bool MapNameListReader::open(IFileSource& file, const char* path) {
  file_ = &file;
  bytesRead_ = 0;
  if (!file_->open(path)) {
    file_ = nullptr;
    return false;
  }
  if (!parseHeader()) {
    close();
    return false;
  }
  return true;
}

void MapNameListReader::close() {
  if (file_ != nullptr) file_->close();
  file_ = nullptr;
}

bool MapNameListReader::cell(uint32_t& col, uint32_t& row) const {
  col = col_;
  row = row_;
  return zoom_ == kCellZoom;
}

bool MapNameListReader::parseHeader() {
  uint8_t header[kHeaderBytes];
  if (!file_->seek(0)) return false;
  if (file_->read(header, sizeof(header)) != static_cast<int>(sizeof(header))) return false;
  bytesRead_ += sizeof(header);
  if (std::memcmp(header, kMagic, sizeof(kMagic)) != 0) return false;

  uint32_t storedCrc = 0;
  std::memcpy(&storedCrc, &header[kOffHeaderCrc32], sizeof(storedCrc));
  std::memset(&header[kOffHeaderCrc32], 0, sizeof(storedCrc));
  if (MapCrc32::of(header, sizeof(header)) != storedCrc) return false;

  uint16_t version = 0;
  std::memcpy(&version, &header[kOffVersion], sizeof(version));
  if (version != kFormatVersion || header[kOffReserved] != 0) return false;
  for (size_t i = kOffPad; i < kOffHeaderCrc32; ++i) {
    if (header[i] != 0) return false;
  }
  zoom_ = header[kOffZoom];
  std::memcpy(&col_, &header[kOffCol], sizeof(col_));
  std::memcpy(&row_, &header[kOffRow], sizeof(row_));
  std::memcpy(&count_, &header[kOffCount], sizeof(count_));
  std::memcpy(&bodyLen_, &header[kOffBodyLen], sizeof(bodyLen_));
  std::memcpy(&bodyCrc32_, &header[kOffBodyCrc32], sizeof(bodyCrc32_));
  crc_ = MapCrc32::kInit;
  bodyRead_ = 0;
  recordsRead_ = 0;
  pos_ = 0;
  fill_ = 0;
  return true;
}

bool MapNameListReader::refill() {
  const size_t kept = fill_ - pos_;
  std::memmove(buffer_, &buffer_[pos_], kept);
  pos_ = 0;
  fill_ = kept;
  const uint32_t remaining = bodyLen_ - bodyRead_;
  // Short by the header the first time, so that every later read is whole
  // sectors: SdFat then writes straight into this buffer.
  const uint32_t want = bodyRead_ == 0 ? kReadBytes - kHeaderBytes : kReadBytes;
  const int n = file_->read(&buffer_[kept], remaining < want ? remaining : want);
  if (n <= 0) return false;
  crc_ = MapCrc32::update(crc_, &buffer_[kept], static_cast<size_t>(n));
  fill_ += static_cast<size_t>(n);
  bodyRead_ += static_cast<uint32_t>(n);
  bytesRead_ += static_cast<uint32_t>(n);
  return true;
}

MapNameListReader::Step MapNameListReader::next(Record& out) {
  if (file_ == nullptr) return Step::Failed;
  const size_t have = fill_ - pos_;
  if (recordsRead_ == count_) {
    // Nothing may follow the last record, not even bytes the checksum covers.
    const bool whole = have == 0 && bodyRead_ == bodyLen_;
    return whole && MapCrc32::final(crc_) == bodyCrc32_ ? Step::Passed : Step::Failed;
  }
  const uint8_t* record = &buffer_[pos_];
  if (have < kRecordBytes || have < kRecordBytes + record[9]) {
    if (bodyRead_ == bodyLen_ || !refill()) return Step::Failed;
    return Step::Refill;
  }
  std::memcpy(&out.x, &record[0], sizeof(out.x));
  std::memcpy(&out.y, &record[4], sizeof(out.y));
  out.kind = record[8];
  out.nameLen = record[9];
  out.name = reinterpret_cast<const char*>(&record[kRecordBytes]);
  pos_ += kRecordBytes + out.nameLen;
  ++recordsRead_;
  return Step::Record;
}
